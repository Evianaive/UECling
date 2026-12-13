#include "Asset/ClingTypedScriptEditor.h"

#include "Asset/ClingTypedScriptAsset.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingSourceAccess.h"
#include "CppHighLight/CppRichTextSyntaxHighlightMarshaller.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Text/TextLayout.h"
#include "IDetailsView.h"
#include "Misc/CommandLine.h"
#include "Misc/MessageDialog.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "PropertyEditorModule.h"
#include "SlateWidgets/CppMultiLineEditableTextBox.h"
#include "Styling/AppStyle.h"
#include "UObject/Package.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SSeparator.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/Text/SMultiLineEditableText.h"
#if WITH_UECLING_CPP_EDITOR
#include "CppEditorHost.h"
#include "SCppEditor.h"
#endif

#define LOCTEXT_NAMESPACE "ClingTypedScriptEditor"

namespace
{
const FName SourcesTab(TEXT("ClingTypedScriptSources"));
const FName DetailsTab(TEXT("ClingTypedScriptDetails"));

FString AssetSourcePath(const FString& Path)
{
	// UE can return ProjectDir relative to the Editor executable. The host
	// and clice have different working directories, including on history jumps.
	return FPaths::ConvertRelativePathToFull(FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()), Path);
}
}

FClingTypedScriptEditor::~FClingTypedScriptEditor()
{
	ClingFileScripts::OnSourceChanged().RemoveAll(this);
	ClingFileScripts::OnBuildStatusChanged().RemoveAll(this);
}

void FClingTypedScriptEditor::InitEditor(EToolkitMode::Type Mode, const TSharedPtr<IToolkitHost>& Host, UClingTypedScriptAsset* InAsset)
{
	Asset = InAsset;
	ClingFileScripts::OnSourceChanged().AddRaw(this, &FClingTypedScriptEditor::OnSourceChanged);
	ClingFileScripts::OnBuildStatusChanged().AddRaw(this, &FClingTypedScriptEditor::RefreshDiagnostics);
	ReloadSources();
	const TSharedRef<FTabManager::FLayout> Layout = FTabManager::NewLayout(TEXT("ClingTypedScriptEditor_Layout_v1"))
		->AddArea(FTabManager::NewPrimaryArea()->SetOrientation(Orient_Horizontal)
			->Split(FTabManager::NewStack()->SetSizeCoefficient(0.74f)->AddTab(SourcesTab, ETabState::OpenedTab))
			->Split(FTabManager::NewStack()->SetSizeCoefficient(0.26f)->AddTab(DetailsTab, ETabState::OpenedTab)));
	InitAssetEditor(Mode, Host, GetToolkitFName(), Layout, true, true, Asset);
}

FName FClingTypedScriptEditor::GetToolkitFName() const
{
	return FName(TEXT("ClingTypedScriptEditor"));
}

FText FClingTypedScriptEditor::GetBaseToolkitName() const
{
	return LOCTEXT("ToolkitName", "UECling Typed Script");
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
	InTabManager->RegisterTabSpawner(SourcesTab, FOnSpawnTab::CreateSP(this, &FClingTypedScriptEditor::SpawnSources))
		.SetDisplayName(LOCTEXT("Sources", "Sources"));
	InTabManager->RegisterTabSpawner(DetailsTab, FOnSpawnTab::CreateSP(this, &FClingTypedScriptEditor::SpawnDetails))
		.SetDisplayName(LOCTEXT("Details", "Details"));
}

void FClingTypedScriptEditor::UnregisterTabSpawners(const TSharedRef<FTabManager>& InTabManager)
{
	InTabManager->UnregisterTabSpawner(SourcesTab);
	InTabManager->UnregisterTabSpawner(DetailsTab);
	FAssetEditorToolkit::UnregisterTabSpawners(InTabManager);
}

