#include "Asset/SClingDispatcherForm.h"

#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/ClingSignatureGraph.h"
#include "EdGraphSchema_K2.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "SPinTypeSelector.h"
#include "Styling/AppStyle.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Layout/SWrapBox.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "ClingDispatcherForm"

void SClingDispatcherForm::Construct(const FArguments& Args, const FClingScriptDocument& Doc, FClingDispatcherEdit Initial)
{
	Edit = MoveTemp(Initial);
	Source = MakeShared<FClingScriptDocument>(Doc);
	const bool bNew = Edit.OriginalName.IsEmpty();
	const FText Hint = Edit.bPublished ?
		LOCTEXT("Published", "Published bindings use this name and signature. Duplicate the dispatcher to change its inputs.") :
		Edit.bNative ? LOCTEXT("Native", "The included C++ delegate defines these inputs.") :
		Edit.bShared ? LOCTEXT("Shared", "Changing inputs creates a separate delegate type for this dispatcher. Other dispatchers keep the original signature.") :
		LOCTEXT("Author", "Inputs are passed to every bound event in this order. Use up to nine inputs.");
	ChildSlot
	[
		SNew(SBorder).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder")).Padding(14)
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 12)
			[SNew(STextBlock).Font(FAppStyle::GetFontStyle("NormalFontBold"))
				.Text(bNew ? LOCTEXT("New", "New Event Dispatcher") : LOCTEXT("Edit", "Edit Event Dispatcher"))]
			+ SVerticalBox::Slot().FillHeight(1)
			[
				SNew(SScrollBox)
				+ SScrollBox::Slot().Padding(0, 0, 6, 8)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().FillWidth(1).Padding(0, 0, 8, 0)
					[
						SNew(SVerticalBox)
						+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 4)[SNew(STextBlock).Text(LOCTEXT("Name", "Name"))]
						+ SVerticalBox::Slot().AutoHeight()
						[SAssignNew(NameBox, SEditableTextBox).Text(FText::FromString(Edit.Name)).IsReadOnly(Edit.bPublished)
							.HintText(LOCTEXT("NameHint", "OnScoreChanged"))
							.OnTextChanged_Lambda([this](const FText& Value) { Edit.Name = Value.ToString().TrimStartAndEnd(); })]
					]
					+ SHorizontalBox::Slot().FillWidth(1)
					[
						SNew(SVerticalBox)
						+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 4)[SNew(STextBlock).Text(LOCTEXT("Category", "Category"))]
						+ SVerticalBox::Slot().AutoHeight()
						[SNew(SEditableTextBox).Tag(TEXT("UECling.Dispatcher.Category")).Text(FText::FromString(Edit.Category)).HintText(LOCTEXT("Default", "Default"))
							.OnTextChanged_Lambda([this](const FText& Value) { Edit.Category = Value.ToString().TrimStartAndEnd(); })]
					]
				]
				+ SScrollBox::Slot().Padding(0, 4, 0, 14)
				[
					SNew(SWrapBox).UseAllottedSize(true).InnerSlotPadding(FVector2D(18, 6))
					+ SWrapBox::Slot()[Flag(CPF_BlueprintAssignable, LOCTEXT("Assignable", "BlueprintAssignable"),
						LOCTEXT("Bind", "Blueprints can bind and unbind events."))]
					+ SWrapBox::Slot()[Flag(CPF_BlueprintCallable, LOCTEXT("Callable", "BlueprintCallable"),
						LOCTEXT("Call", "Blueprints can broadcast this dispatcher."))]
					+ SWrapBox::Slot()[Flag(CPF_BlueprintAuthorityOnly, LOCTEXT("Authority", "BlueprintAuthorityOnly"),
						LOCTEXT("Auth", "Only accept events marked BlueprintAuthorityOnly in Blueprint."))]
				]
				+ SScrollBox::Slot().Padding(0, 0, 6, 6)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
					[SNew(STextBlock).Font(FAppStyle::GetFontStyle("NormalFontBold")).Text(LOCTEXT("Inputs", "Inputs"))]
					+ SHorizontalBox::Slot().AutoWidth().Padding(4, 0)
					[
						SNew(SComboButton).Visibility(bNew && !Doc.Delegates.IsEmpty() ? EVisibility::Visible : EVisibility::Collapsed)
						.OnGetMenuContent(this, &SClingDispatcherForm::SignatureMenu)
						.ButtonContent()[SNew(STextBlock).Text_Lambda([this] {
							return Edit.ExistingType.IsEmpty() ? LOCTEXT("Custom", "New signature") : FText::FromString(Edit.ExistingType);
						})]
					]
					+ SHorizontalBox::Slot().AutoWidth()
					[SNew(SButton).Tag(TEXT("UECling.Dispatcher.AddInput")).Text(LOCTEXT("Add", "+ Input")).OnClicked(this, &SClingDispatcherForm::AddInput)
						.IsEnabled_Lambda([this] { return Edit.CanEditInputs() && Edit.Inputs.Num() < 9; })]
				]
				+ SScrollBox::Slot().Padding(0, 0, 6, 6)
				[SNew(STextBlock).Text(Hint).AutoWrapText(true).ColorAndOpacity(FSlateColor::UseSubduedForeground())]
				+ SScrollBox::Slot().Padding(0, 0, 6, 10)[SAssignNew(Rows, SVerticalBox)]
				+ SScrollBox::Slot().Padding(0, 8, 6, 0)
				[SNew(STextBlock).Font(FAppStyle::GetFontStyle("NormalFontBold")).Text(LOCTEXT("Declaration", "C++ preview"))]
				+ SScrollBox::Slot().Padding(0, 6, 6, 6)
				[
					SNew(SBorder).BorderImage(FAppStyle::GetBrush("ToolPanel.DarkGroupBorder")).Padding(10)
					[SNew(STextBlock).Text(this, &SClingDispatcherForm::Preview).AutoWrapText(true)
						.Font(FCoreStyle::GetDefaultFontStyle("Mono", 10))]
				]
			]
			+ SVerticalBox::Slot().AutoHeight().HAlign(HAlign_Right).Padding(0, 8, 0, 0)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().AutoWidth()[SNew(SButton).Text(LOCTEXT("Cancel", "Cancel")).OnClicked(Args._OnCancel)]
				+ SHorizontalBox::Slot().AutoWidth().Padding(8, 0, 0, 0)
				[SNew(SButton).Tag(TEXT("UECling.Dispatcher.Apply")).ButtonStyle(FAppStyle::Get(), "PrimaryButton").Text(LOCTEXT("Apply", "Apply"))
					.IsEnabled_Lambda([this] { return !Edit.Name.IsEmpty(); }).OnClicked(Args._OnApply)]
			]
		]
	];
	Rebuild();
}

