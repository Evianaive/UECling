#include "Asset/SClingScriptViews.h"
#include "ClingCompileTimeline.h"
#include "Asset/SClingScriptResults.h"
#include "Asset/ClingScriptBlueprintEditor.h"
#include "BlueprintEditorTabs.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Misc/Crc.h"
#include "Framework/Docking/TabManager.h"
#include "Asset/ClingScriptMCP.h"
#include "Asset/ClingScriptDefaults.h"
#include "Asset/SClingMethodForm.h"
#include "Asset/SClingDispatcherForm.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "AssetRegistry/IAssetRegistry.h"
#include "ClingScriptBlueprint.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingInterpreterSession.h"
#include "ClingMethodBuild.h"
#include "Containers/Ticker.h"
#include "Editor.h"
#include "EdGraphSchema_K2.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "Misc/MessageDialog.h"
#include "ISinglePropertyView.h"
#include "IStructureDataProvider.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "PropertyHandle.h"
#include "SGraphActionMenu.h"
#include "ScopedTransaction.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Asset/SClingScriptBasePage.h"
#include "Async/Async.h"

#include "Styling/AppStyle.h"
#include "StructUtils/PropertyBag.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/StructOnScope.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SComboButton.h"
#include "EdGraph/EdGraph.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Input/SSearchBox.h"
#include "Widgets/Input/SSegmentedControl.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Layout/SSplitter.h"
#include "Widgets/Layout/SWidgetSwitcher.h"
#include "Widgets/Layout/SWrapBox.h"
#include "Widgets/Text/SMultiLineEditableText.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "ClingScriptViews"

namespace
{
TArray<TWeakPtr<SClingScriptViews>> OpenScriptViews;
}

bool SClingScriptViews::CanApplyExternalEdit(const UClingScriptBlueprint& BP)
{
	for (const auto& Weak : OpenScriptViews)
	{
		if (const auto View = Weak.Pin(); View && View->Asset.Get() == &BP &&
			(View->HasOpenMemberForm() || View->PendingCompile || !View->CanEdit())) return false;
	}
	return true;
}

void SClingScriptViews::NotifyExternalEdit(const UClingScriptBlueprint& BP, bool bCompiled, const FString& Error)
{
	const auto Snapshot = OpenScriptViews;
	for (const auto& Weak : Snapshot)
	{
		if (const auto View = Weak.Pin(); View && View->Asset.Get() == &BP)
		{
			View->OpenDocument();
			if (bCompiled) View->ShowCompileResult(Error.IsEmpty(), Error);
		}
	}
}

void SClingScriptViews::Construct(const FArguments& Args, UClingScriptBlueprint* InAsset)
{
	Asset = InAsset;
	HostTabs = Args._TimelineHost;
	OpenScriptViews.Add(SharedThis(this));
	FString RestoreError;
	if (InAsset && CanEdit()) FClingScriptDocument::RestoreAccepted(*InAsset, RestoreError);
	if (InAsset)
	{
		// SCS edits can arrive during a Kismet compile. Read the settled tree
		// on the next Slate tick, without reopening or saving the user's draft.
		auto TreeChanged = [this](UBlueprint*) { bComponentsDirty = true; };
		InAsset->OnChanged().AddSPLambda(this, TreeChanged);
		InAsset->OnCompiled().AddSPLambda(this, TreeChanged);
	}
	RefreshCompilerHint();
	ClingFileScripts::OnBuildStatusChanged().AddSP(this, &SClingScriptViews::RefreshCompilerHint);
	if (auto* Registry = IAssetRegistry::Get())
	{
		auto Dirty = [this](const FAssetData& Data)
		{
			if (Data.AssetClassPath == UClingScriptBlueprint::StaticClass()->GetClassPathName()) Catalog.InvalidateAssets();
		};
		Registry->OnAssetAdded().AddSPLambda(this, Dirty);
		Registry->OnAssetRemoved().AddSPLambda(this, Dirty);
		Registry->OnAssetUpdated().AddSPLambda(this, Dirty);
		Registry->OnAssetRenamed().AddSPLambda(this, [Dirty](const FAssetData& Data, const FString&) { Dirty(Data); });
		Registry->OnFilesLoaded().AddSPLambda(this, [this] { Catalog.InvalidateAssets(); });
	}
	FieldType = MakeShared<FClingMethodParameter>();
	FieldType->Type = TEXT("int32");
	if (GEditor) GEditor->RegisterForUndo(this);

	ChildSlot
	[
		SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight()
		[
			SNew(SBorder).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder")).Padding(10, 7)
			[
				// Keep compile and discard together when the asset editor narrows.
				SNew(SWrapBox).UseAllottedSize(true).InnerSlotPadding(FVector2D(0, 4))
				+ SWrapBox::Slot().VAlign(VAlign_Center)
				[
					SNew(SSegmentedControl<EView>)
					.IsEnabled_Lambda([this] { return !HasSignatureForm(); })
					.Value_Lambda([this] { return BasePage ? EView::Base : View; })
					.OnValueChanged(this, &SClingScriptViews::SwitchTo)
					.UniformPadding(FMargin(7, 4))
					+ SSegmentedControl<EView>::Slot(EView::Members)
						.Text(LOCTEXT("Members", "Members"))
						.ToolTip(LOCTEXT("MemberHint", "Browse variables and open Blueprint functions and C++ methods in tabs."))
					+ SSegmentedControl<EView>::Slot(EView::Text)
						.Text(LOCTEXT("Text", "C++ Source"))
						.ToolTip(LOCTEXT("TextHint", "Edit all declarations and method bodies in one document."))
					+ SSegmentedControl<EView>::Slot(EView::Base)
						.Text(LOCTEXT("BaseClass", "Base Class"))
						.ToolTip(LOCTEXT("BaseClassHint", "Browse parent source and override C++ virtual methods. Esc returns to the current editor."))
				]
				+ SWrapBox::Slot().VAlign(VAlign_Center).Padding(10, 0, 0, 0)
				[
					SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton")
					.Tag(TEXT("UECling.OpenClassDefaults"))
					.Text(ClingScriptClassDefaults::Label())
					.Visibility_Lambda([this] { return HostTabs.IsValid() ? EVisibility::Visible : EVisibility::Collapsed; })
					.ToolTipText(LOCTEXT("ClassDefaultsHint", "Edit the compiled class defaults, including inherited properties. Compile to see new declarations."))
					.OnClicked_Lambda([Weak = Args._TimelineHost]
					{
						if (auto Tabs = Weak.Pin()) Tabs->TryInvokeTab(FBlueprintEditorTabs::DefaultEditorID);
						return FReply::Handled();
					})
				]
				+ SWrapBox::Slot().VAlign(VAlign_Center).Padding(4, 0, 0, 0)
				[
					SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton")
					.IsEnabled_Lambda([this] { return !BasePage && CanEdit() && !MethodForm && !Adding; })
					.ToolTipText(LOCTEXT("ReparentHint", "Change the parent class of this Script Blueprint"))
					.OnClicked(this, &SClingScriptViews::ChangeParent)
					[
						SNew(SBox).MaxDesiredWidth(152)
						[
							SNew(STextBlock).OverflowPolicy(ETextOverflowPolicy::Ellipsis)
							.Text_Lambda([this]
							{
								return FText::Format(LOCTEXT("Reparent", "Parent: {0}..."),
									Asset.IsValid() && Asset->ParentClass ? Asset->ParentClass->GetDisplayNameText() : INVTEXT("None"));
							})
						]
					]
				]
				+ SWrapBox::Slot().VAlign(VAlign_Center).Padding(6, 0, 0, 0)
				[
					SNew(SComboButton)
					.ButtonStyle(FAppStyle::Get(), "SimpleButton")
					.Visibility_Lambda([this] { return BasePage ? EVisibility::Collapsed : EVisibility::Visible; })
					.IsEnabled_Lambda([this] { return CanEdit() && Level == ELevel::Source; })
					.ToolTipText(LOCTEXT("AssetsHint", "Pick a soft reference or drag an asset onto code. Shift-drop inserts an explicit synchronous load."))
					.OnGetMenuContent(this, &SClingScriptViews::MakeAssetMenu)
					.ButtonContent()[SNew(STextBlock).Text(LOCTEXT("Assets", "Assets"))]
				]
				+ SWrapBox::Slot().VAlign(VAlign_Center).Padding(6, 0)
				[
					SNew(SCheckBox)
					.Visibility_Lambda([this] { return BasePage ? EVisibility::Collapsed : EVisibility::Visible; })
					.IsChecked_Lambda([this] { return bAutoInclude ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
					.OnCheckStateChanged_Lambda([this](ECheckBoxState State) { bAutoInclude = State == ECheckBoxState::Checked; })
					.ToolTipText(LOCTEXT("AutoIncludeHint", "Add unambiguous headers to the draft as you edit. Compilation never rewrites the source."))
					[SNew(STextBlock).Text(LOCTEXT("AutoInclude", "Auto include"))]
				]
				+ SWrapBox::Slot().VAlign(VAlign_Center).Padding(6, 0)
				[
					SNew(SButton).Text(LOCTEXT("ScriptAPI", "Script API"))
					.Visibility_Lambda([this] { return BasePage ? EVisibility::Collapsed : EVisibility::Visible; })
					.IsEnabled_Lambda([this] { return Level == ELevel::Source; })
					.ToolTipText(LOCTEXT("APITip", "Browse script types, fields and methods. Ctrl+Shift+Space"))
					.OnClicked(this, &SClingScriptViews::ToggleBrowser)
				]
				+ SWrapBox::Slot().FillEmptySpace(true).VAlign(VAlign_Center)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center).Padding(6, 0)
					[
						SNew(SBox).WidthOverride(0) // The hint uses only the space left after the actions.
						[
							SNew(STextBlock)
							.OverflowPolicy(ETextOverflowPolicy::Ellipsis)
							.ColorAndOpacity(FSlateColor::UseSubduedForeground())
							.Text_Lambda([this]
							{
								if (BasePage) return LOCTEXT("BaseHint", "Select a method to see its declaration. Esc returns to the draft.");
								return Asset.IsValid() && Asset->bHasMethodDraft
									? LOCTEXT("Draft", "Draft   /   Save keeps unfinished work")
									: LOCTEXT("Projection", "Script Blueprint");
							})
						]
					]
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(6, 0)
					[
						SNew(SButton).Text(LOCTEXT("Revert", "Discard draft"))
						.ButtonStyle(FAppStyle::Get(), "SimpleButton")
						.Visibility_Lambda([this] { return !BasePage && Asset.IsValid() && Asset->bHasMethodDraft ? EVisibility::Visible : EVisibility::Collapsed; })
						.ToolTipText(LOCTEXT("RevertHint", "Restore the last accepted source. Undo to recover the draft."))
						.OnClicked(this, &SClingScriptViews::Revert)
						.IsEnabled_Lambda([this] { return !BasePage && !HasSignatureForm() && CanEdit(); })
					]
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 6, 0)
					[
						SNew(SButton).Text(ClingScriptResults::Title(ClingScriptResults::References))
						.Tag(TEXT("UECling.FindReferences"))
						.IsFocusable(false)
						.IsEnabled_Lambda([this] { return !HasOpenMemberForm(); })
						.Visibility_Lambda([this] { return BasePage ? EVisibility::Collapsed : EVisibility::Visible; })
						.ToolTipText(ClingScriptResults::Label(TEXT("Find references in this class (Alt+Shift+F) or across the project (Shift+F12)."),
							TEXT("查找类内引用 (Alt+Shift+F) 或全局引用 (Shift+F12)")))
						.OnClicked_Lambda([this] { return FindReferences(false); })
					]
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 6, 0)
					[
						SNew(SButton).Text(ClingScriptResults::Title(ClingScriptResults::Compiler))
						.Tag(TEXT("UECling.OpenCompilerResults"))
						.Visibility_Lambda([this] { return BasePage ? EVisibility::Collapsed : EVisibility::Visible; })
						.OnClicked_Lambda([this] { ShowPanel(ClingScriptResults::Compiler); return FReply::Handled(); })
					]
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 6, 0)
					[
						SNew(SButton).Text(ClingCompileTimeline::Title())
						.Tag(TEXT("UECling.OpenCompileTimeline"))
						.Visibility_Lambda([this] { return BasePage ? EVisibility::Collapsed : EVisibility::Visible; })
						.ToolTipText(ClingCompileTimeline::AssetTooltip())
						.OnClicked_Lambda([Weak = Args._TimelineHost]
						{
							if (auto Tabs = Weak.Pin()) Tabs->TryInvokeTab(ClingCompileTimeline::AssetTabId);
							else ClingCompileTimeline::Open();
							return FReply::Handled();
						})
					]
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
					[
						SNew(SButton).Text(LOCTEXT("Compile", "Compile C++"))
						.Visibility_Lambda([this] { return BasePage ? EVisibility::Collapsed : EVisibility::Visible; })
						.ToolTipText_Lambda([this] { return CompilerHint; })
						.ButtonStyle(FAppStyle::Get(), "PrimaryButton")
						.ContentPadding(FMargin(14, 5))
						.IsEnabled_Lambda([this] { return !BasePage && !HasSignatureForm() && CanEdit(); })
						.OnClicked(this, &SClingScriptViews::Compile)
					]
				]
			]
		]
		+ SVerticalBox::Slot().AutoHeight()
		[
			SNew(SHorizontalBox)
			.Visibility_Lambda([this] { return !BasePage && bFinding && Code ? EVisibility::Visible : EVisibility::Collapsed; })
			+ SHorizontalBox::Slot().FillWidth(1).Padding(8, 4)
			[
				SAssignNew(Search, SSearchBox)
				.HintText(LOCTEXT("Find", "Find in this view"))
				.OnTextChanged(this, &SClingScriptViews::UpdateSearch)
				.OnSearch_Lambda([this](SSearchBox::SearchDirection Direction)
				{
					if (Code) Code->GetTextWidget()->AdvanceSearch(Direction == SSearchBox::Previous);
				})
			]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(8, 0)
			[SNew(STextBlock).Text_Lambda([this]
			{
				return Code ? FText::Format(LOCTEXT("Matches", "{0} of {1}"), Code->GetTextWidget()->GetSearchResultIndex(),
					Code->GetTextWidget()->GetNumSearchResults()) : FText::GetEmpty();
			})]
		]
		+ SVerticalBox::Slot().FillHeight(1).Padding(0, 2)
		[
			SNew(SWidgetSwitcher).WidgetIndex_Lambda([this] { return BasePage ? 1 : 0; })
			+ SWidgetSwitcher::Slot()
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot().AutoHeight()[MakeComponentDeclarations()]
				+ SVerticalBox::Slot().FillHeight(1)[MakeEditorArea()]
				+ SVerticalBox::Slot().AutoHeight()[MakeAssistPanel()]
			]
			+ SWidgetSwitcher::Slot()[SAssignNew(BaseArea, SBox)]
		]
		+ SVerticalBox::Slot().AutoHeight()
		[
			SNew(SBorder).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder")).Padding(10, 6)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
				[
					SNew(SBox).MaxDesiredHeight(150)
					[
						SNew(SScrollBox) + SScrollBox::Slot()
						[
							SNew(STextBlock).AutoWrapText(true)
							.ToolTipText_Lambda([this] { return bError ? Status : FText::GetEmpty(); })
							.ColorAndOpacity_Lambda([this] { return bError ? FSlateColor(FStyleColors::Error) : FSlateColor::UseForeground(); })
							.Text_Lambda([this] { return BasePage && !bError ?
								LOCTEXT("BaseStatus", "Override adds a Super call to your draft. Compile to check the signature.") :
								(bCompileFailure ? ClingScriptResults::Label(TEXT("See Compiler Results for details."), TEXT("编译结果中可查看详细信息。")) : Status); })
						]
					]
				]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(8, 0)
				[
					SNew(SButton).Text(LOCTEXT("GoToError", "Go to error"))
					.Visibility_Lambda([this] { return !BasePage && ErrorLine > 0 ? EVisibility::Visible : EVisibility::Collapsed; })
					.OnClicked(this, &SClingScriptViews::GoToError)
				]
				+ SHorizontalBox::Slot().AutoWidth().Padding(8, 0).VAlign(VAlign_Center)
				[
					SNew(STextBlock).ColorAndOpacity(FSlateColor::UseSubduedForeground())
					.Text_Lambda([this]
					{
						const auto Editor = ActiveEditor();
						return Editor ? Editor->GetProviderLabel() : FText::GetEmpty();
					})
					.ToolTipText_Lambda([this]
					{
						const auto Editor = ActiveEditor();
						if (!Editor) return FText::GetEmpty();
						return FText::Format(LOCTEXT("CompletionSource", "{0}\n{1}\nCtrl+Shift+Space opens the project Script API browser."),
							Editor->GetProviderDetail(), Editor->HasLanguageCompletion()
							? LOCTEXT("LanguageSource", "Completion and Ctrl+Space use the language service.")
							: LOCTEXT("BuiltInSource", "Completion and Ctrl+Space use the built-in script index."));
					})
				]
				+ SHorizontalBox::Slot().AutoWidth().Padding(8, 0).VAlign(VAlign_Center)
				[
					SNew(STextBlock).ColorAndOpacity(FSlateColor::UseSubduedForeground())
					.Text_Lambda([this] { return Asset.IsValid() ? FText::FromString(Asset->GetCompilerLabel()) : FText::GetEmpty(); })
					.ToolTipText_Lambda([this]
					{
						return Asset.IsValid() ? FText::Format(LOCTEXT("LastCompiler", "Last successful compile\n{0}"), FText::FromString(Asset->GetCompilerDetail()))
							: FText::GetEmpty();
					})
				]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
				[
					SNew(STextBlock).ColorAndOpacity(FSlateColor::UseSubduedForeground()).Text_Lambda([this]
					{
						const auto Editor = ActiveEditor();
						if (!Editor) return FText::GetEmpty();
						const auto Cursor = Editor->GetCursorLocation();
						return FText::Format(LOCTEXT("Cursor", "Ln {0}    Col {1}"), Cursor.GetLineIndex() + 1, Cursor.GetOffset() + 1);
					})
				]
			]
		]
	];
	OpenDocument();
	if (!RestoreError.IsEmpty() && !bError) SetStatus(FText::FromString(RestoreError), true);
}