TSharedRef<SWidget> FClingTypedScriptEditor::CreateCodeView()
{
#if WITH_UECLING_CPP_EDITOR
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingBasicEditor")))
	{
		TSharedRef<FCppEditorHost> Callbacks = MakeShared<FCppEditorHost>();
		Callbacks->OnTextChanged.BindSP(this, &FClingTypedScriptEditor::OnSourceTextChanged);
		Callbacks->HasUnsavedChanges.BindSP(this, &FClingTypedScriptEditor::HasSourceEdits);
		Callbacks->OnSave.BindSP(this, &FClingTypedScriptEditor::SaveEditedAsset);
		Callbacks->OnKeyDown.BindSP(this, &FClingTypedScriptEditor::OnEditorKey);
		Callbacks->OnNavigate.BindSP(this, &FClingTypedScriptEditor::NavigateToSource);
		FString Clice;
		FParse::Value(FCommandLine::Get(), TEXT("Clice="), Clice);
		const FString Workspace = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/FileScripts"));
		SAssignNew(CppEditor, SCppEditor).WorkspaceRoot(Workspace).CliceExecutable(Clice).Host(Callbacks);
		SourceEditor = CppEditor->GetTextWidget();
		return CppEditor.ToSharedRef();
	}
#endif
	TSharedRef<SCppMultiLineEditableTextBox> Basic = SNew(SCppMultiLineEditableTextBox)
		.Marshaller(FCppRichTextSyntaxHighlightMarshaller::CreateForSource())
		.AutoWrapText(false)
		.ClearKeyboardFocusOnCommit(false)
		.OnKeyDownHandler(this, &FClingTypedScriptEditor::OnEditorKey)
		.IsReadOnly_Lambda([this] { return !Sources.IsValidIndex(SelectedSource); })
		.HintText(LOCTEXT("SourceHint", "Choose a source file or set its project-relative path in Details."))
		.OnTextChanged(this, &FClingTypedScriptEditor::OnSourceTextChanged);
	SourceEditor = Basic->GetTextWidget();
	return Basic;
}

bool FClingTypedScriptEditor::NavigateToSource(const FString& Path, int32 Line, int32 Column)
{
	const int32 Index = FindSource(Path);
	if (Index != INDEX_NONE && SourceEditor)
	{
		SelectSource(Index);
		Navigate(FTextLocation(FMath::Max(Line, 0), FMath::Max(Column, 0)));
		return true;
	}
	const FString Extension = FPaths::GetExtension(Path).ToLower();
	if ((Extension == TEXT("h") || Extension == TEXT("hpp") || Extension == TEXT("cpp") || Extension == TEXT("inl")) &&
		FPaths::FileExists(Path))
	{
		FClingSourceAccessModule::EnsureFileOpenInIDE(Path, FMath::Max(0, Line) + 1);
		return true;
	}
	return false;
}