TSharedRef<SWidget> SClingDispatcherForm::Flag(uint64 Mask, FText Label, FText Tip)
{
	return SNew(SCheckBox).ToolTipText(Tip)
		.Tag(Mask == CPF_BlueprintCallable ? FName(TEXT("UECling.Dispatcher.BlueprintCallable")) : NAME_None)
		.IsChecked_Lambda([this, Mask] { return (Edit.Flags & Mask) ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
		.OnCheckStateChanged_Lambda([this, Mask](ECheckBoxState State)
		{
			if (State == ECheckBoxState::Checked) Edit.Flags |= Mask;
			else Edit.Flags &= ~Mask;
		})
		[SNew(STextBlock).Text(Label)];
}

TSharedRef<SWidget> SClingDispatcherForm::SignatureMenu()
{
	FMenuBuilder Menu(true, nullptr);
	Menu.AddMenuEntry(LOCTEXT("Independent", "New signature"), LOCTEXT("Copy", "Keep an editable copy of these inputs."), FSlateIcon(),
		FUIAction(FExecuteAction::CreateSP(this, &SClingDispatcherForm::UseDeclaration, FString())));
	for (const auto& D : Source->Delegates)
		Menu.AddMenuEntry(FText::FromString(D.Type), FText::FromString(D.Signature), FSlateIcon(),
			FUIAction(FExecuteAction::CreateSP(this, &SClingDispatcherForm::UseDeclaration, D.Type)));
	return Menu.MakeWidget();
}

void SClingDispatcherForm::UseDeclaration(FString Type)
{
	if (!Edit.OriginalName.IsEmpty()) return;
	const auto* D = Source->FindDelegate(Type);
	Edit.ExistingType = Type;
	Edit.bNative = D && D->IsNative();
	if (D) Edit.Inputs = D->Inputs;
	Rebuild();
}

FReply SClingDispatcherForm::AddInput()
{
	if (!Edit.CanEditInputs() || Edit.Inputs.Num() >= 9) return FReply::Handled();
	FString Name = TEXT("Value");
	for (int32 N = 2; Edit.Inputs.ContainsByPredicate([&](const auto& Input)
		{ return Input.Name.Equals(Name, ESearchCase::IgnoreCase); }); ++N) Name = TEXT("Value") + FString::FromInt(N);
	FEdGraphPinType Pin;
	Pin.PinCategory = UEdGraphSchema_K2::PC_Int;
	Edit.Inputs.Add({Name, TEXT("int32"), MoveTemp(Pin)});
	Rebuild();
	return FReply::Handled();
}

FReply SClingDispatcherForm::MoveInput(int32 Index, int32 Step)
{
	if (!Edit.CanEditInputs() || !Edit.Inputs.IsValidIndex(Index)) return FReply::Handled();
	if (!Step) Edit.Inputs.RemoveAt(Index);
	else if (Edit.Inputs.IsValidIndex(Index + Step)) Edit.Inputs.Swap(Index, Index + Step);
	Rebuild();
	return FReply::Handled();
}

void SClingDispatcherForm::ChangeType(const FEdGraphPinType& Pin, int32 Index)
{
	if (!Edit.CanEditInputs() || !Edit.Inputs.IsValidIndex(Index)) return;
	auto& Input = Edit.Inputs[Index];
	FClingMethodParameter Param;
	Param.Name = Input.Name;
	FString Error;
	Input.Pin = Pin;
	const bool bValid = ClingSignatureGraph::TypeFromPin(Pin, Param, Error) &&
		Param.ScriptPath.IsEmpty() && !Param.Type.Contains(TEXT(","));
	Input.Type = bValid ? Param.Type : FString();
	if (Input.Type.EndsWith(TEXT("*"))) Input.bConstReference = false;
}

void SClingDispatcherForm::Rebuild()
{
	Rows->ClearChildren();
	if (Edit.Inputs.IsEmpty())
		Rows->AddSlot().AutoHeight().Padding(0, 6)
			[SNew(STextBlock).Text(LOCTEXT("NoInputs", "No inputs")).ColorAndOpacity(FSlateColor::UseSubduedForeground())];
	const auto* Schema = GetDefault<UEdGraphSchema_K2>();
	for (int32 I = 0; I < Edit.Inputs.Num(); ++I)
	{
		auto Action = [this, I](int32 Step, const TCHAR* Brush, FText Tip)
		{
			return SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton").ToolTipText(Tip)
				.IsEnabled(Edit.Inputs.IsValidIndex(I + Step)).OnClicked(this, &SClingDispatcherForm::MoveInput, I, Step)
				[SNew(SImage).Image(FAppStyle::GetBrush(Brush))];
		};
		Rows->AddSlot().AutoHeight().Padding(0, 3)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(.44f).VAlign(VAlign_Center).Padding(0, 0, 6, 0)
			[
				SNew(SEditableTextBox).Tag(TEXT("UECling.Dispatcher.InputName")).Text(FText::FromString(Edit.Inputs[I].Name)).IsReadOnly(!Edit.CanEditInputs())
				.OnTextChanged_Lambda([this, I](const FText& Value)
				{
					if (Edit.CanEditInputs() && Edit.Inputs.IsValidIndex(I)) Edit.Inputs[I].Name = Value.ToString().TrimStartAndEnd();
				})
			]
			+ SHorizontalBox::Slot().FillWidth(.56f).VAlign(VAlign_Center).Padding(0, 0, 8, 0)
			[
				SNew(SPinTypeSelector, FGetPinTypeTree::CreateUObject(Schema, &UEdGraphSchema_K2::GetVariableTypeTree))
				.Schema(Schema).TypeTreeFilter(ETypeTreeFilter::None).bAllowArrays(true)
				.IsEnabled(Edit.CanEditInputs())
				.TargetPinType_Lambda([this, I] { return Edit.Inputs.IsValidIndex(I) ? Edit.Inputs[I].Pin : FEdGraphPinType(); })
				.OnPinTypeChanged(this, &SClingDispatcherForm::ChangeType, I)
			]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 6, 0)
			[
				SNew(SCheckBox)
				.IsEnabled_Lambda([this, I] { return Edit.CanEditInputs() && Edit.Inputs.IsValidIndex(I) && !Edit.Inputs[I].Type.EndsWith(TEXT("*")); })
				.IsChecked_Lambda([this, I] { return Edit.Inputs.IsValidIndex(I) && Edit.Inputs[I].bConstReference ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
				.OnCheckStateChanged_Lambda([this, I](ECheckBoxState State)
				{
					if (Edit.Inputs.IsValidIndex(I)) Edit.Inputs[I].bConstReference = State == ECheckBoxState::Checked;
				})
				[SNew(STextBlock).Text(LOCTEXT("Ref", "const &"))]
			]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
			[
				SNew(SHorizontalBox).Visibility(Edit.CanEditInputs() ? EVisibility::Visible : EVisibility::Collapsed)
				+ SHorizontalBox::Slot().AutoWidth()[Action(-1, TEXT("Icons.ChevronUp"), LOCTEXT("Up", "Move input up"))]
				+ SHorizontalBox::Slot().AutoWidth()[Action(1, TEXT("Icons.ChevronDown"), LOCTEXT("Down", "Move input down"))]
				+ SHorizontalBox::Slot().AutoWidth()[Action(0, TEXT("Icons.Delete"), LOCTEXT("Remove", "Remove input"))]
			]
		];
	}
}

FText SClingDispatcherForm::Preview() const
{
	TArray<FString> Names;
	for (const auto& Input : Edit.Inputs)
	{
		if (Input.Type.IsEmpty()) return LOCTEXT("Type", "Choose a native Blueprint input. Maps and Script Blueprint views cannot be used in this delegate macro.");
		Names.Add(Input.Name);
	}
	if (Edit.Name.IsEmpty()) return LOCTEXT("Preview", "Enter a name to preview the C++ declaration.");
	const FString Type = Edit.TypeName(*Source);
	FString Text, Property, Error;
	if (!Edit.PropertyText(*Source, Property, Error)) return FText::FromString(Error);
	if (!Edit.bNative) Text = FClingScriptDelegate::Macro(Type, Edit.Inputs) + TEXT(";\n\n");
	Text += Property + TEXT("\n") + Type + TEXT(" ") + Edit.Name + TEXT(";\n\n") +
		Edit.Name + TEXT(".Broadcast(") + FString::Join(Names, TEXT(", ")) + TEXT(");");
	return FText::FromString(Text);
}

#undef LOCTEXT_NAMESPACE