SClingScriptViews::~SClingScriptViews()
{
	OpenScriptViews.RemoveAll([](const auto& View) { return !View.IsValid(); });
	if (Asset.IsValid())
	{
		Asset->OnChanged().RemoveAll(this);
		Asset->OnCompiled().RemoveAll(this);
	}
	ClingFileScripts::OnBuildStatusChanged().RemoveAll(this);
	if (GEditor) GEditor->UnregisterForUndo(this);
}

void SClingScriptViews::RefreshCompilerHint()
{
	const FText Preview = FText::FromString(FClingInterpreterSession::PreviewMethodCompiler());
	const FString Last = Asset.IsValid() ? Asset->GetCompilerLabel() : FString();
	CompilerHint = Last.IsEmpty()
		? FText::Format(LOCTEXT("CompilePreview", "Compile the script (F7)\nCurrent environment for methods: {0}"), Preview)
		: FText::Format(LOCTEXT("CompilePreviewAndLast", "Compile the script (F7)\nCurrent environment for methods: {0}\nLast successful compile: {1}"),
			Preview, FText::FromString(Last));
}

TSharedPtr<SClingCodeEditor> SClingScriptViews::ActiveEditor() const
{
	if (BasePage) return nullptr;
	return MethodForm ? MethodForm->GetBodyEditor() : Code;
}

bool SClingScriptViews::CanEdit() const
{
	return Asset.IsValid() && GEditor && !GEditor->PlayWorld;
}

void SClingScriptViews::SetStatus(const FText& Message, bool bFailure)
{
	Status = Message;
	bError = bFailure;
	bCompileFailure = false;
	MethodErrors.Reset();
	ErrorLine = ErrorColumn = 0;
	if (!bFailure || !Asset.IsValid()) return;
	const FString Details = Message.ToString();
	if (Details.StartsWith(TEXT("Line "))) ErrorLine = FCString::Atoi(*Details + 5);
}

FReply SClingScriptViews::GoToError()
{
	if (HasSignatureForm() || ErrorLine <= 0 || !Asset.IsValid()) return FReply::Handled();
	if (View != EView::Text) ShowText();
	else SetLevel(ELevel::Source);
	JumpTo(ErrorLine - 1, ErrorColumn - 1);
	return FReply::Handled().SetUserFocus(Code->GetTextWidget().ToSharedRef(), EFocusCause::SetDirectly);
}

bool SClingScriptViews::ReadDraft()
{
	if (!Asset.IsValid()) return false;
	FString Error;
	if (!FClingScriptDocument::Parse(*Asset, FClingScriptDocument::Read(*Asset), Doc, Error))
	{
		SetStatus(FText::FromString(Error), true);
		return false;
	}
	// A signature form owns a separate pending body until Apply. Re-reading the
	// underlying draft must not discard the headers queued by that body.
	if (View == EView::Members && !MethodForm) AssistedIncludes.Reset();
	MethodTabs.RemoveAll([this](const auto& Tab)
	{
		const auto* M = Doc.Find(Tab.Name);
		return !M || !M->bMethod;
	});
	if (!Selected.IsEmpty() && !Doc.Find(Selected))
	{
		const auto* Method = Doc.Members.FindByPredicate([](const auto& Member) { return Member.bMethod; });
		Selected = Method ? Method->Name : Doc.Members.IsEmpty() ? FString() : Doc.Members[0].Name;
	}
	return true;
}

void SClingScriptViews::OpenDocument()
{
	CloseBase();
	if (!Asset.IsValid()) return;
	ParentPrelude = FClingScriptDocument::EditorParent(Asset->ParentClass);
	ResetAssistance();
	SetStatus(Asset->bHasMethodDraft ? LOCTEXT("Restored", "Draft restored. Compile to apply changes.")
		: Asset->HasCompiledMethod() ? LOCTEXT("Live", "Compiled in this Editor session.")
		: LOCTEXT("Session", "Compile once in this Editor session to run the methods."));
	const bool bParsed = ReadDraft();
	if (bParsed) Doc.RefreshEditorImports();
	if (!bParsed || View == EView::Text) ShowText();
	else ShowMembers();
	RefreshComponentDeclarations();
}

void SClingScriptViews::PostUndo(bool bSuccess)
{
	if (bSuccess && Asset.IsValid())
	{
		FClingScriptCatalog::Invalidate();
		OpenDocument();
	}
}

