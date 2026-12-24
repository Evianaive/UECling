#include "Asset/ClingNativePropertyPanel.h"

#include "Asset/ClingTypedScriptEditor.h"
#include "ClingScriptBlueprint.h"
#include "ClingScriptBlueprintDependencies.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "GameFramework/Actor.h"
#include "Styling/AppStyle.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Layout/SSeparator.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "ClingNativePropertyPanel"

TSharedRef<SWidget> FClingScriptSourcePane::CreatePropertyView(FSimpleDelegate ShowSource)
{
	auto Panel = SNew(SClingNativePropertyPanel, AsShared(), ShowSource);
	FieldPanel = Panel;
	return Panel;
}

bool FClingScriptSourcePane::HasUnappliedFields() const
{
	const auto Panel = FieldPanel.Pin();
	return Panel && Panel->bFormChanged;
}

void FClingScriptSourcePane::RefreshFields()
{
	if (const auto Panel = FieldPanel.Pin()) Panel->Refresh();
}

void SClingNativePropertyPanel::Construct(const FArguments&, TSharedRef<FClingScriptSourcePane> InPane, FSimpleDelegate InShowSource)
{
	Pane = InPane;
	ShowSource = MoveTemp(InShowSource);
	const UClass* Parent = InPane->NativeChild->ParentClass;
	if (Parent) ClassName = FString(Parent->GetPrefixCPP()) + Parent->GetName();

	auto Row = [](const FText& Label, TSharedRef<SWidget> Widget)
	{
		return SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
			[SNew(SBox).WidthOverride(84.f)[SNew(STextBlock).Text(Label)]]
			+ SHorizontalBox::Slot().FillWidth(1.f)[Widget];
	};
	auto TextChanged = [this](const FText&) { if (!bUpdating) bFormChanged = true; };
	ChildSlot
	[
		SNew(SScrollBox)
		+ SScrollBox::Slot().Padding(10, 10, 10, 6)
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight()
			[SNew(STextBlock).Font(FAppStyle::GetFontStyle("BoldFont")).Text_Lambda([this] { return FText::FromString(ClassName); }).AutoWrapText(true)]
			+ SVerticalBox::Slot().AutoHeight().Padding(0, 4, 0, 10)
			[SNew(STextBlock).AutoWrapText(true).ColorAndOpacity(FSlateColor::UseSubduedForeground())
				.Text(LOCTEXT("Scope", "Shared by all children. Use Asset Defaults for this asset only."))]
			+ SVerticalBox::Slot().AutoHeight()
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)
				[SNew(STextBlock).Text(LOCTEXT("Fields", "Properties")).Font(FAppStyle::GetFontStyle("BoldFont"))]
				+ SHorizontalBox::Slot().AutoWidth()
				[SNew(SButton).Text(LOCTEXT("Add", "+ Add")).IsEnabled_Lambda([this] { return !bOutOfDate && Doc.Error.IsEmpty(); })
					.OnClicked_Lambda([this] { Select(INDEX_NONE); return FReply::Handled().SetUserFocus(NameBox.ToSharedRef()); })]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0, 5, 0, 8)
			[SNew(SBox).MaxDesiredHeight(172.f)[SNew(SScrollBox) + SScrollBox::Slot()[SAssignNew(List, SVerticalBox)]]]
			+ SVerticalBox::Slot().AutoHeight()[SNew(SSeparator)]
			+ SVerticalBox::Slot().AutoHeight().Padding(0, 9, 0, 5)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)
				[SNew(STextBlock).Font(FAppStyle::GetFontStyle("BoldFont")).Text_Lambda([this] {
					return Selected == INDEX_NONE ? LOCTEXT("New", "New property") : LOCTEXT("Existing", "Declaration"); })]
				+ SHorizontalBox::Slot().AutoWidth()
				[SNew(SButton).Text(LOCTEXT("Go", "Go to C++"))
					.IsEnabled_Lambda([this]{ return !bOutOfDate && Doc.Fields.IsValidIndex(Selected); })
					.OnClicked_Lambda([this]{ if (Refresh()) Jump(); return FReply::Handled(); })]
			]
			+ SVerticalBox::Slot().AutoHeight()
			[
				SNew(SVerticalBox).IsEnabled(this, &SClingNativePropertyPanel::Editable)
				+ SVerticalBox::Slot().AutoHeight().Padding(0, 3)
				[Row(LOCTEXT("Name", "Name"), SAssignNew(NameBox, SEditableTextBox)
					.HintText(LOCTEXT("Example", "MaxHealth"))
					.IsReadOnly_Lambda([this]{ return Selected != INDEX_NONE; }).OnTextChanged_Lambda(TextChanged))]
				+ SVerticalBox::Slot().AutoHeight().Padding(0, 3)[Row(LOCTEXT("Type", "C++ type"), ChoiceWidget(EChoice::Type))]
				+ SVerticalBox::Slot().AutoHeight().Padding(0, 3)[Row(LOCTEXT("Edit", "Details"), ChoiceWidget(EChoice::Edit))]
				+ SVerticalBox::Slot().AutoHeight().Padding(0, 3)[Row(LOCTEXT("Blueprint", "Blueprint"), ChoiceWidget(EChoice::Blueprint))]
				+ SVerticalBox::Slot().AutoHeight().Padding(0, 3)
				[Row(LOCTEXT("Category", "Category"), SAssignNew(CategoryBox, SEditableTextBox).OnTextChanged_Lambda(TextChanged))]
				+ SVerticalBox::Slot().AutoHeight().Padding(0, 3)
				[Row(LOCTEXT("Default", "C++ default"), SAssignNew(InitialBox, SEditableTextBox)
					.IsReadOnly_Lambda([this]{ return Draft.Type == TEXT("FComponentReference"); })
					.HintText(LOCTEXT("NoDefault", "No initializer")).OnTextChanged_Lambda(TextChanged))]
				+ SVerticalBox::Slot().AutoHeight().Padding(0, 4)
				[SNew(STextBlock).AutoWrapText(true).ColorAndOpacity(FSlateColor::UseSubduedForeground())
					.Visibility_Lambda([this]{ return Draft.Type == TEXT("FComponentReference") ? EVisibility::Visible : EVisibility::Collapsed; })
					.Text(LOCTEXT("Bind", "Choose a component in Asset Defaults after building. Check for an empty name before GetComponent(this)."))]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0, 6)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().AutoWidth()
				[SNew(SButton).ButtonStyle(FAppStyle::Get(), "PrimaryButton")
					.IsEnabled_Lambda([this] { return Editable() && bFormChanged; })
					.Text_Lambda([this]{ return Selected == INDEX_NONE ? LOCTEXT("Insert", "Add to header") : LOCTEXT("Update", "Update header"); })
					.OnClicked(this, &SClingNativePropertyPanel::Apply)]
				+ SHorizontalBox::Slot().AutoWidth().Padding(5, 0)
				[SNew(SButton).Text(LOCTEXT("Undo", "Undo"))
					.ToolTipText(LOCTEXT("UndoTip", "Undo the last panel edit while that draft is unchanged."))
					.IsEnabled(this, &SClingNativePropertyPanel::CanUndo).OnClicked(this, &SClingNativePropertyPanel::Undo)]
				+ SHorizontalBox::Slot().AutoWidth()
				[SNew(SButton).Text(LOCTEXT("Reset", "Reset form")).OnClicked_Lambda([this]
					{ Refresh(true); return FReply::Handled(); })]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0, 3)
			[SNew(STextBlock).AutoWrapText(true)
				.ColorAndOpacity_Lambda([this] { return bError ? FSlateColor(FLinearColor(1.f, .48f, .19f)) : FSlateColor::UseForeground(); })
				.Text_Lambda([this] { return FText::FromString(Message); })]
		]
	];
	Refresh(true);
}

