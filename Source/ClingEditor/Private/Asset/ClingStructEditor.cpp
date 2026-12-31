#include "Asset/ClingStructEditor.h"
#include "Asset/ClingScriptStructFactory.h"

#include "Asset/ClingStructDocument.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptWorkspaceMenu.h"
#include "DetailWidgetRow.h"
#include "Editor.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "IDetailChildrenBuilder.h"
#include "IDetailsView.h"
#include "IPropertyTypeCustomization.h"
#include "PropertyEditorModule.h"
#include "PropertyHandle.h"
#include "PropertyPath.h"
#include "ScopedTransaction.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Styling/AppStyle.h"
#include "Styling/CoreStyle.h"
#include "UObject/UnrealType.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Input/SSearchBox.h"
#include "Widgets/Input/SSegmentedControl.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Text/STextBlock.h"
#include "Widgets/Text/SMultiLineEditableText.h"

#define LOCTEXT_NAMESPACE "ClingStructEditor"

static const FName ClingStructTab(TEXT("ClingScriptStruct_Declaration"));

// Only this editor customizes the summary. All expanded rows use UE property
// handles, including the asset picker, array checkbox and default value editors.
class FClingStructFieldDetails final : public IPropertyTypeCustomization
{
public:
	static TSharedRef<IPropertyTypeCustomization> Make() { return MakeShared<FClingStructFieldDetails>(); }

	virtual void CustomizeHeader(TSharedRef<IPropertyHandle> Handle, FDetailWidgetRow& Row, IPropertyTypeCustomizationUtils&) override
	{
		const auto Name = Handle->GetChildHandle(GET_MEMBER_NAME_CHECKED(FClingStructField, Name));
		Row.NameContent()
		[
			SNew(STextBlock).Font(IPropertyTypeCustomizationUtils::GetRegularFont())
			.Text_Lambda([Name]
			{
				FString Value;
				if (Name && Name->GetValue(Value) == FPropertyAccess::Success && !Value.IsEmpty())
					return FText::FromString(Value);
				return LOCTEXT("NewField", "New field");
			})
		]
		.ValueContent().MinDesiredWidth(200)
		[
			SNew(STextBlock).Font(FCoreStyle::GetDefaultFontStyle("Mono", 9))
			.Text_Lambda([Handle]
			{
				void* Data = nullptr;
				const auto* Struct = Handle->IsValidHandle() ? CastField<FStructProperty>(Handle->GetProperty()) : nullptr;
				if (!Struct || Struct->Struct != FClingStructField::StaticStruct() ||
					Handle->GetValueData(Data) != FPropertyAccess::Success || !Data)
					return FText::GetEmpty();
				return FText::FromString(ClingScriptStructPrivate::DisplayType(*static_cast<const FClingStructField*>(Data)));
			})
		];
	}

	virtual void CustomizeChildren(TSharedRef<IPropertyHandle> Handle, IDetailChildrenBuilder& Children, IPropertyTypeCustomizationUtils&) override
	{
		uint32 Count = 0;
		Handle->GetNumChildren(Count);
		for (uint32 Index = 0; Index < Count; ++Index)
		{
			if (const auto Child = Handle->GetChildHandle(Index)) Children.AddProperty(Child.ToSharedRef());
		}
	}
};

UClingScriptStructFactory::UClingScriptStructFactory()
{
	SupportedClass = UClingScriptStruct::StaticClass();
	bCreateNew = true;
	bEditAfterNew = true;
}

UObject* UClingScriptStructFactory::FactoryCreateNew(UClass* Class, UObject* Parent, FName Name, EObjectFlags Flags,
	UObject*, FFeedbackContext*)
{
	if (Class != UClingScriptStruct::StaticClass()) return nullptr;
	return NewObject<UClingScriptStruct>(Parent, Name, Flags | RF_Transactional);
}

UClass* FClingStructActions::GetSupportedClass() const
{
	return UClingScriptStruct::StaticClass();
}