bool SClingScriptViews::MatchesContext(const FTransactionContext&, const TArray<TPair<UObject*, FTransactionObjectEvent>>& Objects) const
{
	return Objects.ContainsByPredicate([this](const auto& Object) { return Object.Key == Asset.Get(); });
}

void SClingScriptViews::UpdateSearch(const FText& Text)
{
	if (Code && bFinding) Code->GetTextWidget()->BeginSearch(Text);
}

FReply SClingScriptViews::OnPreviewKeyDown(const FGeometry& Geometry, const FKeyEvent& Event)
{
	if (BasePage)
	{
		if (Event.GetKey() != EKeys::Escape) return BasePage->OnPreviewKeyDown(Geometry, Event);
		CloseBase();
		return Code ? FReply::Handled().SetUserFocus(Code->GetTextWidget().ToSharedRef(), EFocusCause::SetDirectly) : FReply::Handled();
	}
	const FReply TabKey = HandleTabKey(Event);
	if (TabKey.IsEventHandled()) return TabKey;
	if (Level == ELevel::Source && !HasOpenMemberForm())
	{
		if (Event.GetKey() == EKeys::F8) return NextError(Event.IsShiftDown() ? -1 : 1);
		if (Event.IsShiftDown() && Event.IsAltDown() && Event.GetKey() == EKeys::F) return FindReferences(false);
		if (Event.IsShiftDown() && Event.GetKey() == EKeys::F12) return FindReferences(true);
	}
	if (Level != ELevel::Source && Event.GetKey() == EKeys::F12) return RevealSource();
	const FReply Assistance = Level == ELevel::Source ? HandleAssistKey(Event) : FReply::Unhandled();
	if (Assistance.IsEventHandled()) return Assistance;
	// Escape must first reach the completion popup inside the body editor.
	if (HasSignatureForm() && Event.GetKey() == EKeys::Escape && !HasLanguageCompletion()) return CancelSignature();
	if (Event.GetKey() == EKeys::F7 && CanEdit()) return Compile();
	if (Event.GetKey() == EKeys::Delete && !Event.IsRepeat() && Tree && Tree->HasFocusedDescendants() &&
		!Tree->GetFilterTextBox()->HasKeyboardFocus() && !Tree->GetFilterTextBox()->HasFocusedDescendants() && CanRemoveSelection())
		return DeleteMember(true);
	if (!Code) return FReply::Unhandled();
	if (Event.GetKey() == EKeys::F && Event.IsControlDown())
	{
		bFinding = true;
		const FText Selection = Code->GetSelectedText();
		if (!Selection.IsEmpty()) Search->SetText(Selection);
		else UpdateSearch(Search->GetText());
		return FReply::Handled().SetUserFocus(Search.ToSharedRef(), EFocusCause::SetDirectly);
	}
	if (bFinding && Event.GetKey() == EKeys::Escape)
	{
		bFinding = false;
		Code->GetTextWidget()->SetSearchText(FText::GetEmpty());
		return FReply::Handled().SetUserFocus(Code->GetTextWidget().ToSharedRef(), EFocusCause::SetDirectly);
	}
	if (bFinding && (Event.GetKey() == EKeys::F3 || (Event.GetKey() == EKeys::Enter && Search->HasFocusedDescendants())))
	{
		Code->GetTextWidget()->AdvanceSearch(Event.IsShiftDown());
		return FReply::Handled();
	}
	return FReply::Unhandled();
}

FReply SClingScriptViews::OnKeyDown(const FGeometry& Geometry, const FKeyEvent& Event)
{
	if (HasSignatureForm() && Event.GetKey() == EKeys::Escape) return CancelSignature();
	return SCompoundWidget::OnKeyDown(Geometry, Event);
}

void SClingScriptViews::JumpTo(int32 LineIndex, int32 Column)
{
	if (!Code || LineIndex < 0) return;
	const SMultiLineEditableText& TextWidget = *Code->GetTextWidget();
	if (LineIndex >= TextWidget.GetTextLineCount()) return;
	FString Line;
	TextWidget.GetTextLine(LineIndex, Line);
	const FTextLocation To(LineIndex, FMath::Clamp(Column, 0, Line.Len()));
	Code->GoTo(To);
	Code->ScrollTo(To);
}

void SClingScriptViews::CloseBase()
{
	if (!BasePage) return;
	BaseArea->SetContent(SNullWidget::NullWidget);
	BasePage.Reset();
}

void SClingScriptViews::SwitchTo(EView Target)
{
	if (!Asset.IsValid()) return;
	if (Target == EView::Base)
	{
		if (!BasePage && !HasSignatureForm())
		{
			BaseArea->SetContent(SAssignNew(BasePage, SClingScriptBasePage, Asset.Get())
				.CanOverride_Lambda([this] { return CanEdit() && !HasOpenMemberForm() && !PendingCompile; })
				.OnOverride(this, &SClingScriptViews::AddOverride));
		}
		return;
	}
	CloseBase();
	if (View == Target) return;
	if (HasSignatureForm())
	{
		SetStatus(LOCTEXT("FormBusy", "Apply or cancel the signature before leaving this view."), true);
		return;
	}
	if (Level != ELevel::Source) SetLevel(ELevel::Source);
	const FTextLocation Cursor = Code ? Code->GetCursorLocation() : FTextLocation(0, 0);
	if (Target == EView::Text)
	{
		// Even a temporarily unbalanced body must remain editable as full text.
		const bool bValid = ReadDraft();
		ShowText();
		if (const auto* M = Doc.Find(Selected); bValid && M)
			JumpTo(M->Line - 1 + (M->bMethod ? Cursor.GetLineIndex() : 0), Cursor.GetOffset());
		return;
	}
	if (!ReadDraft()) return;
	const auto* M = Doc.AtLine(Cursor.GetLineIndex() + 1);
	if (M) Selected = M->Name;
	SetStatus(LOCTEXT("Switched", "Member view uses the same source. Compile to apply edits."));
	ShowMembers();
	if (M && M->bMethod && Cursor.GetLineIndex() >= M->Line - 1)
	{
		const int32 Row = Cursor.GetLineIndex() - M->Line + 1;
		JumpTo(Row, Cursor.GetOffset());
	}
}

namespace
{
	// The asset has no generated.h. These lines are private to the language
	// server. Self has the same type as in the method compiler.
	FString ScriptAnalysisPrelude(const UClingScriptBlueprint& Asset, const FString& ParentPrelude, bool bExpanded)
	{
		FString Include;
		if (const UClass* Parent = Asset.ParentClass) Include = Parent->GetMetaData(TEXT("IncludePath"));
		if (Include.IsEmpty()) Include = TEXT("GameFramework/Actor.h");
		FString Prelude = FString::Printf(TEXT("#include \"%s\"\n#include \"UObject/SoftObjectPtr.h\"\n"), *Include) + ParentPrelude;
		FClingCppClass Components;
		FClingScriptDocument::AppendComponentFields(Asset, Components);
		Prelude += Components.ComponentIncludes;
		Prelude += TEXT("#undef UCLASS\n#define UCLASS(...)\n#undef GENERATED_BODY\n#define GENERATED_BODY(...) public: ");
		if (ParentPrelude.IsEmpty()) Prelude += TEXT("UObject* Self; using Super = ") + FClingScriptDocument::BaseName(Asset.ParentClass) + TEXT(";");
		else Prelude += TEXT("using Super = ") + FClingScriptDocument::BaseName(Asset.ParentClass) + TEXT(";");
		// Expanded already spells out the fields. Source and method fragments
		// need the declarations in GENERATED_BODY to keep their line numbers.
		if (!bExpanded)
			for (const auto& Field : Components.Fields)
				Prelude += TEXT(" ") + Field.Type + TEXT(" ") + Field.Name + TEXT(";");
		Prelude += TEXT(" static UClass* StaticClass(); template<class T> TSoftObjectPtr<T> ScriptAsset(const TCHAR*) const;"
			" template<class T> TSoftClassPtr<T> ScriptClass(const TCHAR*) const;\n");
		// Match the forward-declared receiver type in other scripts' headers.
		if (Asset.ParentClass && ClingScriptMethodEditor::IsMemberName(Asset.GetName()) && !Asset.ConflictsWithNativeClassName())
		{
			const TCHAR* Prefix = Asset.ParentClass->GetPrefixCPP();
			Prelude += FString::Printf(TEXT("#define %sScript %s%s\n"), Prefix, Prefix, *Asset.GetName());
		}
		return Prelude;
	}

	int32 SourceRows(const FString& Text)
	{
		int32 Count = 0;
		for (TCHAR C : Text) if (C == '\n') ++Count;
		return Count;
	}
}

void SClingScriptViews::BuildExpandedContext(FString& Before, FString&) const
{
	if (Asset.IsValid()) Before = ScriptAnalysisPrelude(*Asset, ParentPrelude, true);
}

void SClingScriptViews::BuildContext(FString& Before, FString& After) const
{
	if (!Asset.IsValid()) return;
	Before = ScriptAnalysisPrelude(*Asset, ParentPrelude, false);
	if (View == EView::Members)
	{
		if (MethodForm)
		{
			// Let completion see the proposed parameters without changing the asset.
			FClingMethodSignature Signature;
			FClingScriptDocument Preview;
			FString Error;
			if (!MethodForm->TryRead(Signature, Error) || !ClingScriptMethodEditor::IsMemberName(Signature.Name)) return;
			const FString Proposed = WithAssistedIncludes(Doc.WriteMethod(bNewMethod ? nullptr : Doc.Find(Selected), Signature));
			if (!FClingScriptDocument::Parse(*Asset, Proposed, Preview, Error)) return;
			if (const auto* Method = Preview.Find(Signature.Name); Method && Method->bMethod)
			{
				Before += Proposed.Left(Method->Begin);
				After = Proposed.Mid(Method->End);
			}
			return;
		}
		const auto* M = Doc.Find(Selected);
		if (!M || !M->bMethod) return;
		Before += WithAssistedIncludes(Doc.Text.Left(M->Begin));
		After = Doc.Text.Mid(M->End);
	}
}

bool SClingScriptViews::OnContextLocation(int32 Line, int32 Column)
{
	if (!Asset.IsValid() || !Code || View != EView::Members) return false;
	const auto* M = Doc.Find(Selected);
	if (!M || !M->bMethod) return false;
	Line -= SourceRows(ScriptAnalysisPrelude(*Asset, ParentPrelude, false));
	if (Line < 0) return false;
	// A one-line declaration may have acquired virtual line breaks on either
	// side. Translate the suffix position back to the original document.
	const bool bSplitStart = M->Begin && Doc.Text[M->Begin - 1] != '\n';
	const bool bSplitEnd = M->End < Doc.Text.Len() && Doc.Text[M->End] != '\n' && Doc.Text[M->End] != '\r';
	const SMultiLineEditableText& VisibleText = *Code->GetTextWidget();
	const int32 EndLine = M->Line - 1 + SourceRows(AssistedIncludes) + VisibleText.GetTextLineCount() - 1;
	if (Line > EndLine + int32(bSplitStart))
	{
		Line -= int32(bSplitStart) + int32(bSplitEnd);
		if (bSplitEnd && Line == EndLine)
		{
			const FString Text = FClingScriptDocument::Read(*Asset).Left(M->Begin + AssistedIncludes.Len() + Code->GetText().ToString().Len());
			int32 LastBreak = INDEX_NONE;
			Text.FindLastChar('\n', LastBreak);
			Column += Text.Len() - LastBreak - 1;
		}
	}
	// Do not destroy the active widget inside its own language-service tick.
	AsyncTask(ENamedThreads::GameThread, [Weak = TWeakPtr<SClingScriptViews>(SharedThis(this)), From = TWeakPtr<SClingCodeEditor>(Code), Line, Column]
	{
		const auto Pinned = Weak.Pin();
		if (!Pinned) return;
		auto& Owner = *Pinned;
		if (!Owner.Asset.IsValid() || !Owner.Code || Owner.Code != From.Pin()) return;
		Owner.ReadDraft();
		Owner.ShowText();
		Owner.JumpTo(Line, Column);
		FSlateApplication::Get().SetKeyboardFocus(Owner.Code->GetTextWidget());
	});
	return true;
}