const FString& SClingNativePropertyPanel::Choice(EChoice Which) const
{
	return Which == EChoice::Type ? Draft.Type : Which == EChoice::Edit ? Draft.Edit : Draft.Blueprint;
}

TSharedRef<SWidget> SClingNativePropertyPanel::ChoiceWidget(EChoice Which)
{
	return SNew(SComboButton)
		.IsEnabled_Lambda([this, Which]{ return Which != EChoice::Type || Selected == INDEX_NONE; })
		.OnGetMenuContent(this, &SClingNativePropertyPanel::MakeChoices, Which)
		.ButtonContent()[SNew(STextBlock).Text_Lambda([this, Which] {
			return Choice(Which).IsEmpty() ? LOCTEXT("None", "None") : FText::FromString(Choice(Which)); })];
}

TSharedRef<SWidget> SClingNativePropertyPanel::MakeChoices(EChoice Which)
{
	using namespace ClingNativeProperties;
	FMenuBuilder Menu(true, nullptr);
	const auto& Values = Which == EChoice::Type ? Types() : Which == EChoice::Edit ? EditModes() : BlueprintModes();
	for (const auto& Value : Values)
	{
		if (Value == TEXT("FComponentReference") && !ClassName.StartsWith(TEXT("A"))) continue;
		Menu.AddMenuEntry(Value.IsEmpty() ? LOCTEXT("None", "None") : FText::FromString(Value), FText::GetEmpty(), FSlateIcon(),
			FUIAction(FExecuteAction::CreateSP(this, &SClingNativePropertyPanel::Choose, Which, Value)));
	}
	return Menu.MakeWidget();
}