void FClingStructActions::OpenAssetEditor(const TArray<UObject*>& Objects, TSharedPtr<IToolkitHost> Host)
{
	for (UObject* Object : Objects)
		if (auto* Definition = Cast<UClingScriptStruct>(Object))
			MakeShared<FClingStructEditor>()->Init(Definition, Host);
}

void FClingStructEditor::Init(UClingScriptStruct* InAsset, TSharedPtr<IToolkitHost> Host)
{
	Asset = InAsset;
	bText = FClingStructDocument::HasDraft(*InAsset);
	RefreshBuildStatus();
	ClingFileScripts::OnBuildStatusChanged().AddSP(this, &FClingStructEditor::RefreshBuildStatus);
	if (GEditor) GEditor->RegisterForUndo(this);
	const auto Layout = FTabManager::NewLayout("ClingScriptStruct_Layout_v2")->AddArea(
		FTabManager::NewPrimaryArea()->SetOrientation(Orient_Vertical)->Split(
			FTabManager::NewStack()->AddTab(ClingStructTab, ETabState::OpenedTab)));
	InitAssetEditor(Host ? EToolkitMode::WorldCentric : EToolkitMode::Standalone, Host, GetToolkitFName(), Layout, true, true, InAsset);
}

FClingStructEditor::~FClingStructEditor()
{
	ClingFileScripts::OnBuildStatusChanged().RemoveAll(this);
	if (GEditor) GEditor->UnregisterForUndo(this);
}

void FClingStructEditor::RefreshBuildStatus()
{
	// The file service is project-wide. A successful build does not imply
	// that this particular asset has exported a header or registered a type.
	const auto Status = ClingFileScripts::GetStatus();
	BuildLabel = LOCTEXT("Status", "Script Build Status");
	BuildDetail = FText::FromString(Status.Message);
	if (Status.Phase == TEXT("queued")) BuildLabel = LOCTEXT("QueuedStatus", "Build queued");
	else if (Status.Phase == TEXT("building")) BuildLabel = LOCTEXT("Building", "Building scripts...");
	else if (Status.Phase == TEXT("waiting_for_safe_update")) BuildLabel = LOCTEXT("Waiting", "Waiting to apply");
	else if (Status.Phase.EndsWith(TEXT("_failed")) || Status.Phase == TEXT("registration_incomplete"))
		BuildLabel = LOCTEXT("Failed", "Script build failed");
	else if (Status.Phase == TEXT("migration_required")) BuildLabel = LOCTEXT("Session", "Migration required");
	else if (Status.Phase == TEXT("active") && Asset.IsValid() && !Asset->IncludePath.IsEmpty())
	{
		const auto& Reflection = ClingFileScripts::GetLatestReflection();
		const FString File = FPaths::ProjectDir() / ClingFileScripts::SourceDirectory() / Asset->IncludePath;
		const auto* Native = Reflection.Structs.FindByPredicate([&](const auto& Type)
		{
			return FPaths::IsSamePath(Type.SourceFile, File) && Type.ClassPath.EndsWith(TEXT(".") + Asset->CppType.Mid(1));
		});
		if (Native && Reflection.SessionPackage.IsEmpty() && Reflection.Generation == Status.ActiveGeneration)
		{
			BuildLabel = LOCTEXT("Registered", "Type registered");
			BuildDetail = FText::FromString(Native->ClassPath + TEXT("\n") + Status.Message);
		}
	}
}

void FClingStructEditor::RegisterTabSpawners(const TSharedRef<FTabManager>& Manager)
{
	WorkspaceMenuCategory = Manager->AddLocalWorkspaceMenuCategory(GetBaseToolkitName());
	FAssetEditorToolkit::RegisterTabSpawners(Manager);
	Manager->RegisterTabSpawner(ClingStructTab, FOnSpawnTab::CreateSP(this, &FClingStructEditor::Spawn))
		.SetDisplayName(LOCTEXT("Tab", "Structure")).SetGroup(WorkspaceMenuCategory.ToSharedRef());
}