void SClingScriptViews::ShowText()
{
	TGuardValue<bool> Guard(bUpdating, true);
	ResetPreview();
	ResetAssistance();
	FormAssets.Reset();
	MethodForm.Reset();
	DispatcherForm.Reset();
	Adding = 0;
	View = EView::Text;
	bEditing = bFinding = false;
	PropertyView.Reset();
	TabStrip.Reset();
	Right.Reset();
	Tree.Reset();
	DefaultEditor.Reset();
	AddForm.Reset();
	NewName.Reset();
	const uint64 Id = ++NextEditorId;
	Content->SetContent(
		SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight().Padding(12, 7)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
			[
				SNew(SSegmentedControl<ELevel>)
				.Value_Lambda([this] { return Level; })
				.OnValueChanged(this, &SClingScriptViews::SetLevel)
				.UniformPadding(FMargin(10, 3))
				+ SSegmentedControl<ELevel>::Slot(ELevel::Source)
					.Text(LOCTEXT("EditText", "Source"))
					.ToolTip(LOCTEXT("EditTip", "Edit the only document saved in the asset."))
				+ SSegmentedControl<ELevel>::Slot(ELevel::Expanded)
					.Text(LOCTEXT("Impl", "Expanded"))
					.ToolTip(LOCTEXT("ImplTip", "Preview generated component members and Blueprint function declarations and implementations."))
				+ SSegmentedControl<ELevel>::Slot(ELevel::Worker)
					.Text(LOCTEXT("WorkerInput", "Worker C++"))
					.ToolTip(LOCTEXT("WorkerTip", "Generate the C++ for this draft using the compiler's source generator. Does not run or publish it."))
			]
			+ SHorizontalBox::Slot().FillWidth(1).Padding(10, 0).VAlign(VAlign_Center)
			[
				SNew(STextBlock).OverflowPolicy(ETextOverflowPolicy::Ellipsis)
				.ColorAndOpacity(FSlateColor::UseSubduedForeground())
				.Text_Lambda([this]
				{
					if (Level == ELevel::Expanded) return LOCTEXT("ExpandedHint", "Read only   ·   Illustrative UE declarations");
					if (Level == ELevel::Worker) return LOCTEXT("WorkerHint", "Read only   ·   Compiler input for current draft");
					return LOCTEXT("SourceHint", "Script declaration    •    Ctrl+F to find    •    F7 to compile");
				})
			]
			+ SHorizontalBox::Slot().AutoWidth()
			[
				SNew(SButton).Text(LOCTEXT("Reveal", "Go to source  F12"))
				.ToolTipText(LOCTEXT("RevealHint", "Place the cursor in a method body to reveal its original source."))
				.Visibility_Lambda([this] { return Level == ELevel::Source ? EVisibility::Collapsed : EVisibility::Visible; })
				.OnClicked(this, &SClingScriptViews::RevealSource)
			]
		]
		+ SVerticalBox::Slot().FillHeight(1)
		[
			SAssignNew(TextArea, SBox)
			[
				SAssignNew(Code, SClingCodeEditor)
				.DocumentKey(Asset->GetPathName())
				.BuildContext(this, &SClingScriptViews::BuildContext)
				.OnContextLocation(this, &SClingScriptViews::OnContextLocation)
				.Text(FText::FromString(FClingScriptDocument::Read(*Asset)))
				.OnTextChanged(FOnTextChanged::CreateSPLambda(this, [this, Id](const FText& Text)
				{
					if (View == EView::Text && !BasePage && Id == NextEditorId) OnCodeChanged(Text);
				}))
			]
		]);
	if (const auto* M = Doc.Find(Selected); M && Doc.Text == FClingScriptDocument::Read(*Asset))
	{
		Code->GoTo(FTextLocation(M->Line - 1, 0));
	}
}

void SClingScriptViews::ShowMembers()
{
	TGuardValue<bool> Guard(bUpdating, true);
	ResetPreview();
	FormAssets.Reset();
	MethodForm.Reset();
	DispatcherForm.Reset();
	NewName.Reset();
	View = EView::Members;
	Adding = 0;
	Content->SetContent(
		SNew(SSplitter)
		+ SSplitter::Slot().Value(.28f).MinSize(225)
		[
			SNew(SBorder).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder")).Padding(6)
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot().AutoHeight().Padding(5, 4, 5, 8)
				[
					SNew(STextBlock).Font(FAppStyle::GetFontStyle("NormalFontBold"))
					.Text(LOCTEXT("MyBlueprint", "My Blueprint"))
				]
				+ SVerticalBox::Slot().AutoHeight()[SAssignNew(AddForm, SBox)]
				+ SVerticalBox::Slot().FillHeight(1)
				[
					SAssignNew(Tree, SGraphActionMenu)
					.IsEnabled_Lambda([this] { return !HasSignatureForm(); })
					.AutoExpandActionMenu(true).AlphaSortItems(false).ShowFilterTextBox(true).UseSectionStyling(true)
					.OnCollectAllActions(this, &SClingScriptViews::Collect)
					.OnContextMenuOpening(this, &SClingScriptViews::OpenMemberMenu)
					.OnCollectStaticSections_Lambda([](TArray<int32>& Sections) { Sections.Add(Variables); Sections.Add(Functions); Sections.Add(CppFunctions); Sections.Add(Dispatchers); })
					.OnGetSectionTitle_Lambda([](int32 Section)
					{
						if (Section == Dispatchers) return LOCTEXT("Dispatchers", "Event Dispatchers");
						return Section == Variables ? LOCTEXT("Variables", "Variables") : Section == Functions ?
							LOCTEXT("Functions", "Blueprint functions") : LOCTEXT("Native", "C++ methods");
					})
					.OnGetSectionWidget(this, &SClingScriptViews::MakeSection)
					.OnCreateWidgetForAction(this, &SClingScriptViews::MakeRow)
					.OnActionMatchesName_Lambda([](FEdGraphSchemaAction* Action, const FName& Name)
					{
						return Action && Action->GetMenuDescription().ToString() == Name.ToString();
					})
					.OnActionSelected(this, &SClingScriptViews::OnSelected)
				]
			]
		]
		+ SSplitter::Slot().Value(.72f).MinSize(220)
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight()[MakeTabBar()]
			+ SVerticalBox::Slot().FillHeight(1)[SAssignNew(Right, SBox)]
		]);
	Tree->SetSectionExpansion({{Variables, true}, {Functions, true}, {CppFunctions, true}, {Dispatchers, true}});
	SelectInTree();
	ShowSelection();
}

void SClingScriptViews::Collect(FGraphActionListBuilderBase& Actions)
{
	for (const auto& M : Doc.Members)
	{
		const auto* D = !M.bMethod && !M.bCppField ? Doc.FindDelegate(M.Type) : nullptr;
		const int32 Section = D ? Dispatchers : !M.bMethod ? Variables : M.IsCppOnly() ? CppFunctions : Functions;
		Actions.AddAction(MakeShared<FEdGraphSchemaAction>(FText::GetEmpty(), FText::FromString(M.Name),
			FText::FromString(M.Signature()), 0, FText::FromString(D ? D->Signature : M.Type), Section));
	}
}

TSharedRef<SWidget> SClingScriptViews::MemberIcon(const FString& Name, const FSlateBrush* Icon, FSlateColor Color) const
{
	return SNew(SImage)
		.Image_Lambda([this, Name, Icon]
		{
			return MethodErrors.Contains(Name) ? FAppStyle::GetBrush("Icons.ErrorWithColor") : Icon;
		})
		.ColorAndOpacity_Lambda([this, Name, Color] { return MethodErrors.Contains(Name) ? FSlateColor(FLinearColor::White) : Color; })
		.ToolTipText_Lambda([this, Name] { return MethodErrors.FindRef(Name); });
}

TSharedRef<SWidget> SClingScriptViews::MakeRow(FCreateWidgetForActionData* const Data)
{
	const FText Name = Data->Action->GetMenuDescription();
	const auto* M = Doc.Find(Name.ToString());
	if (!M) return SNullWidget::NullWidget;
	const auto& Pin = M->FieldPin;
	const auto* Dispatcher = Data->Action->GetSectionID() == Dispatchers ? Doc.FindDelegate(M->Type) : nullptr;
	FText Detail = FText::FromString(M->bCppField ? TEXT("C++ ") + M->Type : M->Type);
	if (Dispatcher)
	{
		Detail = Dispatcher->Inputs.Num() == 1 ? LOCTEXT("OneInput", "1 input") :
			FText::Format(LOCTEXT("InputCount", "{0} inputs"), FText::AsNumber(Dispatcher->Inputs.Num()));
	}
	const bool bPin = !Pin.PinCategory.IsNone();
	const auto* Icon = Dispatcher ? FAppStyle::GetBrush("GraphEditor.Delegate_16x") : bPin ? FBlueprintEditorUtils::GetIconFromPin(Pin) :
		FAppStyle::GetBrush(M->bMethod ? "GraphEditor.Function_16x" : "Icons.Edit");
	const auto Color = bPin ? GetDefault<UEdGraphSchema_K2>()->GetPinTypeColor(Pin) : FLinearColor::White;
	return SNew(SHorizontalBox).ToolTipText(FText::FromString(M->Signature()))
	+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 3, 6, 3)
	[SNew(SBox).WidthOverride(16).HeightOverride(16)[MemberIcon(M->Name, Icon, Color)]]
	+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
	[SNew(STextBlock).Text(Name).HighlightText(Data->HighlightText).OverflowPolicy(ETextOverflowPolicy::Ellipsis)]
	+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(4, 0, 7, 0)
	[SNew(SBox).MaxDesiredWidth(96)[SNew(STextBlock).Text(Detail).OverflowPolicy(ETextOverflowPolicy::Ellipsis).ColorAndOpacity(FSlateColor::UseSubduedForeground())]];
}

