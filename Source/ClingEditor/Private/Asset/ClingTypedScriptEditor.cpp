#include "Asset/ClingTypedScriptEditor.h"

#include "Asset/ClingTypedScriptAsset.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "Editor.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptBlueprint.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "ClingSourceAccess.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "Framework/Text/TextLayout.h"
#include "IDetailsView.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/MessageDialog.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "PropertyEditorModule.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Styling/AppStyle.h"
#include "UObject/Package.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SSeparator.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/Text/SMultiLineEditableText.h"
#include "Asset/ClingCppEditorHost.h"
#include "Asset/ClingScriptIncludes.h"
#include "HAL/PlatformProcess.h"
#include "Containers/Ticker.h"

#define LOCTEXT_NAMESPACE "ClingTypedScriptEditor"

namespace
{
TArray<TWeakPtr<FClingScriptSourcePane>> OpenSourcePanes;
const FName SourcesTab(TEXT("ClingTypedScriptSources"));
const FName DetailsTab(TEXT("ClingTypedScriptDetails"));
const FName PropertiesTab(TEXT("ClingScriptParentProperties"));

FString AssetSourcePath(const FString& Path)
{
	// UE can return ProjectDir relative to the Editor executable. The host
	// and the language service have different working directories, including on history jumps.
	return FPaths::ConvertRelativePathToFull(FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()), Path);
}
}

FClingScriptSourcePane::~FClingScriptSourcePane()
{
	if (NativeChild && GEditor) GEditor->UnregisterForUndo(this);
	ClingFileScripts::OnSourceChanged().RemoveAll(this);
	ClingFileScripts::OnBuildStatusChanged().RemoveAll(this);
	ClingFileScripts::OnActiveClassChanged().RemoveAll(this);
}

void FClingTypedScriptEditor::InitEditor(EToolkitMode::Type Mode, const TSharedPtr<IToolkitHost>& Host, UClingTypedScriptAsset* InAsset)
{
	InitSources(Mode, Host, InAsset);
}

void FClingTypedScriptEditor::InitNativeChild(EToolkitMode::Type Mode, const TSharedPtr<IToolkitHost>& Host, UClingScriptBlueprint* InChild)
{
	InitSources(Mode, Host, InChild);
}

void FClingScriptSourcePane::Init(UClingTypedScriptAsset* InAsset, UClingScriptBlueprint* InChild, FSimpleDelegate InSavePackage)
{
	OpenSourcePanes.RemoveAll([](const auto& Pane) { return !Pane.IsValid(); });
	OpenSourcePanes.Add(AsShared());
	Asset = InAsset;
	NativeChild = InChild;
	if (NativeChild && GEditor) GEditor->RegisterForUndo(this);
	SavePackage = MoveTemp(InSavePackage);
	ClingFileScripts::OnSourceChanged().AddSP(this, &FClingScriptSourcePane::OnSourceChanged);
	ClingFileScripts::OnBuildStatusChanged().AddSP(this, &FClingScriptSourcePane::RefreshDiagnostics);
	if (InChild)
	{
		ClingFileScripts::OnActiveClassChanged().AddSP(this, &FClingScriptSourcePane::RefreshScriptDefaults);
		// The source pane may see an undo before UE has rebuilt the generated
		// class. Refresh the inspector when its new default object is available.
		InChild->OnCompiled().AddSPLambda(this, [this](UBlueprint*)
		{
			RefreshScriptDefaults();
			OnParentChanged.ExecuteIfBound();
		});
	}
	ReloadSources();
}

void FClingTypedScriptEditor::InitSources(EToolkitMode::Type Mode, const TSharedPtr<IToolkitHost>& Host, UObject* Owner)
{
	Pane->Init(Cast<UClingTypedScriptAsset>(Owner), Cast<UClingScriptBlueprint>(Owner),
		FSimpleDelegate::CreateSPLambda(this, [this] { FAssetEditorToolkit::SaveAsset_Execute(); }));
	const auto Inspectors = FTabManager::NewStack()->SetSizeCoefficient(0.26f)->AddTab(DetailsTab, ETabState::OpenedTab);
	if (Pane->NativeChild)
		Inspectors->AddTab(PropertiesTab, ETabState::OpenedTab)->SetForegroundTab(DetailsTab);
	const TSharedRef<FTabManager::FLayout> Layout = FTabManager::NewLayout(Pane->NativeChild ?
		TEXT("ClingNativeScriptEditor_Layout_v2") : TEXT("ClingTypedScriptEditor_Layout_v1"))
		->AddArea(FTabManager::NewPrimaryArea()->SetOrientation(Orient_Horizontal)
			->Split(FTabManager::NewStack()->SetSizeCoefficient(0.74f)->AddTab(SourcesTab, ETabState::OpenedTab))
			->Split(Inspectors));
	InitAssetEditor(Mode, Host, GetToolkitFName(), Layout, true, true, Owner);
}

FName FClingTypedScriptEditor::GetToolkitFName() const
{
	return FName(TEXT("ClingTypedScriptEditor"));
}

FText FClingTypedScriptEditor::GetBaseToolkitName() const
{
	return Pane->NativeChild ? LOCTEXT("NativeChildName", "Cling Script Blueprint") : LOCTEXT("ToolkitName", "UECling Typed Script");
}

FString FClingTypedScriptEditor::GetWorldCentricTabPrefix() const
{
	return TEXT("UECling");
}

FLinearColor FClingTypedScriptEditor::GetWorldCentricTabColorScale() const
{
	return FLinearColor::White;
}

void FClingTypedScriptEditor::RegisterTabSpawners(const TSharedRef<FTabManager>& InTabManager)
{
	FAssetEditorToolkit::RegisterTabSpawners(InTabManager);
	const UClingScriptBlueprint* NativeChild = Pane->NativeChild;
	if (NativeChild)
	{
		InTabManager->RegisterTabSpawner(PropertiesTab, FOnSpawnTab::CreateSP(this, &FClingTypedScriptEditor::SpawnProperties))
			.SetDisplayName(LOCTEXT("ParentFields", "C++ Fields"))
			.SetTooltipText(LOCTEXT("ParentFieldsHint", "Edit the parent header shared by all configurations."));
	}
	InTabManager->RegisterTabSpawner(SourcesTab, FOnSpawnTab::CreateSP(this, &FClingTypedScriptEditor::SpawnSources))
		.SetDisplayName(NativeChild ? LOCTEXT("SharedCpp", "Shared C++") : LOCTEXT("Sources", "Sources"))
		.SetTooltipText(NativeChild ? LOCTEXT("SharedCppHint", "Changes affect all assets that inherit the selected parent class.")
			: LOCTEXT("SourcesHint", "Edit project source files."));
	InTabManager->RegisterTabSpawner(DetailsTab, FOnSpawnTab::CreateSP(this, &FClingTypedScriptEditor::SpawnDetails))
		.SetDisplayName(NativeChild ? LOCTEXT("AssetDefaults", "Asset Defaults") : LOCTEXT("Details", "Details"))
		.SetTooltipText(NativeChild ? FText::Format(LOCTEXT("AssetDefaultsHint", "Override defaults for {0} only."),
			FText::FromString(NativeChild->GetName())) : LOCTEXT("DetailsHint", "Choose the files for this script."));
}