void FClingStructEditor::UnregisterTabSpawners(const TSharedRef<FTabManager>& Manager)
{
	Manager->UnregisterTabSpawner(ClingStructTab);
	FAssetEditorToolkit::UnregisterTabSpawners(Manager);
}

bool FClingStructEditor::MatchesContext(const FTransactionContext&, const TArray<TPair<UObject*, FTransactionObjectEvent>>& Objects) const
{
	return Objects.ContainsByPredicate([this](const auto& Item) { return Item.Key == Asset.Get(); });
}

void FClingStructEditor::PostUndo(bool bSuccess)
{
	if (!bSuccess || !Asset.IsValid() || !Content) return;
	bText = FClingStructDocument::HasDraft(*Asset);
	Refresh();
}

bool FClingStructEditor::CanEdit() const
{
	return Asset.IsValid() && GEditor && !GEditor->PlayWorld;
}

TSharedRef<SDockTab> FClingStructEditor::Spawn(const FSpawnTabArgs&)
{
	FDetailsViewArgs Args;
	Args.bUpdatesFromSelection = false;
	Args.bHideSelectionTip = true;
	Args.bShowPropertyMatrixButton = false;
	Args.NameAreaSettings = FDetailsViewArgs::HideNameArea;
	Details = FModuleManager::LoadModuleChecked<FPropertyEditorModule>("PropertyEditor").CreateDetailView(Args);
	// The toolkit owns one Compile button in both views. Keep the CallInEditor
	// action available in standalone Details panels outside this toolkit.
	Details->SetIsCustomRowVisibleDelegate(FIsCustomRowVisible::CreateLambda([](FName Row, FName)
	{
		return Row != GET_FUNCTION_NAME_CHECKED(UClingScriptStruct, CompileScriptStruct);
	}));
	Details->RegisterInstancedCustomPropertyTypeLayout(FClingStructField::StaticStruct()->GetFName(),
		FOnGetPropertyTypeCustomizationInstance::CreateStatic(&FClingStructFieldDetails::Make));
	const auto Tab = SNew(SDockTab)
	[
		SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight()
		[
			SNew(SBorder).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder")).Padding(10, 7)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
				[
					SNew(SSegmentedControl<bool>)
					.Value_Lambda([this] { return bText; })
					.OnValueChanged(this, &FClingStructEditor::Switch)
					.UniformPadding(FMargin(14, 4))
					+ SSegmentedControl<bool>::Slot(false).Text(LOCTEXT("Fields", "Fields"))
					+ SSegmentedControl<bool>::Slot(true).Text(LOCTEXT("Source", "C++ Source"))
				]
				+ SHorizontalBox::Slot().AutoWidth().Padding(10, 0, 0, 0).VAlign(VAlign_Center)
				[
					SNew(SComboButton)
					.ToolTipText(LOCTEXT("MethodsHint", "Jump to a method or insert a definition into the C++ draft."))
					.OnGetMenuContent(this, &FClingStructEditor::MethodMenu)
					.ButtonContent()[SNew(STextBlock).Text(LOCTEXT("Methods", "Methods"))]
				]
				+ SHorizontalBox::Slot().FillWidth(1).Padding(15, 0).VAlign(VAlign_Center)
				[
					SNew(STextBlock).ColorAndOpacity(FSlateColor::UseSubduedForeground())
					.Text_Lambda([this]
					{
						if (!Asset.IsValid()) return FText::GetEmpty();
						const FString Package = Asset->GetPackage()->GetName();
						return FText::FromString(TEXT("#include \"") + Package.Mid(1) + TEXT(".h\""));
					})
				]
				+ SHorizontalBox::Slot().AutoWidth().Padding(5, 0).VAlign(VAlign_Center)
				[
					SNew(SBox).WidthOverride(190)
					.Visibility_Lambda([this] { return bText ? EVisibility::Visible : EVisibility::Collapsed; })
					[
						SAssignNew(Search, SSearchBox)
						.HintText(LOCTEXT("Find", "Find (Ctrl+F)"))
						.DelayChangeNotificationsWhileTyping(false)
						.OnKeyDownHandler(this, &FClingStructEditor::OnKey)
						.OnTextChanged_Lambda([this](const FText& Query)
						{
							if (Code) Code->GetTextWidget()->BeginSearch(Query);
						})
						.OnSearch_Lambda([this](SSearchBox::SearchDirection Direction)
						{
							if (Code) Code->GetTextWidget()->AdvanceSearch(Direction == SSearchBox::Previous);
						})
					]
				]
				+ SHorizontalBox::Slot().AutoWidth().Padding(5, 0)
				[
					SNew(SButton).Text(LOCTEXT("Discard", "Discard draft"))
					.Visibility_Lambda([this] { return Asset.IsValid() && FClingStructDocument::HasDraft(*Asset)
						? EVisibility::Visible : EVisibility::Collapsed; })
					.OnClicked(this, &FClingStructEditor::Discard).IsEnabled(this, &FClingStructEditor::CanEdit)
				]
				+ SHorizontalBox::Slot().AutoWidth()
				[
					SNew(SButton).Text(LOCTEXT("Compile", "Compile Script Struct"))
					.ToolTipText(LOCTEXT("CompileHint", "Generate headers and request compilation. In C++ Source, press F7."))
					.ButtonStyle(FAppStyle::Get(), "PrimaryButton").ContentPadding(FMargin(14, 5))
					.OnClicked(this, &FClingStructEditor::Compile).IsEnabled(this, &FClingStructEditor::CanEdit)
				]
			]
		]
		+ SVerticalBox::Slot().FillHeight(1).Padding(0, 2)
		[SAssignNew(Content, SBox)]
		+ SVerticalBox::Slot().AutoHeight().Padding(10, 6)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
			[
				SNew(STextBlock).AutoWrapText(true)
				.ColorAndOpacity_Lambda([this] { return Error.IsEmpty() ? FSlateColor::UseForeground() : FSlateColor(FStyleColors::Error); })
				.Text_Lambda([this]
				{
					if (!Error.IsEmpty()) return FText::FromString(Error);
					if (Asset.IsValid() && FClingStructDocument::HasDraft(*Asset))
						return LOCTEXT("Draft", "Save keeps the draft. Switch to Fields to apply, or compile to update the generated header.");
					if (!RequestStatus.IsEmpty()) return RequestStatus;
					return LOCTEXT("Hint", "Edit reflected fields here or use Methods to add Blueprint calls and C++ helpers.");
				})
			]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(10, 0)
			[
				SNew(STextBlock).ColorAndOpacity(FSlateColor::UseSubduedForeground())
				.Text_Lambda([this] { return Code ? Code->GetProviderLabel() : FText::GetEmpty(); })
				.ToolTipText_Lambda([this] { return Code ? Code->GetProviderDetail() : FText::GetEmpty(); })
			]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
			[
				SNew(SButton)
				.Text_Lambda([this] { return BuildLabel; })
				.ToolTipText_Lambda([this] { return BuildDetail; })
				.OnClicked_Lambda([] { ClingScriptWorkspaceMenu::ShowBuildStatus(); return FReply::Handled(); })
			]
		]
	];
	Refresh();
	ActiveTab = Tab;
	return Tab;
}