TSharedRef<SWidget> SClingScriptViews::MakeSection(TSharedRef<SWidget>, int32 Section)
{
	auto Add = SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton")
	.Tag(Section == Dispatchers ? FName(TEXT("UECling.Dispatcher.New")) : NAME_None)
	.ToolTipText(Section == Dispatchers ? LOCTEXT("AddDispatcher", "Add an event dispatcher") :
		Section == Variables ? LOCTEXT("AddVariable", "Add Blueprint variable") : Section == Functions ?
		LOCTEXT("AddFunction", "Add a Blueprint function") : LOCTEXT("AddCpp", "Add a C++ method without a Blueprint pin signature"))
	.IsEnabled(this, &SClingScriptViews::CanEdit)
	.OnClicked(this, &SClingScriptViews::BeginAdd, Section)
	[SNew(SImage).Image(FAppStyle::GetBrush("Icons.Plus"))];
	if (Section == CppFunctions)
	{
		return SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
			[SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton").Text(LOCTEXT("CppOverride", "Override"))
				.ToolTipText(LOCTEXT("CppOverrideHint", "Choose a native C++ or Script Blueprint virtual method from a base class."))
				.IsEnabled_Lambda([this] { return CanEdit() && !HasOpenMemberForm(); })
				.OnClicked_Lambda([this] { SwitchTo(EView::Base); return FReply::Handled(); })]
			+ SHorizontalBox::Slot().AutoWidth()[Add];
	}
	if (Section != Functions || !Asset.IsValid() || !UClingScriptBlueprintFactory::InlineParent(Asset->ParentClass)) return Add;
	return SNew(SHorizontalBox)
		+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
		[
			SNew(SComboButton).ButtonStyle(FAppStyle::Get(), "SimpleButton")
			.IsEnabled_Lambda([this] { return CanEdit() && !HasOpenMemberForm(); })
			.OnGetMenuContent(this, &SClingScriptViews::OverrideMenu)
			.ButtonContent()[SNew(STextBlock).Text(LOCTEXT("Override", "Override"))]
		]
		+ SHorizontalBox::Slot().AutoWidth()[Add];
}

TSharedRef<SWidget> SClingScriptViews::OverrideMenu()
{
	FMenuBuilder Menu(true, nullptr);
	FClingMethodInterface Parent;
	FString Error;
	bool bAny = false;
	if (CanEdit() && ReadDraft() && FClingScriptDocument::ParentInterface(Asset->ParentClass, Parent, Error))
	{
		for (const auto& Method : Parent.Methods)
		{
			if (Method.IsCppOnly() || Doc.Find(Method.Name) ||
				!FClingScriptDocument::CanOverride(Asset->ParentClass, FName(*Method.Name))) continue;
			Menu.AddMenuEntry(FText::FromString(Method.Name), FText::FromString(Method.Declaration()), FSlateIcon(),
				FUIAction(FExecuteAction::CreateSP(this, &SClingScriptViews::AddOverride, Method)));
			bAny = true;
		}
	}
	if (!bAny) Menu.AddWidget(SNew(STextBlock).Text(Error.IsEmpty() ?
		LOCTEXT("NoOverrides", "No inherited functions available") : FText::FromString(Error)), FText::GetEmpty());
	return Menu.MakeWidget();
}

void SClingScriptViews::AddOverride(FClingMethodSignature Signature)
{
	if (!CanEdit() || HasOpenMemberForm() || !ReadDraft() || Doc.Find(Signature.Name)) return;
	Signature.bOverride = !Signature.bCppVirtual;
	Signature.bCppOverride = Signature.bCppVirtual;
	FClingScriptDocument Candidate;
	FString Error;
	if (!FClingScriptDocument::Parse(*Asset, Doc.WriteMethod(nullptr, Signature), Candidate, Error))
	{
		SetStatus(FText::FromString(Error), true);
		return;
	}
	const auto* Method = Candidate.Find(Signature.Name);
	if (!Method || (!Method->bOverride && !Method->bCppOverride)) return;
	FScopedTransaction Edit(LOCTEXT("OverrideMember", "Override Script Blueprint function"));
	FClingScriptDocument::SetDraft(*Asset, Candidate.WithTypeIncludes(*Method));
	Selected = Signature.Name;
	OpenDocument();
	if (Signature.bCppVirtual && View == EView::Text) JumpTo(Method->Line - 1, 0);
	SetStatus(LOCTEXT("OverrideAdded", "Override added to the draft. Keep the Super call to run the parent implementation."));
}

void SClingScriptViews::SelectInTree()
{
	TGuardValue<bool> Guard(bUpdating, true);
	if (!Tree->SelectItemByName(FName(*Selected), ESelectInfo::Direct))
		Tree->SelectItemByName(NAME_None, ESelectInfo::Direct);
}

void SClingScriptViews::OnSelected(const TArray<TSharedPtr<FEdGraphSchemaAction>>& Actions, ESelectInfo::Type)
{
	if (bUpdating || HasSignatureForm() || Actions.IsEmpty() || !Actions[0]) return;
	const FString Name = Actions[0]->GetMenuDescription().ToString();
	if (Name == Selected) return;
	if (!ReadForNavigation() || !Doc.Find(Name))
	{
		SelectInTree();
		return;
	}
	Selected = Name;
	ShowSelection();
}

FReply SClingScriptViews::ChangeParent()
{
	if (!CanEdit() || MethodForm || Adding || !ReadDraft()) return FReply::Handled();
	if (UClass* Parent = UClingScriptBlueprintFactory::PickNewParent(*Asset))
	{
		FString Error;
		if (CanEdit() && FClingScriptDocument::Reparent(*Asset, Parent, Error))
		{
			OpenDocument();
			SetStatus(Asset->bHasMethodDraft ? LOCTEXT("ChangedDraftParent", "Parent changed. Your draft is still unpublished.")
				: LOCTEXT("ChangedParent", "Parent changed and Blueprint recompiled."));
		}
		else SetStatus(FText::FromString(Error), true);
	}
	return FReply::Handled();
}

bool SClingScriptViews::CanRemoveDispatcher(const FClingScriptDocument::FMember& Member) const
{
	return !Member.bMethod && !Member.bCppField && Doc.FindDelegate(Member.Type) && Asset.IsValid() &&
		!Asset->NewVariables.ContainsByPredicate([&](const auto& Var) { return Var.VarName == FName(*Member.Name); });
}

bool SClingScriptViews::CanRemoveSelection() const
{
	if (!CanEdit() || View != EView::Members || !Tree || HasOpenMemberForm()) return false;
	const auto* Member = Doc.Find(Selected);
	TArray<TSharedPtr<FEdGraphSchemaAction>> Actions;
	Tree->GetSelectedActions(Actions);
	return Member && (Member->bMethod || CanRemoveDispatcher(*Member)) && Actions.Num() == 1 && Actions[0] &&
		Actions[0]->GetMenuDescription().ToString() == Selected;
}

TSharedPtr<SWidget> SClingScriptViews::OpenMemberMenu()
{
	if (HasOpenMemberForm() || !Doc.Find(Selected)) return nullptr;
	FMenuBuilder Menu(true, nullptr);
	for (const bool bGlobal : {false, true})
	{
		const FText Label = bGlobal ?
			ClingScriptResults::Label(TEXT("Find References in Project  (Shift+F12)"), TEXT("查找全局引用  (Shift+F12)")) :
			ClingScriptResults::Label(TEXT("Find References in Class  (Alt+Shift+F)"), TEXT("查找类内引用  (Alt+Shift+F)"));
		Menu.AddMenuEntry(Label, Label, FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Search"),
			FUIAction(FExecuteAction::CreateSPLambda(this, [this, Name = Selected, bGlobal] { FindReferences(bGlobal, Name); })));
	}
	if (!CanRemoveSelection()) return Menu.MakeWidget();
	const bool bMethod = Doc.Find(Selected)->bMethod;
	Menu.AddMenuSeparator();
	Menu.AddMenuEntry(bMethod ? LOCTEXT("DeleteFunction", "Delete function") : LOCTEXT("DeleteEvent", "Delete dispatcher"),
		bMethod ? LOCTEXT("RemoveFromDraft", "Remove this function from the draft. Compile to publish.") :
			LOCTEXT("KeepDelegate", "Remove the property and keep its C++ delegate type for reuse."),
		FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Delete"),
		FUIAction(FExecuteAction::CreateSPLambda(this, [this, Name = Selected]
		{
			if (Selected == Name) DeleteMember(true);
		})));
	return Menu.MakeWidget();
}

FReply SClingScriptViews::DeleteMember(bool bConfirm)
{
	if (!CanEdit() || View != EView::Members || HasOpenMemberForm()) return FReply::Handled();
	const FString Name = Selected;
	if (!ReadDraft() || Name != Selected) return FReply::Handled();
	const auto* Member = Doc.Find(Name);
	if (!Member || (!Member->bMethod && !CanRemoveDispatcher(*Member))) return FReply::Handled();
	const bool bDispatcher = !Member->bMethod;
	// A macro defines a reusable C++ type, and may even be used in arbitrary
	// method bodies. Removing its property does not own that declaration.
	const FString Updated = Doc.WithoutMember(*Member);
	if (bConfirm && FMessageDialog::Open(EAppMsgType::YesNo, EAppReturnType::No,
		FText::Format(bDispatcher ? LOCTEXT("ConfirmRemoveEvent", "Delete the dispatcher {0} from the draft?\nThe delegate type and C++ references will be kept.") :
			LOCTEXT("ConfirmDelete", "Delete {0} from the draft?\nThe compiled version stays available until the next successful compile."),
			FText::FromString(Name))) != EAppReturnType::Yes) return FReply::Handled();
	if (!CanEdit() || Name != Selected || !Doc.Text.Equals(FClingScriptDocument::Read(*Asset), ESearchCase::CaseSensitive))
		return FReply::Handled();
	FScopedTransaction Edit(bDispatcher ? LOCTEXT("DeleteDispatcher", "Delete Script Blueprint dispatcher") :
		LOCTEXT("DeleteMethod", "Delete Script Blueprint function"));
	FClingScriptDocument::SetDraft(*Asset, Updated);
	const int32 Index = TabIndex(Name);
	if (Index != INDEX_NONE && MethodTabs.Num() > 1)
		Selected = MethodTabs[MethodTabs.IsValidIndex(Index + 1) ? Index + 1 : Index - 1].Name;
	OpenDocument();
	SetStatus(FText::Format(LOCTEXT("Deleted", "Removed {0} from the draft. Compile to apply or undo to restore."), FText::FromString(Name)));
	return FReply::Handled();
}