void FClingTypedScriptEditor::UnregisterTabSpawners(const TSharedRef<FTabManager>& InTabManager)
{
	InTabManager->UnregisterTabSpawner(SourcesTab);
	InTabManager->UnregisterTabSpawner(DetailsTab);
	if (Pane->NativeChild) InTabManager->UnregisterTabSpawner(PropertiesTab);
	FAssetEditorToolkit::UnregisterTabSpawners(InTabManager);
}

TSharedRef<SWidget> FClingScriptSourcePane::CreateCodeView()
{
	TSharedRef<FCppEditorHost> Callbacks = MakeShared<FCppEditorHost>();
	Callbacks->OnTextChanged.BindSP(this, &FClingScriptSourcePane::OnSourceTextChanged);
	Callbacks->HasUnsavedChanges.BindSP(this, &FClingScriptSourcePane::HasSourceEdits);
	Callbacks->OnSave.BindSP(this, &FClingScriptSourcePane::SaveEditedAsset);
	Callbacks->OnKeyDown.BindSP(this, &FClingScriptSourcePane::OnEditorKey);
	Callbacks->OnNavigate.BindSP(this, &FClingScriptSourcePane::NavigateToSource);
	Callbacks->HiddenPrefix.BindSP(this, &FClingScriptSourcePane::GetHiddenPrefix);
	Callbacks->ExpandIncludes.BindSP(this, &FClingScriptSourcePane::ExpandIncludes);
	auto View = SNew(SClingCodeEditor)
		.FileHost(Callbacks)
		.IsReadOnly_Lambda([this] { return !Sources.IsValidIndex(SelectedSource) || Sources[SelectedSource].IsStructMirror(); })
		.HintText(LOCTEXT("SourceHint", "Choose a source file or set its project-relative path in Details."));
	CppEditor = View->GetHosted();
	SourceEditor = View->GetTextWidget();
	return View;
}

bool FClingScriptSourcePane::NavigateToSource(const FString& Path, int32 Line, int32 Column)
{
	const int32 Index = FindOrLoadSource(Path);
	if (Index != INDEX_NONE && SourceEditor)
	{
		SelectSource(Index);
		Navigate(FTextLocation(FMath::Max(Line, 0), FMath::Max(Column, 0)));
		return true;
	}
	return SClingCodeEditor::OpenExternalSource(Path, Line, Column);
}

TSharedRef<SDockTab> FClingTypedScriptEditor::SpawnSources(const FSpawnTabArgs&)
{
	return SNew(SDockTab)[Pane->CreateSourceView()];
}

TSharedRef<SDockTab> FClingTypedScriptEditor::SpawnProperties(const FSpawnTabArgs&)
{
	return SNew(SDockTab)[Pane->CreatePropertyView(FSimpleDelegate::CreateSPLambda(this, [this]
	{
		GetTabManager()->TryInvokeTab(SourcesTab);
	}))];
}

bool FClingScriptSourcePane::MatchesContext(const FTransactionContext&, const TArray<TPair<UObject*, FTransactionObjectEvent>>& Objects) const
{
	return NativeChild && Objects.ContainsByPredicate([this](const auto& Object) { return Object.Key == NativeChild; });
}

void FClingScriptSourcePane::PostUndo(bool bSuccess)
{
	if (bSuccess && IsValid(NativeChild) &&
		(DisplayedHeader != NativeChild->NativeScriptHeader || DisplayedParent.Get() != NativeChild->ParentClass)) RefreshParent();
}

void FClingScriptSourcePane::RefreshParent()
{
	if (HasSourceEdits())
	{
		bSourcePathsChanged = true;
		Notice = LOCTEXT("ParentEdits", "Parent changed. Save your current files or reload before switching to the new sources.");
	}
	else
	{
		SelectedSource = INDEX_NONE;
		ReloadSources();
	}
	RefreshScriptDefaults();
	RefreshFields();
	OnParentChanged.ExecuteIfBound();
}

FReply FClingScriptSourcePane::ChangeParent()
{
	if (!IsValid(NativeChild) || !GEditor || GEditor->PlayWorld || HasSourceEdits() || HasUnappliedFields()) return FReply::Handled();
	if (UClass* Parent = UClingScriptBlueprintFactory::PickNewParent(*NativeChild))
	{
		FString Error;
		if (!ApplyParent(Parent, Error)) Notice = FText::FromString(Error);
	}
	return FReply::Handled();
}

bool FClingScriptSourcePane::ApplyParent(UClass* Parent, FString& Error)
{
	if (!IsValid(NativeChild) || HasSourceEdits() || HasUnappliedFields())
	{
		Error = TEXT("Apply or reset pending fields and save your shared source files before changing the parent.");
		return false;
	}
	if (!FClingScriptDocument::Reparent(*NativeChild, Parent, Error)) return false;
	RefreshParent();
	return true;
}