void FClingStructEditor::Refresh()
{
	TGuardValue<bool> Guard(bUpdating, true);
	bEditing = false;
	Error.Reset();
	RequestStatus = FText::GetEmpty();
	Search->SetText(FText::GetEmpty());
	if (bText)
	{
		FString Text;
		if (FClingStructDocument::Read(*Asset, Text, Error))
		{
			Content->SetContent(SAssignNew(Code, SClingCodeEditor)
				.DocumentKey(Asset->GetPathName())
				.BuildContext_Lambda([Weak = TWeakObjectPtr<UClingScriptStruct>(Asset.Get())](FString& Before, FString&)
				{
					Before = TEXT("#include \"CoreMinimal.h\"\n#include \"UObject/ObjectMacros.h\"\n");
					if (!Weak.IsValid()) return;
					TSet<FString> Included;
					ClingScriptStructPrivate::FResolvedParent Base;
					FString BaseError;
					if (ClingScriptStructPrivate::ResolveParent(Weak->ParentStruct, Base, BaseError) && !Base.Include.IsEmpty())
					{
						Included.Add(Base.Include);
						Before += FString::Printf(TEXT("#include \"%s\"\n"), *Base.Include);
					}
					for (const auto& Field : Weak->Fields)
					{
						if (Field.Type != EClingStructField::ScriptStruct) continue;
						const auto* Child = Field.Struct.Get();
						if (!Child || Child->IncludePath.IsEmpty() || Included.Contains(Child->IncludePath)) continue;
						Included.Add(Child->IncludePath);
						Before += FString::Printf(TEXT("#include \"%s\"\n"), *Child->IncludePath);
					}
					Before += TEXT("#undef GENERATED_BODY\n#define GENERATED_BODY(...)\n");
				})
				.OnKeyDownHandler(this, &FClingStructEditor::OnKey)
				.Text(FText::FromString(Text)).OnTextChanged(this, &FClingStructEditor::Edit));
			return;
		}
		bText = false;
	}
	Code.Reset();
	Details->SetObject(Asset.Get(), true);
	Content->SetContent(Details.ToSharedRef());
	const auto* Class = UClingScriptStruct::StaticClass();
	FProperty* Array = FindFProperty<FArrayProperty>(Class, GET_MEMBER_NAME_CHECKED(UClingScriptStruct, Fields));
	Details->ScrollPropertyIntoView(*FPropertyPath::Create(Array), true);
}