TSharedRef<SDockTab> FClingTypedScriptEditor::SpawnSources(const FSpawnTabArgs&)
{
	const TSharedRef<SDockTab> Tab = SNew(SDockTab)
	[
		SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight().Padding(6.0f, 4.0f)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1.0f)
			[
				SAssignNew(FileTabs, SScrollBox).Orientation(Orient_Horizontal)
			]
#if WITH_UECLING_CPP_EDITOR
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
#endif
			+ SHorizontalBox::Slot().AutoWidth().Padding(4.0f, 0.0f)
			[
				SNew(SButton).Text(LOCTEXT("ReloadOne", "Reload This File"))
				.ToolTipText(LOCTEXT("ReloadOneHint", "Reload the conflicting file and preserve edits in every other tab."))
				.Visibility_Lambda([this]
				{
					return Sources.IsValidIndex(SelectedSource) && Conflicts.Contains(Sources[SelectedSource].RelativePath)
						? EVisibility::Visible : EVisibility::Collapsed;
				})
				.OnClicked(this, &FClingTypedScriptEditor::ReloadCurrentSource)
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(4.0f, 0.0f)
			[
				SNew(SButton).Text(LOCTEXT("FindButton", "Find"))
				.ToolTipText(LOCTEXT("FindHint", "Ctrl+F  Find\nCtrl+H  Replace\nCtrl+G  Go to line\nF3 / Shift+F3  Next / previous"))
				.OnClicked(this, &FClingTypedScriptEditor::ShowFind, false, false)
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(4.0f, 0.0f)
			[
				SNew(SButton).Text(LOCTEXT("ReloadFilesButton", "Reload All"))
				.OnClicked(this, &FClingTypedScriptEditor::ReloadFromDisk)
			]
			+ SHorizontalBox::Slot().AutoWidth()
			[
				SNew(SButton).ButtonStyle(FAppStyle::Get(), "PrimaryButton")
				.Text_Lambda([this] { return HasSourceEdits() ? LOCTEXT("SaveFilesButton", "Save and Build") : LOCTEXT("RetryBuild", "Build"); })
				.IsEnabled_Lambda([this] { return !Sources.IsEmpty(); })
				.ToolTipText(LOCTEXT("BuildHint", "Save all modified files (Ctrl+S) or build again (F7)."))
				.OnClicked(this, &FClingTypedScriptEditor::SaveAndBuild)
			]
		]
		+ SVerticalBox::Slot().AutoHeight()
		[
			CreateSearchBar()
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(10.0f)
		[
			SNew(SBorder).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder")).Padding(14.0f)
			.Visibility_Lambda([this] { return Sources.IsEmpty() ? EVisibility::Visible : EVisibility::Collapsed; })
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
						"Create a UObject with an editable value and a Blueprint-callable method. Review both files before saving to Scripts, or choose existing files in Details."))
				]
				+ SVerticalBox::Slot().AutoHeight().HAlign(HAlign_Left)
				[
					SNew(SButton).ButtonStyle(FAppStyle::Get(), "PrimaryButton")
					.Text(LOCTEXT("CreateStarter", "Create Script Draft"))
					.OnClicked(this, &FClingTypedScriptEditor::CreateStarter)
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
				SNew(STextBlock).Text(this, &FClingTypedScriptEditor::BuildStatusText)
				.ColorAndOpacity(this, &FClingTypedScriptEditor::StatusColor)
				.ToolTipText_Lambda([]
				{
					const auto Status = ClingFileScripts::GetStatus();
					if (Status.Phase == TEXT("building") && Status.BuildStage == TEXT("pcm"))
					{
						return LOCTEXT("PrepareModulesHint", "The first build for these UE headers and settings can take a while. Later edits can reuse the compiled modules, even after restarting the editor.");
					}
					return FText::FromString(Status.Message + TEXT("\n") + Status.Affected + TEXT("\n") + Status.LogPath);
				})
				.AutoWrapText(true)
			]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(6.0f, 0.0f)
			[
				SNew(STextBlock).Text_Lambda([this]
				{
					const auto Cursor = SourceEditor->GetCursorLocation();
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
		]
	];
	RefreshFileTabs();
	SelectSource(SelectedSource);
	RefreshDiagnostics();
	return Tab;
}

TSharedRef<SDockTab> FClingTypedScriptEditor::SpawnDetails(const FSpawnTabArgs&)
{
	FDetailsViewArgs Args;
	Args.bAllowSearch = false;
	Args.bUpdatesFromSelection = false;
	const TSharedRef<IDetailsView> Details = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor")).CreateDetailView(Args);
	Details->SetObject(Asset);
	Details->OnFinishedChangingProperties().AddSP(this, &FClingTypedScriptEditor::OnPathsChanged);
	return SNew(SDockTab)[Details];
}

FReply FClingTypedScriptEditor::CreateStarter()
{
	if (Sources.IsEmpty() && Asset && Asset->HeaderPath.IsEmpty() && Asset->ImplementationPaths.IsEmpty() &&
		ClingTypedScriptAssets::MakeStarter(Asset->GetName(), Sources, Notice))
	{
		bStarterDraft = true;
		Notice = LOCTEXT("ReviewDraft", "Draft only. Save and Build writes both files to Scripts and compiles them.");
		RefreshFileTabs();
		SelectSource(0);
	}
	return FReply::Handled();
}

FReply FClingTypedScriptEditor::ReloadCurrentSource()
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

void FClingTypedScriptEditor::ReloadSources()
{
	const FString Previous = Sources.IsValidIndex(SelectedSource) ? Sources[SelectedSource].RelativePath : FString();
	if (SourceEditor && !Previous.IsEmpty())
	{
		Carets.Add(Previous, SourceEditor->GetCursorLocation());
	}
	SelectedSource = INDEX_NONE;
#if WITH_UECLING_CPP_EDITOR
	if (CppEditor)
	{
		TGuardValue<bool> Syncing(bSyncingText, true);
		for (const auto& Source : Sources)
		{
			CppEditor->ForgetHostBuffer(AssetSourcePath(Source.RelativePath));
		}
		SourceEditor = CppEditor->GetTextWidget();
	}
#endif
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
		else
		{
			Sources.Add(MoveTemp(Source));
		}
	};
	AddSource(Asset->HeaderPath, TEXT("h"));
	for (const FString& Path : Asset->ImplementationPaths)
	{
		AddSource(Path, TEXT("cpp"));
	}
	RefreshFileTabs();
	const int32 PreviousIndex = FindSource(Previous);
	SelectSource(PreviousIndex != INDEX_NONE ? PreviousIndex : Sources.IsEmpty() ? INDEX_NONE : 0);
}