TSharedRef<SWidget> FClingScriptSourcePane::CreateSourceView()
{
	const TSharedRef<SWidget> View = SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight().Padding(6.0f, 4.0f)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().AutoWidth().Padding(0.0f, 0.0f, 4.0f, 0.0f)
			[
				SNew(SComboButton)
				.Visibility_Lambda([this] { return bAutomaticSources ? EVisibility::Visible : EVisibility::Collapsed; })
				.ToolTipText(FText::Format(LOCTEXT("OpenScriptFileHint", "Search {0} for C++ files, headers and template implementations."),
					FText::FromString(ClingFileScripts::SourceDirectory())))
				.OnGetMenuContent(this, &FClingScriptSourcePane::MakeFileMenu)
				.ButtonContent()[ SNew(STextBlock).Text(LOCTEXT("ScriptFiles", "Files")) ]
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 4, 0)
			[
				SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton")
				.Visibility(NativeChild ? EVisibility::Visible : EVisibility::Collapsed)
				.IsEnabled_Lambda([this] { return IsValid(NativeChild) && GEditor && !GEditor->PlayWorld && !HasSourceEdits() && !HasUnappliedFields(); })
				.ToolTipText_Lambda([this] { return HasSourceEdits() || HasUnappliedFields() ?
					LOCTEXT("SaveBeforeReparent", "Apply or reset pending fields and save the shared files before changing the parent.")
					: LOCTEXT("Reparent", "Choose another compiled script parent for this asset. Shared C++ files are not edited."); })
				.OnClicked(this, &FClingScriptSourcePane::ChangeParent)
				[
					SNew(SBox).MaxDesiredWidth(205)
					[
						SNew(STextBlock).OverflowPolicy(ETextOverflowPolicy::Ellipsis)
						.Text_Lambda([this]
						{
							return IsValid(NativeChild) && NativeChild->ParentClass
								? FText::Format(LOCTEXT("ParentButton", "Parent: {0}..."), NativeChild->ParentClass->GetDisplayNameText())
								: FText::GetEmpty();
						})
					]
				]
			]
			+ SHorizontalBox::Slot().FillWidth(1.0f)
			[
				SAssignNew(FileTabs, SScrollBox).Orientation(Orient_Horizontal)
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(4.0f, 0.0f)
			[
				SNew(SButton).Text(LOCTEXT("GetCppEditor", "Get UECppEditor"))
				.ToolTipText(LOCTEXT("GetCppEditorHelp", "Optional C++ editor. Install the compatible plugin, enable it and restart UE. Configure a language service for completion, diagnostics and F12."))
				.Visibility_Lambda([this] { return CppEditor ? EVisibility::Collapsed : EVisibility::Visible; })
				.OnClicked_Lambda([]
				{
					FPlatformProcess::LaunchURL(TEXT("https://github.com/Evianaive/UECppEditor/releases/latest"), nullptr, nullptr);
					return FReply::Handled();
				})
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(4.0f, 0.0f)
			[
				SNew(SButton).Text(LOCTEXT("DefinitionButton", "Definition"))
				.ToolTipText(LOCTEXT("DefinitionHint", "F12  Go to definition\nAlt+Left / Right  Back / forward\nCtrl+Space  Complete"))
				.Visibility_Lambda([this]
				{
					return CppEditor && CppEditor->IsLanguageServerReady() ? EVisibility::Visible : EVisibility::Collapsed;
				})
				.IsEnabled_Lambda([this] { return Sources.IsValidIndex(SelectedSource); })
				.OnClicked_Lambda([this]
				{
					CppEditor->GoToDefinition();
					return FReply::Handled().SetUserFocus(SourceEditor.ToSharedRef());
				})
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(4.0f, 0.0f)
			[
				SNew(SButton).Text(LOCTEXT("ReloadOne", "Reload This File"))
				.ToolTipText(LOCTEXT("ReloadOneHint", "Reload the conflicting file and preserve edits in every other tab."))
				.Visibility_Lambda([this]
				{
					return Sources.IsValidIndex(SelectedSource) && Conflicts.Contains(Sources[SelectedSource].RelativePath)
						? EVisibility::Visible : EVisibility::Collapsed;
				})
				.OnClicked(this, &FClingScriptSourcePane::ReloadCurrentSource)
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(4.0f, 0.0f)
			[
				SNew(SButton).Text(LOCTEXT("FindButton", "Find"))
				.ToolTipText(LOCTEXT("FindHint", "Ctrl+F  Find\nCtrl+H  Replace\nCtrl+G  Go to line\nF3 / Shift+F3  Next / previous"))
				.OnClicked(this, &FClingScriptSourcePane::ShowFind, false, false)
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(4.0f, 0.0f)
			[
				SNew(SButton).Text(LOCTEXT("ReloadFilesButton", "Reload All"))
				.OnClicked(this, &FClingScriptSourcePane::ReloadFromDisk)
			]
			+ SHorizontalBox::Slot().AutoWidth()
			[
				SNew(SButton).ButtonStyle(FAppStyle::Get(), "PrimaryButton")
				.Text_Lambda([this]
				{
					if (NativeChild)
						return HasSourceEdits() ? LOCTEXT("SaveShared", "Save and Build C++") : LOCTEXT("RetryShared", "Build C++");
					return HasSourceEdits() ? LOCTEXT("SaveFilesButton", "Save and Build") : LOCTEXT("RetryBuild", "Build");
				})
				.IsEnabled_Lambda([this] { return !Sources.IsEmpty(); })
				.ToolTipText(NativeChild
					? LOCTEXT("BuildSharedHint", "Build shared C++ for all configurations of this parent (F7). Save modified files with Ctrl+S.")
					: LOCTEXT("BuildHint", "Save all modified files (Ctrl+S) or build again (F7)."))
				.OnClicked(this, &FClingScriptSourcePane::SaveAndBuild)
			]
		]
		+ SVerticalBox::Slot().AutoHeight()
		[
			CreateSearchBar()
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(10.0f)
		[
			SNew(SBorder).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder")).Padding(14.0f)
			.Visibility_Lambda([this] { return !NativeChild && Sources.IsEmpty() ? EVisibility::Visible : EVisibility::Collapsed; })
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot().AutoHeight()
				[
					SNew(STextBlock).Text(LOCTEXT("FirstScript", "Start a C++ script"))
					.Font(FAppStyle::GetFontStyle("HeadingSmall"))
				]
				+ SVerticalBox::Slot().AutoHeight().Padding(0, 6, 0, 10)
				[
					SNew(STextBlock).AutoWrapText(true).Text(LOCTEXT("StarterInfo",
						"Choose a UObject or an Actor. Both drafts have an editable value and a Blueprint-callable method. Review the files before saving to the script directory, or select existing files in Details."))
				]
				+ SVerticalBox::Slot().AutoHeight().HAlign(HAlign_Left)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().AutoWidth()
					[
						SNew(SButton).ButtonStyle(FAppStyle::Get(), "PrimaryButton")
						.Text(LOCTEXT("CreateObjectStarter", "Create UObject Draft"))
						.OnClicked(this, &FClingScriptSourcePane::CreateStarter, false)
					]
					+ SHorizontalBox::Slot().AutoWidth().Padding(8, 0, 0, 0)
					[
						SNew(SButton)
						.Text(LOCTEXT("CreateActorStarter", "Create Actor Draft"))
						.OnClicked(this, &FClingScriptSourcePane::CreateStarter, true)
					]
				]
			]
		]
		+ SVerticalBox::Slot().FillHeight(1.0f)
		[
			CreateCodeView()
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(6.0f, 4.0f)
		[
			SNew(STextBlock).Text_Lambda([this] { return Notice; }).AutoWrapText(true)
			.ColorAndOpacity(FLinearColor(1.0f, 0.67f, 0.25f))
			.Visibility_Lambda([this] { return Notice.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible; })
		]
		+ SVerticalBox::Slot().AutoHeight()
		[
			SNew(SSeparator)
		]
		+ SVerticalBox::Slot().AutoHeight()
		[
			SNew(SBox).MaxDesiredHeight(136.0f)
			.Visibility_Lambda([this] { return IssueCount ? EVisibility::Visible : EVisibility::Collapsed; })
			[
				SAssignNew(Problems, SScrollBox)
			]
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(6.0f, 4.0f)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1.0f).VAlign(VAlign_Center)
			[
				SNew(STextBlock).Text(this, &FClingScriptSourcePane::BuildStatusText)
				.ColorAndOpacity(this, &FClingScriptSourcePane::StatusColor)
				.ToolTipText_Lambda([]
				{
					const auto Status = ClingFileScripts::GetStatus();
					if (Status.Phase == TEXT("building") && Status.BuildStage == TEXT("pcm"))
					{
						return LOCTEXT("PrepareModulesHint", "You can keep editing and saving while UE header modules compile in the background. Only the latest build will be applied. Later edits can reuse these modules, even after restarting the editor.");
					}
					return FText::FromString(Status.Message + TEXT("\n") + Status.Affected + TEXT("\n") + Status.LogPath);
				})
				.AutoWrapText(true)
			]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(6.0f, 0.0f)
			[
				SNew(SButton)
				.Text_Lambda([this] { return FText::Format(HiddenLines > 0
					? LOCTEXT("ShowIncludes", "Show includes ({0})") : LOCTEXT("HideIncludes", "Fold includes ({0})"), IncludeCount); })
				.ToolTipText(LOCTEXT("IncludeHint", "Toggle the full source. The saved file always includes its header directives."))
				.IsEnabled_Lambda([this] { return HiddenLines > 0 || IncludeCount > 0; })
				.OnClicked(this, &FClingScriptSourcePane::ToggleIncludes)
			]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(6.0f, 0.0f)
			[
				SNew(SCheckBox)
				.IsEnabled_Lambda([this] { return CanInsertIncludes(); })
				.IsChecked_Lambda([this] { return bAutoInclude && CanInsertIncludes() ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
				.OnCheckStateChanged_Lambda([this](ECheckBoxState Value) { bAutoInclude = Value == ECheckBoxState::Checked; })
				.ToolTipText_Lambda([this]
				{
					if (!CanInsertIncludes()) return LOCTEXT("InlineIncludeHint", "Add includes in the .h, .hpp or .cpp file that includes this fragment.");
					return IncludeHint.IsEmpty()
						? LOCTEXT("AutoIncludeHelp", "Insert unambiguous headers as you type. Edits stay in memory until you save.")
						: FText::FromString(IncludeHint);
				})
				[ SNew(STextBlock).Text(LOCTEXT("AutoInclude", "Auto include")) ]
			]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(6.0f, 0.0f)
			[
				SNew(STextBlock).Text_Lambda([this]
				{
					const auto Cursor = FileCaret();
					return FText::Format(LOCTEXT("Caret", "Ln {0}   Col {1}"), Cursor.GetLineIndex() + 1, Cursor.GetOffset() + 1);
				})
			]
			+ SHorizontalBox::Slot().AutoWidth()
			[
				SNew(SButton).Text(LOCTEXT("ShowBuildLog", "Build Log"))
				.IsEnabled_Lambda([] { return !ClingFileScripts::GetStatus().LogPath.IsEmpty(); })
				.OnClicked_Lambda([]
				{
					FClingSourceAccessModule::EnsureFileOpenInIDE(ClingFileScripts::GetStatus().LogPath);
					return FReply::Handled();
				})
			]
		];
	RefreshFileTabs();
	SelectSource(SelectedSource);
	RefreshDiagnostics();
	return View;
}

TSharedRef<SDockTab> FClingTypedScriptEditor::SpawnDetails(const FSpawnTabArgs&)
{
	UClingScriptBlueprint* NativeChild = Pane->NativeChild;
	FDetailsViewArgs Args;
	Args.bAllowSearch = false;
	Args.bUpdatesFromSelection = false;
	const TSharedRef<IDetailsView> Details = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor")).CreateDetailView(Args);
	if (NativeChild)
	{
		// Edit only the asset CDO, never the shared native parent defaults.
		UClass* Child = NativeChild->GeneratedClass;
		if (Child && Child->ClassGeneratedBy == NativeChild)
		{
			Pane->AssetDefaults = Details;
			Pane->RefreshScriptDefaults();
			Details->OnFinishedChangingProperties().AddSP(Pane, &FClingScriptSourcePane::OnDefaultsChanged);
		}
	}
	else
	{
		Details->SetObject(Pane->Asset);
		Details->OnFinishedChangingProperties().AddSP(Pane, &FClingScriptSourcePane::OnPathsChanged);
	}
	return SNew(SDockTab)[Details];
}

void FClingScriptSourcePane::RefreshScriptDefaults()
{
	auto View = AssetDefaults.Pin();
	UClass* Child = IsValid(NativeChild) ? NativeChild->GeneratedClass.Get() : nullptr;
	if (View && Child && Child->ClassGeneratedBy == NativeChild &&
		!View->GetSelectedObjects().Contains(Child->GetDefaultObject()))
		View->SetObject(Child->GetDefaultObject(), true);
}

void FClingScriptSourcePane::OnDefaultsChanged(const FPropertyChangedEvent& Event)
{
	if (Event.ChangeType == EPropertyChangeType::Interactive) return;
	// Rebuild UE's post-construction copy list and refresh placed actors, as
	// the Blueprint editor does when a class-defaults edit is committed.
	FBlueprintEditorUtils::MarkBlueprintAsModified(NativeChild, Event);
	FBlueprintEditorUtils::PostEditChangeBlueprintActors(NativeChild);
}

FReply FClingScriptSourcePane::CreateStarter(bool bActor)
{
	if (Sources.IsEmpty() && Asset && Asset->HeaderPath.IsEmpty() && Asset->ImplementationPaths.IsEmpty() &&
		ClingTypedScriptAssets::MakeStarter(Asset->GetName(), Sources, Notice, bActor))
	{
		bStarterDraft = true;
		Notice = FText::Format(LOCTEXT("ReviewDraft", "Draft only. Save and Build writes both files to {0} and compiles them."), FText::FromString(ClingFileScripts::SourceDirectory()));
		RefreshFileTabs();
		SelectSource(0);
	}
	return FReply::Handled();
}

FReply FClingScriptSourcePane::ReloadCurrentSource()
{
	if (Sources.IsValidIndex(SelectedSource))
	{
		auto& Buffer = Sources[SelectedSource];
		if (!Buffer.IsModified() || FMessageDialog::Open(EAppMsgType::YesNo,
			FText::Format(LOCTEXT("DiscardCurrent", "Discard unsaved edits in {0} and load the disk version?"),
				FText::FromString(Buffer.RelativePath))) == EAppReturnType::Yes)
		{
			FText Error;
			ClingTypedScriptAssets::FSource Disk;
			if (!ClingTypedScriptAssets::LoadSource(Buffer.RelativePath, Disk, Error) || !Disk.bExists)
			{
				Notice = Error.IsEmpty() ? LOCTEXT("MissingFile", "File missing on disk. Your buffer is unchanged.") : Error;
				return FReply::Handled();
			}
			Conflicts.Remove(Buffer.RelativePath);
			Buffer = MoveTemp(Disk);
			Notice = Conflicts.IsEmpty() ? FText::GetEmpty() : LOCTEXT("MoreConflicts", "Other files have changes on disk.");
			SelectSource(SelectedSource);
		}
	}
	return FReply::Handled();
}

void FClingScriptSourcePane::ReloadSources()
{
	const FString Directory = AssetSourcePath(ClingFileScripts::SourceDirectory());
	const TArray<FString> Paths = ScriptHeaders.Scan(Directory);
	const FString Previous = Sources.IsValidIndex(SelectedSource) ? Sources[SelectedSource].RelativePath : FString();
	if (SourceEditor && !Previous.IsEmpty())
	{
		Carets.Add(Previous, FileCaret());
	}
	SelectedSource = INDEX_NONE;
	if (CppEditor)
	{
		TGuardValue<bool> Syncing(bSyncingText, true);
		for (const auto& Source : Sources)
		{
			CppEditor->ForgetHostBuffer(AssetSourcePath(Source.RelativePath));
		}
		SourceEditor = CppEditor->GetTextWidget();
	}
	Sources.Reset();
	Conflicts.Reset();
	Notice = FText::GetEmpty();
	bSourcePathsChanged = false;
	bStarterDraft = false;
	const auto AddSource = [this](const FString& Path, const TCHAR* Extension)
	{
		if (Path.IsEmpty() || FindSource(Path) != INDEX_NONE)
		{
			return;
		}
		ClingTypedScriptAssets::FSource Source;
		FText Error;
		if (!FPaths::GetExtension(Path).Equals(Extension, ESearchCase::IgnoreCase))
		{
			Notice = FText::Format(LOCTEXT("IncorrectExtension", "Expected a .{0} source file: {1}"), FText::FromString(Extension), FText::FromString(Path));
		}
		else if (!ClingTypedScriptAssets::LoadSource(Path, Source, Error))
		{
			Notice = Error;
		}
		else if (NativeChild && !Source.bExists)
		{
			Notice = FText::Format(LOCTEXT("MissingParentSource", "Cannot find {0}. Restore the shared source file and reload."),
				FText::FromString(Path));
		}
		else
		{
			Sources.Add(MoveTemp(Source));
		}
	};
	const FString& HeaderPath = NativeChild ? NativeChild->NativeScriptHeader : Asset->HeaderPath;
	DisplayedHeader = HeaderPath;
	DisplayedParent = NativeChild ? NativeChild->ParentClass.Get() : nullptr;
	AddSource(HeaderPath, TEXT("h"));
	if (NativeChild && Sources.IsEmpty())
	{
		// A moved parent header must never silently select a different class.
		bAutomaticSources = false;
		RefreshFileTabs();
		SelectSource(INDEX_NONE);
		return;
	}
	if (NativeChild)
	{
		const FString Implementation = FPaths::ChangeExtension(HeaderPath, TEXT("cpp"));
		if (FPaths::FileExists(AssetSourcePath(Implementation))) AddSource(Implementation, TEXT("cpp"));
	}
	else
	{
		for (const FString& Path : Asset->ImplementationPaths) AddSource(Path, TEXT("cpp"));
	}
	// A configuration opens its own parent's files. Other scripts stay in
	// the header index and Files menu, and open on navigation or diagnostics.
	// The project-wide file editor still discovers every reflected class.
	bAutomaticSources = HeaderPath.StartsWith(ClingFileScripts::SourceDirectory() + TEXT("/")) &&
		!FPaths::FileExists(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json"));
	if (bAutomaticSources && !NativeChild)
	{
		for (const FString& Header : Paths)
		{
			if (!Header.EndsWith(TEXT(".h"))) continue;
			FString Relative, Text;
			if (!ClingTypedScriptAssets::MakeProjectRelativeSourcePath(Header, Directory, Relative)
				|| FindSource(Relative) != INDEX_NONE || !ClingFileScripts::ReadScriptHeader(Header, Text)) continue;
			AddSource(Relative, TEXT("h"));
			if (FPaths::FileExists(FPaths::ChangeExtension(Header, TEXT("cpp"))))
			{
				AddSource(FPaths::ChangeExtension(Relative, TEXT("cpp")), TEXT("cpp"));
			}
		}
	}
	RefreshFileTabs();
	const int32 PreviousIndex = FindOrLoadSource(Previous);
	SelectSource(PreviousIndex != INDEX_NONE ? PreviousIndex : Sources.IsEmpty() ? INDEX_NONE : 0);
}

TSharedRef<SWidget> FClingScriptSourcePane::MakeFileMenu()
{
	FMenuBuilder Menu(true, nullptr);
	const FString Directory = AssetSourcePath(ClingFileScripts::SourceDirectory());
	for (const FString& Path : ClingTypedScriptAssets::FindScriptSourceFiles(Directory))
	{
		FString Relative;
		if (!ClingTypedScriptAssets::MakeProjectRelativeSourcePath(Path, Directory, Relative)) continue;
		FString Label = Relative;
		Label.RemoveFromStart(ClingFileScripts::SourceDirectory() + TEXT("/"));
		Menu.AddMenuEntry(FText::FromString(Label), FText::FromString(Relative), FSlateIcon(),
			FUIAction(FExecuteAction::CreateSP(this, &FClingScriptSourcePane::OpenScriptFile, Relative)));
	}
	return Menu.MakeWidget(nullptr, 480);
}

void FClingScriptSourcePane::OpenScriptFile(FString Path)
{
	const int32 Index = FindOrLoadSource(Path);
	if (Index != INDEX_NONE) SelectSource(Index);
}

int32 FClingScriptSourcePane::FindOrLoadSource(const FString& Path)
{
	const int32 Index = FindSource(Path);
	if (!bAutomaticSources || Path.IsEmpty() || Index != INDEX_NONE) return Index;
	const FString Full = AssetSourcePath(Path);
	FString Relative;
	if (!FPaths::IsUnderDirectory(Full, AssetSourcePath(ClingFileScripts::SourceDirectory())) || !FPaths::FileExists(Full) ||
		!ClingTypedScriptAssets::MakeProjectRelativeSourcePath(Full, FPaths::ProjectDir(), Relative))
	{
		return INDEX_NONE;
	}
	// Keep helper tabs local to this editor. The package compiler discovers
	// .cpp files on disk and obtains the header dependencies from Clang.
	ClingTypedScriptAssets::FSource Source;
	FText Error;
	if (!ClingTypedScriptAssets::LoadSource(Relative, Source, Error) || !Source.bExists)
	{
		Notice = Error;
		return INDEX_NONE;
	}
	const int32 Added = Sources.Add(MoveTemp(Source));
	RefreshFileTabs();
	if (FileTabs) FileTabs->ScrollToEnd();
	return Added;
}

void FClingScriptSourcePane::RefreshFileTabs()
{
	if (!FileTabs)
	{
		return;
	}
	FileTabs->ClearChildren();
	for (int32 Index = 0; Index < Sources.Num(); ++Index)
	{
		FileTabs->AddSlot().Padding(0.0f, 0.0f, 4.0f, 0.0f)
		[
			SNew(SCheckBox).Style(FAppStyle::Get(), TEXT("ToggleButtonCheckbox"))
			.ToolTipText(FText::FromString(Sources[Index].RelativePath))
			.IsChecked_Lambda([this, Index] { return SelectedSource == Index ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
			.OnCheckStateChanged_Lambda([this, Index](ECheckBoxState) { SelectSource(Index); })
			[
				SNew(STextBlock).Text_Lambda([this, Index]
				{
					const ClingTypedScriptAssets::FSource& Source = Sources[Index];
					if (Source.IsStructMirror())
					{
						return FText::Format(LOCTEXT("GeneratedTab", "{0} (Script Struct, read-only)"),
							FText::FromString(FPaths::GetCleanFilename(Source.RelativePath)));
					}
					FString Label = FPaths::GetCleanFilename(Source.RelativePath);
					// Keep both primary tabs visible next to the build commands.
					// The tooltip always carries the complete project-relative path.
					if (NativeChild && FPaths::ChangeExtension(Source.RelativePath, TEXT("h")) == NativeChild->NativeScriptHeader)
					{
						if (Source.RelativePath.EndsWith(TEXT(".h"))) Label = LOCTEXT("HeaderTab", "Header (.h)").ToString();
						if (Source.RelativePath.EndsWith(TEXT(".cpp"))) Label = LOCTEXT("CppTab", "Source (.cpp)").ToString();
					}
					return FText::FromString(Label +
						(Conflicts.Contains(Source.RelativePath) ? TEXT(" !") : Source.IsModified() ? TEXT(" *") : TEXT("")));
				})
			]
		];
	}
}

void FClingScriptSourcePane::SelectSource(int32 Index)
{
	if (SourceEditor && Sources.IsValidIndex(SelectedSource) && Index != SelectedSource)
	{
		Carets.Add(Sources[SelectedSource].RelativePath, FileCaret());
	}
	PendingBefore.Reset();
	SelectedSource = Index;
	HiddenPrefix.Reset();
	HiddenLines = IncludeCount = 0;
	IncludeHint.Reset();
	if (Sources.IsValidIndex(Index))
	{
		const auto& File = Sources[Index];
		const auto Block = ClingTypedScriptAssets::ReadIncludes(File.Text);
		IncludeCount = Block.End ? Block.Count : 0;
		if (!ExpandedFiles.Contains(File.RelativePath))
		{
			HiddenPrefix = File.Text.Left(Block.End);
			HiddenLines = Block.Lines;
		}
	}
	if (SourceEditor)
	{
		TGuardValue<bool> Syncing(bSyncingText, true);
		if (CppEditor)
		{
			if (Sources.IsValidIndex(SelectedSource))
			{
				const auto& Source = Sources[SelectedSource];
				CppEditor->ShowHostBuffer(AssetSourcePath(Source.RelativePath), Source.Text, Source.SavedText);
			}
			else
			{
				CppEditor->ShowHostBuffer(FString(), FString(), FString());
			}
			SourceEditor = CppEditor->GetTextWidget();
			// Hosted.v1 exposes the active widget, but no per-file read-only attribute.
			if (SourceEditor)
			{
				SourceEditor->SetIsReadOnly(!Sources.IsValidIndex(SelectedSource) || Sources[SelectedSource].IsStructMirror());
			}
		}
		else
		{
			SourceEditor->SetText(Sources.IsValidIndex(SelectedSource) ? FText::FromString(Sources[SelectedSource].Text.Mid(HiddenPrefix.Len())) : FText::GetEmpty());
		}
		if (Sources.IsValidIndex(SelectedSource))
		{
			const auto Position = Carets.FindRef(Sources[SelectedSource].RelativePath);
			Navigate(Position.GetLineIndex() < HiddenLines ? FTextLocation(HiddenLines, 0) : Position);
			if (bShowFind && !bGoToLine)
			{
				SearchChanged(SearchBox->GetText());
			}
		}
	}
}

FTextLocation FClingScriptSourcePane::FileCaret() const
{
	const auto Visible = SourceEditor->GetCursorLocation();
	return FTextLocation(Visible.GetLineIndex() + HiddenLines, Visible.GetOffset());
}

void FClingScriptSourcePane::ExpandIncludes()
{
	if (HiddenLines > 0) ToggleIncludes();
}

FReply FClingScriptSourcePane::ToggleIncludes()
{
	if (Sources.IsValidIndex(SelectedSource))
	{
		const FString& Path = Sources[SelectedSource].RelativePath;
		Carets.Add(Path, FileCaret());
		if (HiddenLines > 0) ExpandedFiles.Add(Path);
		else ExpandedFiles.Remove(Path);
		SelectSource(SelectedSource);
		return FReply::Handled().SetUserFocus(SourceEditor.ToSharedRef());
	}
	return FReply::Handled();
}

void FClingScriptSourcePane::OnSourceTextChanged(const FText& Text)
{
	if (bSyncingText || !Sources.IsValidIndex(SelectedSource)) return;
	auto& File = Sources[SelectedSource];
	if (File.IsStructMirror()) return;
	// A whole-file paste into a folded view can already contain the preamble.
	// In this case expose it for editing instead of prepending a second copy.
	const FString Visible = Text.ToString();
	if (HiddenLines > 0 && (Visible.StartsWith(HiddenPrefix, ESearchCase::CaseSensitive) ||
		(Visible.TrimStart().StartsWith(TEXT("#pragma once")) && HiddenPrefix.Contains(TEXT("#pragma once")))))
	{
		ExpandedFiles.Add(File.RelativePath);
		HiddenLines = 0;
		HiddenPrefix.Reset();
	}
	FString Now = HiddenPrefix + Visible;
	if (File.Text.Equals(Now, ESearchCase::CaseSensitive)) return;

	if (bAutoInclude)
	{
		const auto Edit = ClingTypedScriptAssets::FindIncludes(Sources, SelectedSource, File.Text, Now, &ScriptHeaders);
		if (!Edit.Ambiguous.IsEmpty())
		{
			IncludeHint = FText::Format(LOCTEXT("AmbiguousType", "Multiple headers define {0}. Add the include manually."),
				FText::FromString(Edit.Ambiguous)).ToString();
		}
		if (Edit.Count && HiddenLines > 0 && Edit.Offset <= HiddenPrefix.Len())
		{
			// The widget still owns the same visible text and undo history.
			HiddenPrefix.InsertAt(Edit.Offset, Edit.Insert);
			Now.InsertAt(Edit.Offset, Edit.Insert);
			HiddenLines += Edit.Count;
			IncludeCount += Edit.Count;
			IncludeHint = Edit.Insert;
		}
		else if (Edit.Count && !PendingBefore.IsSet())
		{
			// Do not call Slate's SetText recursively during an edit. Recheck the latest
			// draft on the next tick, dropping this request on tab change, save or reload.
			PendingBefore = File.Text;
			FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateSP(this, &FClingScriptSourcePane::ApplyPendingIncludes));
		}
	}
	File.Text = MoveTemp(Now);
	if (HiddenLines == 0)
	{
		const auto Block = ClingTypedScriptAssets::ReadIncludes(File.Text);
		IncludeCount = Block.End ? Block.Count : 0;
	}
}

bool FClingScriptSourcePane::ApplyPendingIncludes(float)
{
	if (!PendingBefore.IsSet()) return false;
	FString Before = MoveTemp(PendingBefore.GetValue());
	PendingBefore.Reset();
	if (!bAutoInclude || !Sources.IsValidIndex(SelectedSource) || !SourceEditor) return false;
	auto& File = Sources[SelectedSource];
	const auto Edit = ClingTypedScriptAssets::FindIncludes(Sources, SelectedSource, Before, File.Text, &ScriptHeaders);
	if (Edit.Count && File.IsModified())
	{
		const auto Old = FileCaret();
		File.Text.InsertAt(Edit.Offset, Edit.Insert);
		Carets.Add(File.RelativePath, FTextLocation(Old.GetLineIndex() + (Old.GetLineIndex() >= Edit.Line ? Edit.Count : 0), Old.GetOffset()));
		SelectSource(SelectedSource);
		IncludeHint = Edit.Insert;
	}
	return false;
}

void FClingScriptSourcePane::OnPathsChanged(const FPropertyChangedEvent&)
{
	if (HasSourceEdits())
	{
		bSourcePathsChanged = true;
		Notice = LOCTEXT("PendingPaths", "Save your current edits or reload from disk before switching to the new source paths.");
		return;
	}
	ReloadSources();
}

bool FClingScriptSourcePane::HasPendingEditsFor(const FString& Header, const FString& Body)
{
	for (const auto& Weak : OpenSourcePanes)
	{
		if (const auto Pane = Weak.Pin())
		{
			for (const auto& File : Pane->Sources)
			{
				if ((File.RelativePath == Header || File.RelativePath == Body) &&
					(File.IsModified() || Pane->HasUnappliedFields() || Pane->Conflicts.Contains(File.RelativePath))) return true;
			}
		}
	}
	return false;
}

bool FClingScriptSourcePane::HasSourceEdits() const
{
	return Sources.ContainsByPredicate([](const ClingTypedScriptAssets::FSource& Source) { return Source.IsModified(); });
}

bool FClingScriptSourcePane::SaveSourceEdits()
{
	PendingBefore.Reset();
	if (bStarterDraft && (bSourcePathsChanged || Sources.Num() != 2 ||
		Sources[0].Text.TrimStartAndEnd().IsEmpty() || Sources[1].Text.TrimStartAndEnd().IsEmpty()))
	{
		Notice = LOCTEXT("IncompleteDraft", "Keep both draft files and their original paths, or reload to discard the draft.");
		return false;
	}
	TArray<FString> Pending;
	if (CppEditor)
	{
		for (const auto& Source : Sources)
		{
			if (Source.IsModified())
			{
				Pending.Add(AssetSourcePath(Source.RelativePath));
			}
		}
	}
	FText Error;
	if (!ClingTypedScriptAssets::SaveSources(Sources, Error))
	{
		Notice = Error;
		return false;
	}
	for (const FString& Path : Pending)
	{
		CppEditor->NotifyHostSaved(Path);
	}
	if (bStarterDraft)
	{
		Asset->Modify();
		Asset->HeaderPath = Sources[0].RelativePath;
		Asset->ImplementationPaths = {Sources[1].RelativePath};
		bStarterDraft = false;
		bAutomaticSources = !FPaths::FileExists(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json"));
	}
	if (bSourcePathsChanged)
	{
		if (NativeChild) SelectedSource = INDEX_NONE;
		ReloadSources();
	}
	else
	{
		Notice = FText::GetEmpty();
	}
	return true;
}

bool FClingScriptSourcePane::SaveEditedAsset()
{
	if (!SaveSourceEdits())
	{
		return false;
	}
	// Method edits change only the C++ source. Avoid an unnecessary checkout
	// and package save. New drafts and changed source paths dirty the asset.
	UObject* Owner = NativeChild ? static_cast<UObject*>(NativeChild) : Asset;
	if (Owner->IsAsset() && Owner->GetOutermost()->IsDirty())
	{
		SavePackage.ExecuteIfBound();
	}
	return true;
}

void FClingTypedScriptEditor::SaveAsset_Execute()
{
	Pane->SaveEditedAsset();
}

FReply FClingScriptSourcePane::ReloadFromDisk()
{
	if (!HasSourceEdits() || FMessageDialog::Open(EAppMsgType::YesNo,
		LOCTEXT("DiscardSourceEdits", "Discard the unsaved script edits and reload the files from disk?")) == EAppReturnType::Yes)
	{
		ReloadSources();
	}
	return FReply::Handled();
}

bool FClingScriptSourcePane::ConfirmClose()
{
	if (HasSourceEdits())
	{
		const EAppReturnType::Type Choice = FMessageDialog::Open(EAppMsgType::YesNoCancel,
			LOCTEXT("SaveSourceChanges", "Save the changes to your C++ source files before closing?"));
		if (Choice == EAppReturnType::Cancel || (Choice == EAppReturnType::Yes && !SaveSourceEdits()))
		{
			return false;
		}
	}
	return true;
}

bool FClingTypedScriptEditor::OnRequestClose(EAssetEditorCloseReason CloseReason)
{
	return Pane->ConfirmClose() && FAssetEditorToolkit::OnRequestClose(CloseReason);
}

int32 FClingScriptSourcePane::FindSource(const FString& Path) const
{
	if (Path.IsEmpty())
	{
		return INDEX_NONE;
	}
	const FString Full = AssetSourcePath(Path);
	return Sources.IndexOfByPredicate([&Full](const ClingTypedScriptAssets::FSource& Source)
	{
		return FPaths::IsSamePath(Full, AssetSourcePath(Source.RelativePath));
	});
}

void FClingScriptSourcePane::OnSourceChanged(const FString& Path)
{
	ScriptHeaders.Refresh(AssetSourcePath(Path));
	const int32 Index = FindSource(Path);
	if (Index == INDEX_NONE)
	{
		return;
	}
	auto& Buffer = Sources[Index];
	ClingTypedScriptAssets::FSource Disk;
	FText Error;
	if (!ClingTypedScriptAssets::LoadSource(Buffer.RelativePath, Disk, Error))
	{
		Notice = Error;
		return;
	}
	if (Disk.SavedBytes == Buffer.SavedBytes && Disk.bExists == Buffer.bExists)
	{
		if (Conflicts.Remove(Buffer.RelativePath) && Conflicts.IsEmpty())
		{
			Notice = FText::GetEmpty();
		}
		return;
	}
	if (!Disk.bExists || (Buffer.IsModified() && !Buffer.Text.Equals(Disk.Text, ESearchCase::CaseSensitive)))
	{
		Conflicts.Add(Buffer.RelativePath);
		Notice = FText::Format(LOCTEXT("ChangedExternally", "{0} changed on disk. Your buffer is intact. Copy your edits before reloading."),
			FText::FromString(Buffer.RelativePath));
		return;
	}
	if (Conflicts.Remove(Buffer.RelativePath) && Conflicts.IsEmpty())
	{
		Notice = FText::GetEmpty();
	}
	Buffer = MoveTemp(Disk);
	if (CppEditor && Index != SelectedSource)
	{
		CppEditor->ForgetHostBuffer(AssetSourcePath(Buffer.RelativePath));
	}
	if (Index == SelectedSource && SourceEditor)
	{
		Carets.Add(Buffer.RelativePath, FileCaret());
		SelectSource(Index);
	}
}

void FClingScriptSourcePane::RefreshDiagnostics()
{
	if (!Problems)
	{
		return;
	}
	Problems->ClearChildren();
	IssueCount = 0;
	const auto Status = ClingFileScripts::GetStatus();
	if (Status.Phase == TEXT("queued") || Status.Phase == TEXT("building"))
	{
		return;
	}
	for (const auto& Item : Status.Diagnostics)
	{
		if (IssueCount >= 64)
		{
			Problems->AddSlot()[SNew(STextBlock).Text(LOCTEXT("RemainingDiagnostics", "See the build log for the remaining messages."))];
			break;
		}
		const FString Location = Item.File.IsEmpty() ? Item.Severity :
			FString::Printf(TEXT("%s (%d, %d)"), *FPaths::GetCleanFilename(Item.File), Item.Line, Item.Column);
		const bool bCanJump = !Item.File.IsEmpty() && Item.Line > 0;
		const FLinearColor Color = Item.IsError() ? FLinearColor(1.f, 0.32f, 0.24f) :
			Item.Severity == TEXT("warning") ? FLinearColor(1.f, 0.72f, 0.28f) : FLinearColor(0.68f, 0.75f, 0.85f);
		Problems->AddSlot().Padding(2.f, 1.f)
		[
			SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton")
			.ToolTipText(FText::FromString(Item.File + TEXT("\n") + Item.Message))
			.OnClicked_Lambda([this, Item, bCanJump] { return bCanJump ? GoToDiagnostic(Item) : FReply::Handled(); })
			[
				SNew(STextBlock).Text(FText::FromString(Location + TEXT("   ") + Item.Message))
				.ColorAndOpacity(Color).AutoWrapText(true)
			]
		];
		++IssueCount;
	}
	Problems->ScrollToStart();
}

FReply FClingScriptSourcePane::GoToDiagnostic(const ClingFileScripts::FDiagnostic& Item)
{
	const int32 Index = FindOrLoadSource(Item.File);
	if (SourceEditor && Index != INDEX_NONE && Item.Line > 0)
	{
		SelectSource(Index);
		// Clang's columns count UTF-8 bytes. Slate offsets use TCHAR units.
		TArray<FString> Lines;
		Sources[Index].Text.ParseIntoArrayLines(Lines, false);
		const FString Line = Lines.IsValidIndex(Item.Line - 1) ? Lines[Item.Line - 1] : FString();
		const FTCHARToUTF8 Bytes(*Line);
		int32 End = FMath::Clamp(Item.Column - 1, 0, Bytes.Length());
		while (End > 0 && End < Bytes.Length() && (Bytes.Get()[End] & 0xc0) == 0x80)
		{
			--End;
		}
		Navigate(FTextLocation(Item.Line - 1, FUTF8ToTCHAR(Bytes.Get(), End).Length()));
		return FReply::Handled().SetUserFocus(SourceEditor.ToSharedRef());
	}
	if (FPaths::FileExists(Item.File))
	{
		FClingSourceAccessModule::EnsureFileOpenInIDE(Item.File, FMath::Max(1, Item.Line));
	}
	return FReply::Handled();
}

FSlateColor FClingScriptSourcePane::StatusColor() const
{
	const FString Phase = ClingFileScripts::GetStatus().Phase;
	return Phase == TEXT("active") ? FLinearColor(0.39f, 0.86f, 0.57f) :
		Phase.EndsWith(TEXT("failed")) ? FLinearColor(1.f, 0.32f, 0.24f) : FLinearColor(1.f, 0.75f, 0.32f);
}

FText FClingScriptSourcePane::BuildStatusText() const
{
	const ClingFileScripts::FStatus Status = ClingFileScripts::GetStatus();
	if (Status.Phase.IsEmpty())
	{
		return LOCTEXT("NoBuildStatus", "No script build is scheduled.");
	}
	if (Status.Phase == TEXT("active"))
	{
		const FText Active = FText::Format(LOCTEXT("BuildActive", "Active {0}   ·   {1}   ·   {2} ms"),
			FText::FromString(Status.ActiveGeneration.Left(8)), FText::FromString(Status.DebugInfo), FMath::RoundToInt(Status.ElapsedMs));
		if (Status.bUpToDate)
		{
			return FText::Format(LOCTEXT("BuildUpToDate", "{0}   ·   Up to date"), Active);
		}
		if (Status.NewPcms || Status.CachedPcms)
		{
			return FText::Format(LOCTEXT("BuildModuleCounts", "{0}   ·   PCM   {1} cached, {2} new"),
				Active, Status.CachedPcms, Status.NewPcms);
		}
		return Active;
	}
	if (Status.Phase == TEXT("building"))
	{
		if (Status.BuildStage == TEXT("pcm"))
		{
			return FText::Format(LOCTEXT("BuildPreparingModules", "Preparing UE header modules in background   ·   {0} ms"),
				FMath::RoundToInt(Status.ElapsedMs));
		}
		return FText::Format(LOCTEXT("BuildRunning", "Building   ·   {0}   ·   {1} ms"),
			FText::FromString(Status.BuildStage), FMath::RoundToInt(Status.ElapsedMs));
	}
	if (Status.Phase == TEXT("migration_required"))
	{
		return FText::Format(LOCTEXT("NewTypesReady", "New types ready   ·   Assets still use {0}   ·   {1} ms"),
			FText::FromString(Status.ActiveGeneration.Left(8)), FMath::RoundToInt(Status.ElapsedMs));
	}
	if (Status.Phase.EndsWith(TEXT("failed")) && !Status.ActiveGeneration.IsEmpty())
	{
		return FText::Format(LOCTEXT("PreviousStillActive", "Build failed   ·   {0} is still active   ·   {1} ms"),
			FText::FromString(Status.ActiveGeneration.Left(8)), FMath::RoundToInt(Status.ElapsedMs));
	}
	return FText::FromString(Status.Message);
}

#undef LOCTEXT_NAMESPACE