TSharedRef<SWidget> FClingStructEditor::MethodMenu()
{
	FMenuBuilder Menu(true, nullptr);
	FString Text, Reason;
	TArray<FClingStructDocument::FLocation> Entries;
	if (!Asset.IsValid() || !FClingStructDocument::Read(*Asset, Text, Reason) ||
		!FClingStructDocument::ListMethods(Text, Entries, Reason))
	{
		Menu.AddMenuEntry(LOCTEXT("RepairDraft", "Review C++ draft"), FText::FromString(Reason), FSlateIcon(),
			FUIAction(FExecuteAction::CreateSP(this, &FClingStructEditor::Switch, true)));
		return Menu.MakeWidget();
	}
	if (!Entries.IsEmpty())
	{
		Menu.BeginSection(TEXT("Jump"), LOCTEXT("Jump", "Go to method"));
		for (const auto& Entry : Entries)
		{
			const FString Kind = Entry.Kind == EClingStructMethod::Cpp ? TEXT("C++") :
				Entry.Kind == EClingStructMethod::Pure ? TEXT("BlueprintPure") : TEXT("BlueprintCallable");
			Menu.AddMenuEntry(FText::FromString(Entry.Signature + TEXT("   ·   ") + Kind),
				FText::Format(LOCTEXT("MethodLine", "Go to line {0}"), Entry.Line + 1), FSlateIcon(),
				FUIAction(FExecuteAction::CreateSP(this, &FClingStructEditor::JumpToMethod, Entry.Line)));
		}
		Menu.EndSection();
	}
	Menu.BeginSection(TEXT("Create"), LOCTEXT("Add", "Add to draft"));
	auto Item = [&](EClingStructMethod Kind, const FText& Title, const FText& Hint)
	{
		Menu.AddMenuEntry(Title, Hint, FSlateIcon(), FUIAction(
			FExecuteAction::CreateSP(this, &FClingStructEditor::AddMethod, Kind),
			FCanExecuteAction::CreateSP(this, &FClingStructEditor::CanEdit)));
	};
	Item(EClingStructMethod::Callable, LOCTEXT("Action", "Blueprint action"), LOCTEXT("ActionHint", "Modify the struct through a reference input."));
	Item(EClingStructMethod::Pure, LOCTEXT("Query", "Blueprint pure function"), LOCTEXT("QueryHint", "Read a const struct and return a value."));
	Item(EClingStructMethod::Cpp, LOCTEXT("Helper", "C++ helper"), LOCTEXT("HelperHint", "Call this method directly from C++. No Blueprint node."));
	Menu.EndSection();
	return Menu.MakeWidget();
}