void FClingTypedScriptEditor::RefreshFileTabs()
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
					return FText::FromString(FPaths::GetCleanFilename(Source.RelativePath) +
						(Conflicts.Contains(Source.RelativePath) ? TEXT(" !") : Source.IsModified() ? TEXT(" *") : TEXT("")));
				})
			]
		];
	}
}

void FClingTypedScriptEditor::SelectSource(int32 Index)
{
	if (SourceEditor && Sources.IsValidIndex(SelectedSource) && Index != SelectedSource)
	{
		Carets.Add(Sources[SelectedSource].RelativePath, SourceEditor->GetCursorLocation());
	}
	SelectedSource = Index;
	if (SourceEditor)
	{
		TGuardValue<bool> Syncing(bSyncingText, true);
#if WITH_UECLING_CPP_EDITOR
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
		}
		else
#endif
		{
			SourceEditor->SetText(Sources.IsValidIndex(SelectedSource) ? FText::FromString(Sources[SelectedSource].Text) : FText::GetEmpty());
		}
		if (Sources.IsValidIndex(SelectedSource))
		{
			Navigate(Carets.FindRef(Sources[SelectedSource].RelativePath));
			if (bShowFind && !bGoToLine)
			{
				SearchChanged(SearchBox->GetText());
			}
		}
	}
}

void FClingTypedScriptEditor::OnSourceTextChanged(const FText& Text)
{
	if (!bSyncingText && Sources.IsValidIndex(SelectedSource))
	{
		Sources[SelectedSource].Text = Text.ToString();
	}
}

void FClingTypedScriptEditor::OnPathsChanged(const FPropertyChangedEvent&)
{
	if (HasSourceEdits())
	{
		bSourcePathsChanged = true;
		Notice = LOCTEXT("PendingPaths", "Save your current edits or reload from disk before switching to the new source paths.");
		return;
	}
	ReloadSources();
}

bool FClingTypedScriptEditor::HasSourceEdits() const
{
	return Sources.ContainsByPredicate([](const ClingTypedScriptAssets::FSource& Source) { return Source.IsModified(); });
}