void SClingNativePropertyPanel::Choose(EChoice Which, FString Value)
{
	if (Which == EChoice::Type && Selected == INDEX_NONE && Value != Draft.Type)
	{
		Draft.Type = Value;
		InitialBox->SetText(FText::FromString(ClingNativeProperties::DefaultFor(Value)));
		if (Value == TEXT("FComponentReference"))
		{
			Draft.Edit = TEXT("EditDefaultsOnly");
			if (CategoryBox->GetText().ToString() == TEXT("Gameplay"))
				CategoryBox->SetText(FText::FromString(TEXT("Components")));
		}
	}
	else if (Which == EChoice::Edit) Draft.Edit = Value;
	else if (Which == EChoice::Blueprint) Draft.Blueprint = Value;
	bFormChanged = true;
}

void SClingNativePropertyPanel::Tick(const FGeometry& Geometry, double Now, float Delta)
{
	SCompoundWidget::Tick(Geometry, Now, Delta);
	if (Now >= NextRead)
	{
		NextRead = Now + 0.2;
		Refresh();
	}
}

bool SClingNativePropertyPanel::HasHeader() const
{
	const auto P = Pane.Pin();
	return P && IsValid(P->NativeChild) && !P->Sources.IsEmpty() && P->Sources[0].RelativePath == P->NativeChild->NativeScriptHeader &&
		!P->Sources[0].IsStructMirror() && !P->Conflicts.Contains(P->Sources[0].RelativePath);
}

bool SClingNativePropertyPanel::Refresh(bool bForce)
{
	const auto P = Pane.Pin();
	if (!HasHeader())
	{
		bOutOfDate = bError = true;
		Message = TEXT("Resolve the missing or conflicting header in Shared C++ first.");
		return false;
	}
	const auto& File = P->Sources[0];
	const UClass* Parent = P->NativeChild->ParentClass;
	const FString Current = Parent ? FString(Parent->GetPrefixCPP()) + Parent->GetName() : FString();
	if (!bForce && !bOutOfDate && Current == ClassName && File.Text == Doc.Source) return Doc.Error.IsEmpty();
	if (!bForce && bFormChanged)
	{
		bOutOfDate = bError = true;
		Message = TEXT("The header changed. Reset the form to read the latest version before applying.");
		return false;
	}
	if (Current != ClassName)
	{
		ClassName = Current;
		SelectedName.Reset();
		Before.Reset();
		After.Reset();
	}
	bOutOfDate = false;
	Doc.Read(File.Text, ClassName);
	RebuildList();
	const int32 Previous = Doc.Fields.IndexOfByPredicate([this](const auto& F){ return F.Value.Name == SelectedName; });
	Select(Previous != INDEX_NONE ? Previous : Doc.Fields.IsEmpty() ? INDEX_NONE : 0);
	return Doc.Error.IsEmpty();
}

void SClingNativePropertyPanel::RebuildList()
{
	List->ClearChildren();
	for (int32 Index = 0; Index < Doc.Fields.Num(); ++Index)
	{
		const auto& Field = Doc.Fields[Index];
		List->AddSlot().AutoHeight().Padding(0, 1)
		[
			SNew(SButton).ContentPadding(FMargin(7, 5))
			.ButtonColorAndOpacity_Lambda([this, Index]{ return Selected == Index ? FLinearColor(.075f, .23f, .48f) : FLinearColor::White; })
			.ToolTipText(FText::FromString(FString::Printf(TEXT("%s %s   ·   L%d"), *Field.Value.Type, *Field.Value.Name, Field.Line + 1)))
			.OnClicked_Lambda([this, Index]
			{
				if (Refresh() && Doc.Fields.IsValidIndex(Index)) { Select(Index); Jump(); }
				return FReply::Handled();
			})
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1.f)
				[SNew(STextBlock).Text(FText::FromString(Field.Value.Name)).OverflowPolicy(ETextOverflowPolicy::Ellipsis)]
				+ SHorizontalBox::Slot().AutoWidth()
				[SNew(STextBlock).ColorAndOpacity(FSlateColor::UseSubduedForeground())
					.Text(Field.bEditable ? FText::FromString(Field.Value.Type) : LOCTEXT("ReadOnly", "Source only"))]
			]
		];
	}
}