void FClingStructEditor::JumpToMethod(int32 Line)
{
	Switch(true);
	if (!Code || Line < 0) return;
	const SMultiLineEditableText& Widget = *Code->GetTextWidget();
	if (Line >= Widget.GetTextLineCount()) return;
	const FTextLocation Position(Line, 0);
	Code->GoTo(Position);
	Code->ScrollTo(Position);
	FSlateApplication::Get().SetKeyboardFocus(Code->GetTextWidget(), EFocusCause::SetDirectly);
}

void FClingStructEditor::AddMethod(EClingStructMethod Kind)
{
	if (!CanEdit()) return;
	Switch(true);
	if (!Code) return;
	FString Text = Code->GetText().ToString();
	int32 Line;
	if (!FClingStructDocument::AppendMethod(Text, Kind, Line, Error)) return;
	bEditing = false;
	Code->SetText(FText::FromString(Text));
	JumpToMethod(Line);
}

void FClingStructEditor::Switch(bool bSource)
{
	if (!Asset.IsValid() || bSource == bText) return;
	if (!bSource && !FClingStructDocument::Apply(*Asset, Error)) return;
	bText = bSource;
	Refresh();
}

void FClingStructEditor::Edit(const FText& Text)
{
	if (!bText || bUpdating || !Asset.IsValid()) return;
	FScopedTransaction EditText(LOCTEXT("Edit", "Edit Script Struct declaration"), !bEditing);
	bEditing = true;
	Error.Reset();
	FClingStructDocument::Edit(*Asset, Text.ToString());
}

FReply FClingStructEditor::OnKey(const FGeometry&, const FKeyEvent& Event)
{
	if (!Code || !bText) return FReply::Unhandled();
	const FKey Key = Event.GetKey();
	if (Key == EKeys::F7 && CanEdit()) return Compile();
	if (Key == EKeys::F && Event.IsControlDown())
	{
		const FText Selected = Code->GetSelectedText();
		if (!Selected.IsEmpty()) Search->SetText(Selected);
		return FReply::Handled().SetUserFocus(Search.ToSharedRef(), EFocusCause::SetDirectly);
	}
	if (Key == EKeys::Escape && (Search->HasFocusedDescendants() || !Search->GetText().IsEmpty()))
	{
		Search->SetText(FText::GetEmpty());
		return FReply::Handled().SetUserFocus(Code->GetTextWidget().ToSharedRef(), EFocusCause::SetDirectly);
	}
	if (Key == EKeys::F3 && !Search->GetText().IsEmpty())
	{
		Code->GetTextWidget()->AdvanceSearch(Event.IsShiftDown());
		return FReply::Handled();
	}
	return FReply::Unhandled();
}

FReply FClingStructEditor::Discard()
{
	if (CanEdit())
	{
		FScopedTransaction DiscardText(LOCTEXT("Revert", "Discard Script Struct draft"));
		FClingStructDocument::Discard(*Asset);
		Refresh();
	}
	return FReply::Handled();
}

FReply FClingStructEditor::Compile()
{
	if (CanEdit() && FClingStructDocument::Apply(*Asset, Error))
	{
		bEditing = false;
		FText Reason;
		if (!Asset->GenerateHeaders(Reason)) Error = Reason.ToString();
		else
		{
			// Compilation is asynchronous. Keep this exact text widget (selection,
			// undo stack and scroll position) until the user switches views.
			RefreshBuildStatus();
			RequestStatus = LOCTEXT("Queued", "Headers ready. Save the changed definition assets.");
			Asset->LastRequest = RequestStatus.ToString();
		}
	}
	return FReply::Handled();
}

#undef LOCTEXT_NAMESPACE