bool FClingTypedScriptEditor::SaveSourceEdits()
{
	if (bStarterDraft && (bSourcePathsChanged || Sources.Num() != 2 ||
		Sources[0].Text.TrimStartAndEnd().IsEmpty() || Sources[1].Text.TrimStartAndEnd().IsEmpty()))
	{
		Notice = LOCTEXT("IncompleteDraft", "Keep both draft files and their original paths, or reload to discard the draft.");
		return false;
	}
#if WITH_UECLING_CPP_EDITOR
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
#endif
	FText Error;
	if (!ClingTypedScriptAssets::SaveSources(Sources, Error))
	{
		Notice = Error;
		return false;
	}
#if WITH_UECLING_CPP_EDITOR
	for (const FString& Path : Pending)
	{
		CppEditor->NotifyHostSaved(Path);
	}
#endif
	if (bStarterDraft)
	{
		Asset->Modify();
		Asset->HeaderPath = Sources[0].RelativePath;
		Asset->ImplementationPaths = {Sources[1].RelativePath};
		bStarterDraft = false;
	}
	if (bSourcePathsChanged)
	{
		ReloadSources();
	}
	else
	{
		Notice = FText::GetEmpty();
	}
	return true;
}

bool FClingTypedScriptEditor::SaveEditedAsset()
{
	if (!SaveSourceEdits())
	{
		return false;
	}
	// Method edits change only the C++ source. Avoid an unnecessary checkout
	// and package save. New drafts and changed source paths dirty the asset.
	if (Asset->IsAsset() && Asset->GetOutermost()->IsDirty())
	{
		FAssetEditorToolkit::SaveAsset_Execute();
	}
	return true;
}

void FClingTypedScriptEditor::SaveAsset_Execute()
{
	SaveEditedAsset();
}

FReply FClingTypedScriptEditor::ReloadFromDisk()
{
	if (!HasSourceEdits() || FMessageDialog::Open(EAppMsgType::YesNo,
		LOCTEXT("DiscardSourceEdits", "Discard the unsaved script edits and reload the files from disk?")) == EAppReturnType::Yes)
	{
		ReloadSources();
	}
	return FReply::Handled();
}

bool FClingTypedScriptEditor::OnRequestClose(EAssetEditorCloseReason CloseReason)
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
	return FAssetEditorToolkit::OnRequestClose(CloseReason);
}

int32 FClingTypedScriptEditor::FindSource(const FString& Path) const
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

void FClingTypedScriptEditor::OnSourceChanged(const FString& Path)
{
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
#if WITH_UECLING_CPP_EDITOR
	if (CppEditor && Index != SelectedSource)
	{
		CppEditor->ForgetHostBuffer(AssetSourcePath(Buffer.RelativePath));
	}
#endif
	if (Index == SelectedSource && SourceEditor)
	{
		Carets.Add(Buffer.RelativePath, SourceEditor->GetCursorLocation());
		SelectSource(Index);
	}
}

void FClingTypedScriptEditor::RefreshDiagnostics()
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

FReply FClingTypedScriptEditor::GoToDiagnostic(const ClingFileScripts::FDiagnostic& Item)
{
	const int32 Index = FindSource(Item.File);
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

FSlateColor FClingTypedScriptEditor::StatusColor() const
{
	const FString Phase = ClingFileScripts::GetStatus().Phase;
	return Phase == TEXT("active") ? FLinearColor(0.39f, 0.86f, 0.57f) :
		Phase.EndsWith(TEXT("failed")) ? FLinearColor(1.f, 0.32f, 0.24f) : FLinearColor(1.f, 0.75f, 0.32f);
}

FText FClingTypedScriptEditor::BuildStatusText() const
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
			return FText::Format(LOCTEXT("BuildPreparingModules", "Preparing UE header modules   ·   {0} ms"),
				FMath::RoundToInt(Status.ElapsedMs));
		}
		return FText::Format(LOCTEXT("BuildRunning", "Building   ·   {0}   ·   {1} ms"),
			FText::FromString(Status.BuildStage), FMath::RoundToInt(Status.ElapsedMs));
	}
	if (Status.Phase.EndsWith(TEXT("failed")) && !Status.ActiveGeneration.IsEmpty())
	{
		return FText::Format(LOCTEXT("PreviousStillActive", "Build failed   ·   {0} is still active   ·   {1} ms"),
			FText::FromString(Status.ActiveGeneration.Left(8)), FMath::RoundToInt(Status.ElapsedMs));
	}
	return FText::FromString(Status.Message);
}

#undef LOCTEXT_NAMESPACE