void SClingNativePropertyPanel::Select(int32 Index)
{
	TGuardValue<bool> Guard(bUpdating, true);
	Selected = Index;
	Draft = Doc.Fields.IsValidIndex(Selected) ? Doc.Fields[Selected].Value : ClingNativeProperties::FDeclaration();
	SelectedName = Draft.Name;
	bFormChanged = false;
	NameBox->SetText(FText::FromString(Draft.Name));
	CategoryBox->SetText(FText::FromString(Draft.Category));
	InitialBox->SetText(FText::FromString(Draft.Initial));
	bError = !Doc.Error.IsEmpty();
	if (bError) Message = Doc.Error;
	else if (!Editable()) Message = TEXT("Edit this declaration directly in Shared C++. Its syntax and comments will be preserved.");
	else Message = TEXT("Change the header draft here, then Save and Build C++. Edit names and types of existing fields directly in C++.");
}

bool SClingNativePropertyPanel::Editable() const
{
	return !bOutOfDate && Doc.InsertAt != INDEX_NONE && (Selected == INDEX_NONE ||
		(Doc.Fields.IsValidIndex(Selected) && Doc.Fields[Selected].bEditable));
}

void SClingNativePropertyPanel::Jump()
{
	if (!HasHeader() || !Doc.Fields.IsValidIndex(Selected)) return;
	ShowSource.ExecuteIfBound();
	if (const auto P = Pane.Pin())
	{
		if (P->SelectedSource != 0) P->SelectSource(0);
		P->Navigate(FTextLocation(Doc.Fields[Selected].Line, 0));
	}
}

bool SClingNativePropertyPanel::ReplaceBuffer(const FString& Text)
{
	const auto P = Pane.Pin();
	if (!HasHeader() || P->PendingBefore.IsSet() || P->Sources[0].Text != Doc.Source)
	{
		bOutOfDate = bError = true;
		Message = TEXT("Source changed. Reset the form and review the latest draft.");
		return false;
	}
	// Apply the complete draft, including folded includes, to the very
	// same FSource used by both the built-in and optional hosted editor.
	P->Sources[0].Text = Text;
	P->SelectSource(0);
	Refresh(true);
	Jump();
	return true;
}

FReply SClingNativePropertyPanel::Apply()
{
	if (!Refresh() || !Editable()) return FReply::Handled();
	const auto P = Pane.Pin();
	Draft.Name = NameBox->GetText().ToString().TrimStartAndEnd();
	Draft.Category = CategoryBox->GetText().ToString().TrimStartAndEnd();
	Draft.Initial = InitialBox->GetText().ToString().TrimStartAndEnd();
	FString Updated;
	if (!Doc.Apply(Selected, Draft, Updated, Message))
	{
		bError = true;
		return FReply::Handled();
	}
	if (Selected == INDEX_NONE)
	{
		const UClass* Child = P->NativeChild->GeneratedClass;
		const FName Key(*Draft.Name);
		if (Child && (Child->FindPropertyByName(Key) || Child->FindFunctionByName(Key)))
		{
			bError = true;
			Message = TEXT("An inherited member, function or component already uses this name.");
			return FReply::Handled();
		}
		// One header serves every child. Check the other loaded Blueprints
		// before inserting a field, without loading any assets for discovery.
		if (P->NativeChild->ParentClass && !FClingScriptBlueprintDependencies::CheckPropertyUsers(
			P->NativeChild->ParentClass, {Key}, {}, Message))
		{
			bError = true;
			return FReply::Handled();
		}
	}
	if (Updated == Doc.Source)
	{
		Message = TEXT("The header already contains this declaration.");
		bError = false;
		return FReply::Handled();
	}
	if (P->bAutoInclude)
	{
		const auto Edit = ClingTypedScriptAssets::FindIncludes(P->Sources, 0, Doc.Source, Updated, &P->ScriptHeaders);
		if (Edit.Count) Updated.InsertAt(Edit.Offset, Edit.Insert);
	}
	const FString Original = Doc.Source;
	SelectedName = Draft.Name;
	if (ReplaceBuffer(Updated))
	{
		Before = Original;
		After = Updated;
		Message = TEXT("Header draft updated. Save and Build C++ to compile for all children.");
	}
	return FReply::Handled();
}

bool SClingNativePropertyPanel::CanUndo() const
{
	const auto P = Pane.Pin();
	return !bFormChanged && !After.IsEmpty() && !bOutOfDate && HasHeader() &&
		P->Sources[0].IsModified() && P->Sources[0].Text == After;
}

FReply SClingNativePropertyPanel::Undo()
{
	if (CanUndo() && ReplaceBuffer(Before))
	{
		Before.Reset();
		After.Reset();
		Message = TEXT("Reverted the last panel edit.");
	}
	return FReply::Handled();
}

#undef LOCTEXT_NAMESPACE