void SClingScriptViews::ShowSelection()
{
	TGuardValue<bool> Guard(bUpdating, true);
	ResetAssistance();
	const auto* M = Doc.Find(Selected);
	bEditing = bFinding = false;
	++VariableSelection;
	VariableDetails.Reset();
	Right->SetContent(SNullWidget::NullWidget);
	Code.Reset();
	PropertyView.Reset();
	DefaultEditor.Reset();
	if (M && M->bMethod) OpenBody(*M);
	RefreshTabs();
	if (!M)
	{
		if (Doc.Members.IsEmpty())
			Right->SetContent(SNew(SBox).HAlign(HAlign_Center).VAlign(VAlign_Center)
				[SNew(SButton).Text(LOCTEXT("FirstFunction", "Add a function")).OnClicked(this, &SClingScriptViews::BeginAdd, int32(Functions))]);
		else
			Right->SetContent(SNew(SBox).HAlign(HAlign_Center).VAlign(VAlign_Center)
				[SNew(STextBlock).Text(LOCTEXT("PickMember", "Select a member in My Blueprint to open it."))
					.AutoWrapText(true).ColorAndOpacity(FSlateColor::UseSubduedForeground())]);
		return;
	}
	TSharedPtr<SWidget> Editor;
	const auto* Dispatcher = M->bMethod || M->bCppField ? nullptr : Doc.FindDelegate(M->Type);
	if (M->bMethod)
	{
		Right->SetContent(SClingMethodForm::FrameBody(FText::FromString(M->Signature()), Code.ToSharedRef(),
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().AutoWidth()
			[
				SNew(SButton).Text(M->IsCppOnly() || M->bOverride ? LOCTEXT("EditCpp", "Edit in C++ Source") : LOCTEXT("EditSignature", "Edit signature"))
				.IsEnabled(this, &SClingScriptViews::CanEdit)
				.OnClicked(this, &SClingScriptViews::EditSignature, false)
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(4, 0, 0, 0)
			[
				SNew(SButton).Text(LOCTEXT("Delete", "Delete"))
				.ToolTipText(LOCTEXT("RemoveFromDraft", "Remove this function from the draft. Compile to publish."))
				.IsEnabled_Lambda([this] { return CanEdit() && !Adding; })
				.OnClicked(this, &SClingScriptViews::DeleteMember, true)
			]));
		return;
	}
	else if (M->bCppField || Dispatcher)
	{
		FText Hint = LOCTEXT("CppFieldHint",
			"This C++ field belongs to each instance. Its value is not saved or exposed to Blueprint. Edit its initializer in the source.");
		if (Dispatcher)
		{
			TArray<FString> Names;
			TArray<FString> Details;
			Details.Add(LOCTEXT("EventDispatcher", "Event Dispatcher").ToString());
			for (const auto& Input : Dispatcher->Inputs)
			{
				Names.Add(Input.Name);
				Details.Add(UEdGraphSchema_K2::TypeToText(Input.Pin).ToString() + TEXT("  ") + Names.Last());
			}
			if (M->Property.Flags & CPF_BlueprintAssignable)
				Details.Add(LOCTEXT("EventBindable", "Blueprints can bind and unbind events.").ToString());
			if (M->Property.Flags & CPF_BlueprintCallable)
				Details.Add(LOCTEXT("EventCallable", "Blueprints can broadcast this event.").ToString());
			Details.Add(TEXT("\n") + M->Name + TEXT(".Broadcast(") + FString::Join(Names, TEXT(", ")) + TEXT(");"));
			Hint = FText::FromString(FString::Join(Details, TEXT("\n")));
		}
		Editor = SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight().Padding(16, 12, 16, 4)
		[SNew(STextBlock).AutoWrapText(true).Text(Hint)]
		+ SVerticalBox::Slot().AutoHeight().Padding(16, 6)
		[
			SNew(SWrapBox).UseAllottedSize(true).InnerSlotPadding(FVector2D(6, 6))
			+ SWrapBox::Slot()
			[SNew(SButton).ButtonStyle(FAppStyle::Get(), "PrimaryButton")
				.Text(LOCTEXT("EditDispatcher", "Edit dispatcher"))
				.Visibility(Dispatcher ? EVisibility::Visible : EVisibility::Collapsed)
				.IsEnabled(this, &SClingScriptViews::CanEdit)
				.OnClicked(this, &SClingScriptViews::EditDispatcher, false, false)]
			+ SWrapBox::Slot()
			[SNew(SButton).Text(LOCTEXT("DuplicateDispatcher", "Duplicate"))
				.Visibility(Dispatcher ? EVisibility::Visible : EVisibility::Collapsed)
				.ToolTipText(LOCTEXT("IndependentDispatcher", "Copy inputs into a new, independent dispatcher."))
				.IsEnabled(this, &SClingScriptViews::CanEdit)
				.OnClicked(this, &SClingScriptViews::EditDispatcher, true, true)]
			+ SWrapBox::Slot()
			[SNew(SButton).Text(LOCTEXT("Delete", "Delete")).Tag(TEXT("UECling.Dispatcher.Delete"))
				// A successful compile can publish the selection without rebuilding this panel.
				.Visibility_Lambda([this, Name = M->Name]
				{
					const auto* Current = Doc.Find(Name);
					return Current && CanRemoveDispatcher(*Current) ? EVisibility::Visible : EVisibility::Collapsed;
				})
				.ToolTipText(LOCTEXT("KeepDelegate", "Remove the property and keep its C++ delegate type for reuse."))
				.IsEnabled(this, &SClingScriptViews::CanEdit)
				.OnClicked(this, &SClingScriptViews::DeleteMember, true)]
			+ SWrapBox::Slot()
			[SNew(SButton).Text(LOCTEXT("EditCpp", "Edit in C++ Source"))
				.IsEnabled(this, &SClingScriptViews::CanEdit)
				.OnClicked_Lambda([this, Line = M->DeclarationLine]
				{
					ShowText();
					JumpTo(Line - 1, 0);
					return FReply::Handled();
				})]
		];
	}
	else
	{
		Editor = MakeVariableDetails(*M);
	}
	Right->SetContent(
		SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight().Padding(12, 9)
		[
			SNew(STextBlock).Font(FAppStyle::GetFontStyle("NormalFontBold")).AutoWrapText(true).Text(FText::FromString(M->Signature()))
		]
		+ SVerticalBox::Slot().FillHeight(1)
		[Editor.ToSharedRef()]);
}

TSharedRef<SWidget> SClingScriptViews::MakeDefaultValue(const FClingScriptDocument::FMember& Field)
{
	// The standard property widgets work even before the first Blueprint
	// compilation. The temporary value never aliases the live CDO.
	using EType = EPropertyBagPropertyType;
	static const TMap<FString, EType> Kinds = {
		{TEXT("int32"), EType::Int32}, {TEXT("float"), EType::Float}, {TEXT("double"), EType::Double},
		{TEXT("bool"), EType::Bool}, {TEXT("FString"), EType::String}, {TEXT("FName"), EType::Name},
		{TEXT("uint8"), EType::Byte}, {TEXT("int64"), EType::Int64}, {TEXT("FText"), EType::Text},
		{TEXT("FVector2D"), EType::Struct}, {TEXT("FColor"), EType::Struct},
		{TEXT("FVector"), EType::Struct}, {TEXT("FRotator"), EType::Struct}, {TEXT("FLinearColor"), EType::Struct}
	};
	struct FValueScope final : FStructOnScope
	{
		explicit FValueScope(const UPropertyBag* InSchema) : FStructOnScope(InSchema), Schema(InSchema) {}
		TStrongObjectPtr<const UPropertyBag> Schema;
	};
	const FName Key(TEXT("DefaultValue"));
	const FString Type = Field.Type;
	DefaultLiteral = Doc.Content(Field);
	FEdGraphPinType Pin;
	FString Reason;
	if (!Kinds.Contains(Type) || !ClingScriptMethodEditor::MakeFieldPin(Type, Pin, Reason))
	{
		return SNew(STextBlock).AutoWrapText(true).Text(LOCTEXT("UseDefault", "Compile an editable property to set its value in Class Defaults."));
	}
	FPropertyBagPropertyDesc Desc(Key, Kinds.FindChecked(Type), Pin.PinSubCategoryObject.Get());
	// This bag holds one initializer. Forward value-widget hints only. An
	// EditCondition or GetOptions function needs the actual owning instance.
	for (const TCHAR* Hint : {TEXT("ClampMin"), TEXT("ClampMax"), TEXT("UIMin"), TEXT("UIMax"), TEXT("Delta"),
		TEXT("SliderExponent"), TEXT("LinearDeltaSensitivity"), TEXT("NoSpinbox"), TEXT("Units"), TEXT("ForceUnits"),
		TEXT("WheelStep"), TEXT("MaxFractionalDigits"), TEXT("MaxLength"), TEXT("AllowedCharacters"), TEXT("HintText"),
		TEXT("MultiLine"), TEXT("PasswordField"), TEXT("HideAlphaChannel"), TEXT("sRGB"), TEXT("ToolTip")})
	{
		if (const FString* Value = Field.Property.Metadata.Find(Hint)) Desc.MetaData.Emplace(FName(Hint), *Value);
	}
	const auto* Schema = UPropertyBag::GetOrCreateFromDescs(MakeArrayView(&Desc, 1));
	auto Data = MakeShared<FValueScope>(Schema);
	FProperty* Property = FindFProperty<FProperty>(Schema, Key);
	FClingScriptDefault Initial;
	if ((DefaultLiteral.IsEmpty() || Initial.Parse(Type, DefaultLiteral)) &&
		Initial.WriteValue(Property, Data->GetStructMemory(), Type))
	{
		FSinglePropertyParams Args;
		Args.NamePlacement = EPropertyNamePlacement::Hidden;
		Args.bHideResetToDefault = true;
		auto& Properties = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
		PropertyView = Properties.CreateSingleProperty(MakeShared<FStructOnScopeStructureDataProvider>(Data), Key, Args);
		if (PropertyView && PropertyView->HasValidProperty())
		{
			const TWeakPtr<ISinglePropertyView> Current = PropertyView;
			const FSimpleDelegate Changed = FSimpleDelegate::CreateSPLambda(this, [this, Data, Property, Type, Current]
			{
				if (!PropertyView || PropertyView != Current.Pin() || bUpdating) return;
				FClingScriptDefault Value;
				if (Value.ReadValue(Property, Data->GetStructMemory(), Type))
					OnCodeChanged(FText::FromString(Value.Literal(Type)));
			});
			PropertyView->SetOnPropertyValueChanged(Changed);
			PropertyView->GetPropertyHandle()->SetOnChildPropertyValueChanged(Changed);
			return PropertyView.ToSharedRef();
		}
	}
	PropertyView.Reset();
	return SAssignNew(DefaultEditor, SEditableTextBox).Text(FText::FromString(DefaultLiteral))
		.HintText(LOCTEXT("Initializer", "C++ literal")).OnTextChanged(this, &SClingScriptViews::OnCodeChanged);
}

void SClingScriptViews::OnCodeChanged(const FText& Text)
{
	if (bUpdating || !Asset.IsValid() || Level != ELevel::Source) return;
	// Slate owns per-keystroke undo. Save one UE undo point for the whole edit
	// so the user can still undo it after switching to a different widget.
	FScopedTransaction Edit(LOCTEXT("Change", "Edit Script Blueprint source"), !bEditing);
	bEditing = true;
	if (View == EView::Text)
	{
		DiscoverIncludes(FClingScriptDocument::Read(*Asset), Text.ToString());
		FClingScriptDocument::SetDraft(*Asset, WithAssistedIncludes(Text.ToString()));
	}
	else if (const auto* M = Doc.Find(Selected))
	{
		if (!M->bMethod) DefaultLiteral = Text.ToString();
		const FString Updated = Doc.Replace(*M, Text.ToString());
		if (M->bMethod) DiscoverIncludes(FClingScriptDocument::Read(*Asset), Updated);
		FClingScriptDocument::SetDraft(*Asset, WithAssistedIncludes(Updated));
	}
	SetStatus(AssistNotice.IsEmpty() ? LOCTEXT("Changed", "Source changed. Compile to apply the draft.") : FText::FromString(AssistNotice));
	if (Code) QueueAssistance();
}

void SClingScriptViews::OnFormBodyChanged(const FText& Text)
{
	if (!MethodForm || bUpdating || !Asset.IsValid()) return;
	DiscoverIncludes(Doc.Text + TEXT("\n") + PreviousFormBody, Doc.Text + TEXT("\n") + Text.ToString());
	PreviousFormBody = Text.ToString();
	SetStatus(AssistNotice.IsEmpty() ? LOCTEXT("FormChanged", "Body edited. Apply to update the draft.") : FText::FromString(AssistNotice));
	QueueAssistance();
}

FReply SClingScriptViews::EditSignature(bool bNew)
{
	if (!CanEdit() || HasSignatureForm() || !ReadDraft() || !Right) return FReply::Handled();
	const auto* Member = bNew ? nullptr : Doc.Find(Selected);
	if (!bNew && (!Member || !Member->bMethod)) return FReply::Handled();
	if (Member)
	{
		if (Member->IsCppOnly() || Member->bOverride)
		{
			ShowText();
			JumpTo(Member->DeclarationLine - 1, 0);
			SetStatus(LOCTEXT("NativeTip", "Edit this C++ declaration in source. Only UFUNCTION methods have Blueprint pins."));
			return FReply::Handled();
		}
		if (Doc.HasSignatureComments(*Member))
		{
			ShowText();
			JumpTo(Member->DeclarationLine - 1, 0);
			SetStatus(LOCTEXT("Trivia", "Edit this signature in source to preserve its embedded comments."));
			return FReply::Handled();
		}
	}
	bNewMethod = bNew;
	ResetAssistance();
	PreviousFormBody = Member ? Doc.Content(*Member) : FString();
	bEditing = bFinding = false;
	Adding = Functions;
	AddForm->SetContent(SNullWidget::NullWidget);
	Code.Reset();
	DefaultEditor.Reset();
	PropertyView.Reset();
	Right->SetContent(
		SAssignNew(MethodForm, SClingMethodForm)
		.Method(Member)
		.Body(Member ? Doc.Content(*Member) : FString())
		.BuildContext(this, &SClingScriptViews::BuildContext)
		.OnBodyChanged(this, &SClingScriptViews::OnFormBodyChanged)
		.LockName(Member && Asset->FunctionGraphs.ContainsByPredicate([Member](const UEdGraph* Graph)
		{
			return Graph && Graph->GetFName() == FName(*Member->Name);
		}))
		.OnApply(this, &SClingScriptViews::AddMember)
		.OnCancel(this, &SClingScriptViews::CancelSignature));
	NewName = MethodForm->NameBox;
	SetStatus(LOCTEXT("SignatureTip", "Apply updates the signature and body together. Cancel discards both."));
	return FReply::Handled().SetUserFocus(NewName.ToSharedRef(), EFocusCause::SetDirectly);
}

FReply SClingScriptViews::EditDispatcher(bool bNew, bool bDuplicate)
{
	if (!CanEdit() || HasOpenMemberForm() || !Right || !ReadDraft()) return FReply::Handled();
	FClingDispatcherEdit Edit;
	if ((!bNew || bDuplicate) && !Edit.Load(*Asset, Doc, Selected)) return FReply::Handled();
	if (bDuplicate)
	{
		Edit.Name += TEXT("Copy");
		Edit.OriginalName.Reset();
		Edit.ExistingType.Reset();
		Edit.bNative = Edit.bPublished = Edit.bShared = false;
	}
	ResetAssistance();
	bEditing = bFinding = false;
	Adding = Dispatchers;
	AddForm->SetContent(SNullWidget::NullWidget);
	Code.Reset();
	DefaultEditor.Reset();
	PropertyView.Reset();
	Right->SetContent(SAssignNew(DispatcherForm, SClingDispatcherForm, Doc, Edit)
		.OnApply(this, &SClingScriptViews::AddMember)
		.OnCancel(this, &SClingScriptViews::CancelSignature));
	NewName = DispatcherForm->NameBox;
	SetStatus(LOCTEXT("DispatcherDraft", "Apply writes the dispatcher to C++ Source. Compile to publish it to Blueprints."));
	return Edit.bPublished ? FReply::Handled() : FReply::Handled().SetUserFocus(NewName.ToSharedRef(), EFocusCause::SetDirectly);
}

FReply SClingScriptViews::ApplyDispatcher()
{
	if (!CanEdit() || !DispatcherForm || Adding != Dispatchers) return FReply::Handled();
	const auto& Edit = DispatcherForm->GetEdit();
	FString Updated, Error;
	if (!Edit.Write(*Asset, Doc, Updated, Error))
	{
		SetStatus(FText::FromString(Error), true);
		return FReply::Handled();
	}
	if (Updated.Equals(Doc.Text, ESearchCase::CaseSensitive)) return CancelSignature();
	const bool bRenamed = !Edit.OriginalName.IsEmpty() && Edit.OriginalName != Edit.Name;
	Selected = Edit.Name;
	{
		FScopedTransaction Transaction(LOCTEXT("EditDispatcherTransaction", "Edit Script Blueprint event dispatcher"));
		FClingScriptDocument::SetDraft(*Asset, Updated);
	}
	OpenDocument();
	SetStatus(bRenamed ? LOCTEXT("DispatcherRenamed", "Dispatcher renamed. Update any C++ references before compiling.") :
		LOCTEXT("DispatcherApplied", "Dispatcher written to C++ Source. Compile to publish it to Blueprints."));
	return FReply::Handled();
}

FReply SClingScriptViews::CancelSignature()
{
	FormAssets.Reset();
	MethodForm.Reset();
	DispatcherForm.Reset();
	OpenDocument();
	return FReply::Handled();
}

FReply SClingScriptViews::BeginAdd(int32 Section)
{
	if (!CanEdit()) return FReply::Handled();
	if (HasSignatureForm()) return FReply::Handled();
	if (Section == Dispatchers) return EditDispatcher(true, false);
	if (Section == Functions) return EditSignature(true);
	Adding = Section;
	bNewCppVirtual = false;
	TArray<FString> ScriptClasses;
	if (Section == Variables)
	{
		if (bAutoInclude) Catalog.Refresh(*Asset);
		ScriptClasses = Catalog.ClassReferences(Doc, bAutoInclude);
	}
	AddForm->SetContent(
		SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight().Padding(4)
		[
			SAssignNew(NewName, SEditableTextBox)
			.HintText(Section == CppFunctions ? LOCTEXT("CppName", "C++ method name") : LOCTEXT("VariableName", "Variable name"))
			.OnTextCommitted_Lambda([this](const FText&, ETextCommit::Type Commit) { if (Commit == ETextCommit::OnEnter) AddMember(); })
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(4, 0, 4, 6)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
			[
				SNew(SBox)
				[
					Section == CppFunctions ? StaticCastSharedRef<SWidget>(
						SNew(SCheckBox).IsChecked(ECheckBoxState::Unchecked)
						.OnCheckStateChanged_Lambda([this](ECheckBoxState State) { bNewCppVirtual = State == ECheckBoxState::Checked; })
						[SNew(STextBlock).Text(LOCTEXT("Virtual", "Virtual"))]) : SClingMethodForm::FieldPicker(FieldType, MoveTemp(ScriptClasses))
				]
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(4, 0)
			[SNew(SButton).Text(LOCTEXT("Add", "Add")).OnClicked(this, &SClingScriptViews::AddMember)]
			+ SHorizontalBox::Slot().AutoWidth()
			[SNew(SButton).Text(LOCTEXT("Cancel", "Cancel")).OnClicked_Lambda([this]
			{
				Adding = 0;
				AddForm->SetContent(SNullWidget::NullWidget);
				return FReply::Handled();
			})]
		]);
	return FReply::Handled().SetUserFocus(NewName.ToSharedRef(), EFocusCause::SetDirectly);
}

FReply SClingScriptViews::AddMember()
{
	if (DispatcherForm) return ApplyDispatcher();
	if (!CanEdit() || !Adding || !ReadDraft()) return FReply::Handled();
	const FString Name = NewName->GetText().ToString().TrimStartAndEnd();
	const auto* Edited = MethodForm && !bNewMethod ? Doc.Find(Selected) : nullptr;
	if (!ClingScriptMethodEditor::IsMemberName(Name) || (Doc.Find(Name) && Doc.Find(Name) != Edited))
	{
		SetStatus(LOCTEXT("InvalidName", "Choose a unique C++ member name. Self refers to the current object."), true);
		return FReply::Handled();
	}
	FString Error;
	FString Updated;
	FClingMethodSignature Signature;
	if (MethodForm)
	{
		if (!MethodForm->TryRead(Signature, Error))
		{
			SetStatus(FText::FromString(Error), true);
			return FReply::Handled();
		}
		for (const auto& Parameter : Signature.Parameters)
		{
			const FString* Existing = Doc.Imports.Find(Parameter.Type);
			if (Existing && !Parameter.ScriptPath.IsEmpty() && *Existing != Parameter.ScriptPath)
			{
				SetStatus(FText::Format(LOCTEXT("ImportConflict", "A different script already uses the name {0}. Rename one of the assets first."),
					FText::FromString(Parameter.Type)), true);
				return FReply::Handled();
			}
		}
		Updated = Doc.WriteMethod(Edited, Signature);
	}
	else if (Adding == CppFunctions)
	{
		Updated = Doc.Text.Left(Doc.InsertAt) + (bNewCppVirtual ? TEXT("\n\tvirtual void ") : TEXT("\n\tvoid ")) +
			Name + TEXT("()\n\t{\n\t\t\n\t}\n") + Doc.Text.Mid(Doc.InsertAt);
	}
	else Updated = Doc.AppendField(FieldType->Type.TrimStartAndEnd(), Name);
	Updated = WithAssistedIncludes(MoveTemp(Updated));
	// The variable form does not send code-editor keystrokes. Discover its
	// imports before parsing the draft, without changing pending editor edits.
	if (Adding == Variables && bAutoInclude)
	{
		Catalog.Refresh(*Asset);
		const auto Edit = Catalog.Includes(Doc.Text, Updated);
		if (!Edit.Insert.IsEmpty())
		{
			const auto Block = ClingTypedScriptAssets::ReadIncludes(Updated);
			if (Block.bSafe) Updated.InsertAt(Block.Insert, Edit.Insert);
		}
	}
	FClingScriptDocument Candidate;
	if (!FClingScriptDocument::Parse(*Asset, Updated, Candidate, Error))
	{
		SetStatus(FText::FromString(Error), true);
		return FReply::Handled();
	}
	// One form represents exactly one declaration. Free-form type and default
	// entries must not silently reshape the parameter list or the method body.
	const auto* Result = Candidate.Find(Name);
	if (!Result || Result->bMethod != (Adding != Variables) || Result->IsCppOnly() != (Adding == CppFunctions) || Candidate.Members.Num() != Doc.Members.Num() + (Edited ? 0 : 1) ||
		(MethodForm && Result->Parameters.Num() != Signature.Parameters.Num()) ||
		(Edited && !Candidate.Content(*Result).Equals(Doc.Content(*Edited), ESearchCase::CaseSensitive)))
	{
		SetStatus(LOCTEXT("InvalidForm", "Enter one type per row and edit the function body in the code editor."), true);
		return FReply::Handled();
	}
	if (MethodForm)
	{
		if (const auto Body = MethodForm->EditedBody(); Body.IsSet())
		{
			// Validate the declaration first. The body must remain inside its own
			// braces, even if pasted code introduces another method.
			Updated = Candidate.Replace(*Result, Body.GetValue());
			if (!FClingScriptDocument::Parse(*Asset, Updated, Candidate, Error))
			{
				SetStatus(FText::FromString(Error), true);
				return FReply::Handled();
			}
			Result = Candidate.Find(Name);
			if (!Result || !Result->bMethod || !Candidate.Content(*Result).Equals(Body.GetValue(), ESearchCase::CaseSensitive))
			{
				SetStatus(LOCTEXT("InvalidBody", "Enter only the code inside this function's braces."), true);
				return FReply::Handled();
			}
		}
	}
	if (Updated.Equals(FClingScriptDocument::Read(*Asset), ESearchCase::CaseSensitive)) return CancelSignature();
	Updated = Candidate.WithTypeIncludes(*Result);
	FScopedTransaction Edit(LOCTEXT("AddMember", "Edit Script Blueprint member"));
	FClingScriptDocument::SetDraft(*Asset, Updated);
	if (MethodForm) Asset->ScriptAssets.Append(MoveTemp(FormAssets));
	if (Edited)
	{
		const int32 Index = TabIndex(Edited->Name);
		if (Index != INDEX_NONE) MethodTabs[Index].Name = Name;
	}
	Selected = Name;
	OpenDocument();
	if (Result->IsCppOnly()) return EditSignature(false);
	SetStatus(LOCTEXT("Added", "Draft updated. Compile to expose the changes to Blueprints."));
	return FReply::Handled();
}

struct SClingScriptViews::FPendingCompile
{
	explicit FPendingCompile(const UClingScriptBlueprint& BP)
		: Build(BP.GetPathName()), Draft(FClingScriptDocument::Read(BP)), Revision(BP.MethodRevision), Parent(BP.ParentClass) {}

	bool Matches(const UClingScriptBlueprint& BP) const
	{
		return Parent.Get() == BP.ParentClass && Revision == BP.MethodRevision &&
			Draft.Equals(FClingScriptDocument::Read(BP), ESearchCase::CaseSensitive);
	}

	FClingMethodBuild Build;
	FString Draft;
	FGuid Revision;
	TWeakObjectPtr<UClass> Parent;
};

FReply SClingScriptViews::Compile()
{
	CompileDocument();
	return FReply::Handled();
}

bool SClingScriptViews::CompileDocument()
{
	return StartDocumentCompile(FSlateApplication::IsInitialized() && FSlateApplication::Get().IsProcessingInput());
}

bool SClingScriptViews::StartDocumentCompile(bool bInteractive)
{
	if (PendingCompile) return false;
	if (Asset.IsValid() && ClingScriptMCP::IsCompiling(*Asset))
	{
		SetStatus(LOCTEXT("CompilingFromMCP", "MCP is compiling this script. Editing will discard its pending result."));
		return false;
	}
	if (Level != ELevel::Source) SetLevel(ELevel::Source);
	DismissSuggestions();
	if (HasOpenMemberForm())
	{
		SetStatus(LOCTEXT("ApplyMemberFirst", "Apply or cancel the member edit before compiling."), true);
		return false;
	}
	if (!CanEdit()) return false;
	if (!ReadDraft())
	{
		// ShowCompileResult replaces Status. FText::ToString returns a reference.
		const FString ParseError = Status.ToString();
		ShowCompileResult(false, ParseError);
		return false;
	}
	FString Error;
	bEditing = false;
	// Programmatic callers depend on the synchronous return value. A toolbar
	// click or F7 can yield to the editor while the Worker compiles.
	if (bInteractive)
	{
		PendingCompile = MakeShared<FPendingCompile>(*Asset);
		const bool bAccepted = FClingScriptDocument::Compile(*Asset, Error, &PendingCompile->Build);
		if (bAccepted && PendingCompile->Build.HasStarted())
		{
			SetStatus(LOCTEXT("Compiling", "Compiling C++ methods…"));
			ResultPanel(ClingScriptResults::Compiler)->Pending();
			FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateSP(SharedThis(this), &SClingScriptViews::PollCompile));
			return true;
		}
		PendingCompile.Reset();
		ShowCompileResult(bAccepted, Error);
		return bAccepted;
	}
	const bool bCompiled = FClingScriptDocument::Compile(*Asset, Error);
	ShowCompileResult(bCompiled, Error);
	return bCompiled;
}

bool SClingScriptViews::PollCompile(float)
{
	if (!PendingCompile) return false;
	const bool bExit = IsEngineExitRequested();
	if (!bExit && (IsGarbageCollecting() || UE::IsSavingPackage() || GIsTransacting)) return true;
	auto& Build = PendingCompile->Build;
	const bool bCancel = bExit || !CanEdit() || HasOpenMemberForm() || !PendingCompile->Matches(*Asset);
	if (!Build.Poll(bCancel)) return true;
	if (Build.WasCancelled() || !CanEdit() || !PendingCompile->Matches(*Asset))
	{
		Build.Trace.Finish(bExit ? TEXT("cancelled") : TEXT("superseded"));
		PendingCompile.Reset();
		if (!bExit && Asset.IsValid())
		{
			SetStatus(LOCTEXT("ChangedDuringCompile", "Compile inputs changed. The result was discarded."));
			if (CompilerPanel) CompilerPanel->Superseded();
		}
		return false;
	}
	FString Error;
	const bool bCompiled = FClingScriptDocument::Compile(*Asset, Error, &Build);
	if (!bCompiled) Build.Trace.Finish(TEXT("failed"));
	PendingCompile.Reset();
	ShowCompileResult(bCompiled, Error);
	return false;
}

void SClingScriptViews::ShowCompileResult(bool bCompiled, const FString& Error)
{
	RefreshCompilerHint();
	if (bCompiled)
		SetStatus(LOCTEXT("Success", "Compiled. Blueprint variables and C++ methods are up to date."));
	else SetStatus(FText::FromString(Error), true);
	if (!Asset.IsValid()) return;
	const FString Source = FClingScriptDocument::Read(*Asset);
	const FString Output = bCompiled ? Asset->GetCompilerMessages() : Error;
	const auto Messages = ClingScriptDiagnostics::Parse(Output, Asset->GetName(), Doc, Source, bCompiled);
	ResultPanel(ClingScriptResults::Compiler)->Publish(Source, Output, Messages, bCompiled);
	bCompileFailure = !bCompiled;
	if (!bCompiled)
	{
		for (const auto& Item : Messages)
		{
			if (Item->IsError() && Item->bInScript)
			{
				if (!Item->Method.IsEmpty() && !MethodErrors.Contains(Item->Method))
					MethodErrors.Add(Item->Method, FText::FromString(Item->Message));
				if (ErrorLine == 0)
				{
					ErrorLine = Item->Line;
					ErrorColumn = Item->Column;
				}
			}
		}
		ShowPanel(ClingScriptResults::Compiler);
	}
}

TSharedRef<SClingScriptResults> SClingScriptViews::ResultPanel(FName Tab)
{
	auto& Panel = Tab == ClingScriptResults::Compiler ? CompilerPanel : ReferencePanel;
	if (!Panel) Panel = SNew(SClingScriptResults, TWeakPtr<SClingScriptViews>(SharedThis(this)), Tab);
	return Panel.ToSharedRef();
}

TSharedRef<SClingScriptResults> SClingScriptViews::ShowPanel(FName Tab)
{
	const auto Panel = ResultPanel(Tab);
	if (auto Tabs = HostTabs.Pin()) Tabs->TryInvokeTab(Tab);
	return Panel;
}

FReply SClingScriptViews::NextError(int32 Step)
{
	return ShowPanel(ClingScriptResults::Compiler)->Move(Step);
}

FReply SClingScriptViews::FindReferences(bool bGlobal, FString Name)
{
	if (HasOpenMemberForm() || !Asset.IsValid()) return FReply::Handled();
	if (Name.IsEmpty() && Code && Code->GetTextWidget()->HasKeyboardFocus())
	{
		Name = Code->GetSelectedText().ToString().TrimStartAndEnd();
		if (Name.IsEmpty())
		{
			FString Line;
			const auto At = Code->GetCursorLocation();
			Code->GetTextWidget()->GetTextLine(At.GetLineIndex(), Line);
			Name = ClingScriptReferences::WordAt(Line, At.GetOffset());
		}
	}
	if (Name.IsEmpty()) Name = Selected;
	ShowPanel(ClingScriptResults::References)->Find(Name, bGlobal);
	return FReply::Handled();
}

bool SClingScriptViews::RevealResult(const ClingScriptReferences::FHit& Hit)
{
	if (!Asset.IsValid()) return false;
	if (Hit.Target == Asset->GetPathName()) return RevealHere(Hit);
	if (!GEditor || IsGarbageCollecting() || UE::IsSavingPackage()) return false;
	// The only package resolved by navigation is the result the user chose.
	auto* Peer = Cast<UClingScriptBlueprint>(FSoftObjectPath(Hit.Target).TryLoad());
	if (!Peer || !Peer->bNativeMethod) return false;
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!Editors->FindEditorForAsset(Peer, true) && !Editors->OpenEditorForAsset(Peer)) return false;
	auto* Editor = Editors->FindEditorForAsset(Peer, true);
	const auto Tabs = Editor ? Editor->GetAssociatedTabManager() : nullptr;
	if (!Tabs || !Tabs->TryInvokeTab(ClingScriptBlueprintSourceTabId)) return false;
	for (const auto& Weak : OpenScriptViews)
		if (const auto V = Weak.Pin(); V && V->Asset.Get() == Peer && V->HostTabs.Pin() == Tabs)
			return V->RevealHere(Hit);
	return false;
}

bool SClingScriptViews::RevealHere(const ClingScriptReferences::FHit& Hit)
{
	if (!Asset.IsValid() || HasOpenMemberForm() || Hit.Line < 1) return false;
	const FString Source = FClingScriptDocument::Read(*Asset);
	if (FCrc::StrCrc32(*Source) != Hit.Revision) return false;
	if (auto Tabs = HostTabs.Pin()) Tabs->TryInvokeTab(ClingScriptBlueprintSourceTabId);
	CloseBase();
	const int32 Line = Hit.Line - 1, Column = FMath::Max(0, Hit.Column - 1);
	// Prefer a real member editor. A broken declaration or an error in a
	// signature must remain reachable in the full, possibly invalid draft.
	bool bInBody = false;
	if (View == EView::Members && !Hit.Member.IsEmpty() && ReadForNavigation())
	{
		if (const auto* M = Doc.Find(Hit.Member); M && M->bMethod && Hit.Line >= M->Line)
		{
			int32 Start = M->Begin;
			while (Start > 0 && Source[Start - 1] != '\n') --Start;
			const int32 Prefix = Hit.Line == M->Line ? M->Begin - Start : 0;
			const int32 BodyRow = Hit.Line - M->Line;
			if (Column >= Prefix)
			{
				Selected = M->Name;
				SelectInTree();
				ShowSelection();
				if (Code && BodyRow < static_cast<const SMultiLineEditableText&>(*Code->GetTextWidget()).GetTextLineCount())
				{
					JumpTo(BodyRow, Column - Prefix);
					bInBody = true;
				}
			}
		}
	}
	if (!bInBody)
	{
		if (View != EView::Text) ShowText();
		else SetLevel(ELevel::Source);
		if (!Code) return false;
		JumpTo(Line, Column);
	}
	FSlateApplication::Get().SetKeyboardFocus(Code->GetTextWidget(), EFocusCause::SetDirectly);
	return true;
}

FReply SClingScriptViews::Revert()
{
	if (CanEdit() && !HasSignatureForm())
	{
		FScopedTransaction Edit(LOCTEXT("Restore", "Discard Script Blueprint draft"));
		FClingScriptDocument::DiscardDraft(*Asset);
		OpenDocument();
	}
	return FReply::Handled();
}

#undef LOCTEXT_NAMESPACE
