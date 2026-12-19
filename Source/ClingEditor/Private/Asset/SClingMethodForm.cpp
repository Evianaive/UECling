#include "Asset/SClingMethodForm.h"

#include "Asset/ClingFunctionMetadata.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/ClingSignatureGraph.h"
#include "EdGraphSchema_K2.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "SKismetInspector.h"
#include "Styling/AppStyle.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Input/SSegmentedControl.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Layout/SWidgetSwitcher.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "ClingMethodForm"

TSharedRef<SWidget> SClingMethodForm::FieldPicker(TSharedPtr<FClingMethodParameter> Row)
{
	return SNew(SHorizontalBox)
		+ SHorizontalBox::Slot().FillWidth(1)
		[
			SNew(SEditableTextBox)
			.Text_Lambda([Row] { return FText::FromString(Row->Type); })
			.HintText(LOCTEXT("EnterType", "C++ type"))
			.ToolTipText(LOCTEXT("ChooseType", "Choose a common type or type a native Blueprint type such as TArray<FVector>."))
			.OnTextChanged_Lambda([Row](const FText& Text) { Row->Type = Text.ToString(); })
		]
		+ SHorizontalBox::Slot().AutoWidth()
		[
			SNew(SComboButton).ToolTipText(LOCTEXT("TypeMenu", "Choose a common type"))
			.OnGetMenuContent_Lambda([Row]
			{
				FMenuBuilder Menu(true, nullptr);
				for (const FString& Type : ClingScriptMethodEditor::FieldPresets())
					Menu.AddMenuEntry(FText::FromString(Type), FText(), FSlateIcon(),
						FUIAction(FExecuteAction::CreateLambda([Row, Type] { Row->Type = Type; })));
				return Menu.MakeWidget();
			})
		];
}

void SClingMethodForm::Construct(const FArguments& Args)
{
	FClingMethodSignature Initial;
	if (Args._Method) Initial = *Args._Method;
	else Initial.Type = TEXT("void");
	bAuthorityOnly = Initial.bAuthorityOnly;
	bCosmetic = Initial.bCosmetic;
	for (const auto& Item : Initial.Metadata)
		if (!ClingFunctionMetadata::IsInspectorKey(Item.Key)) Custom.Add(MakeShared<FClingFunctionMeta>(Item));
	Model = MakeShared<FClingSignatureGraph>();
	if (!Model->Initialize(Initial, InitError) && InitError.IsEmpty())
		InitError = TEXT("Cannot open the Blueprint signature. Cancel and edit the declaration in C++ Source.");
	TSharedRef<SWidget> Details = Model->Inspector ? StaticCastSharedRef<SWidget>(Model->Inspector.ToSharedRef())
		: StaticCastSharedRef<SWidget>(SNew(STextBlock).AutoWrapText(true).Text(FText::FromString(InitError)));
	ChildSlot
	[
		SNew(SBorder).Padding(12).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder"))
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 10)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 10, 0)
				[SNew(STextBlock).Font(FAppStyle::GetFontStyle("NormalFontBold")).Text(LOCTEXT("BPFunction", "Blueprint function"))]
				+ SHorizontalBox::Slot().FillWidth(1)
				[
					SAssignNew(NameBox, SEditableTextBox).Text(FText::FromString(Initial.Name))
					.IsReadOnly(Args._LockName).HintText(LOCTEXT("NameHint", "Function name"))
					.ToolTipText(Args._LockName ? LOCTEXT("PublishedName", "Published names stay stable for Blueprint callers.") : FText())
				]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 8)
			[
				SNew(SSegmentedControl<int32>)
				.Value_Lambda([this] { return Page; })
				.OnValueChanged_Lambda([this](int32 Value) { Page = Value; })
				.UniformPadding(FMargin(14, 4))
				+ SSegmentedControl<int32>::Slot(0).Text(LOCTEXT("Details", "Signature"))
				+ SSegmentedControl<int32>::Slot(1).Text(LOCTEXT("Metadata", "Metadata"))
				+ SSegmentedControl<int32>::Slot(2).Text(LOCTEXT("Preview", "C++ preview"))
			]
			+ SVerticalBox::Slot().FillHeight(1)
			[
				SNew(SWidgetSwitcher).WidgetIndex_Lambda([this] { return Page; })
				+ SWidgetSwitcher::Slot()
				[
					SNew(SVerticalBox)
					+ SVerticalBox::Slot().FillHeight(1)[Details]
					+ SVerticalBox::Slot().AutoHeight().Padding(0, 8)
					[
						SNew(SHorizontalBox)
						+ SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 12, 0)
						[
							SNew(SButton).Text(LOCTEXT("AddReturn", "+ Return value"))
							.IsEnabled_Lambda([this]
							{
								const auto* Result = Model->Result();
								return InitError.IsEmpty() && (!Result || !Result->UserDefinedPinExists(UEdGraphSchema_K2::PN_ReturnValue));
							})
							.OnClicked_Lambda([this]
							{
								PendingError.Reset();
								Model->SetReturn(TEXT("int32"), PendingError);
								Model->Refresh();
								return FReply::Handled();
							})
						]
						+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
						[
							SNew(STextBlock).AutoWrapText(true).ColorAndOpacity(FSlateColor::UseSubduedForeground())
							.Text(LOCTEXT("ReturnHint", "ReturnValue is the C++ result. Other outputs become reference parameters."))
						]
					]
				]
				+ SWidgetSwitcher::Slot()[MetadataPanel()]
				+ SWidgetSwitcher::Slot()
				[
					SNew(SScrollBox)
					+ SScrollBox::Slot().Padding(10)
					[SNew(STextBlock).AutoWrapText(true).Font(FAppStyle::GetFontStyle("MonoFont")).Text(this, &SClingMethodForm::Preview)]
				]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0, 8, 0, 0)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
				[SNew(STextBlock).AutoWrapText(true).ColorAndOpacity(FSlateColor::UseSubduedForeground())
					.Text(LOCTEXT("Note", "Apply updates the draft. Compile to publish."))]
				+ SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 10, 0)
				[SNew(SButton).Text(LOCTEXT("Cancel", "Cancel")).OnClicked(Args._OnCancel)]
				+ SHorizontalBox::Slot().AutoWidth()
				[SNew(SButton).IsEnabled(InitError.IsEmpty()).ButtonStyle(FAppStyle::Get(), "PrimaryButton")
					.Text(LOCTEXT("Apply", "Apply")).OnClicked(Args._OnApply)]
			]
		]
	];
	RebuildMetadata();
}

TSharedRef<SWidget> SClingMethodForm::MetadataPanel()
{
	return SNew(SScrollBox)
	+ SScrollBox::Slot().Padding(4, 6, 4, 12)
	[
		SNew(STextBlock).AutoWrapText(true)
		.Text(LOCTEXT("MetaHelp", "Set category, description, keywords and compact title in Signature. Add other UFUNCTION metadata here."))
	]
	+ SScrollBox::Slot().Padding(4, 0, 4, 16)
	[
		SNew(SHorizontalBox)
		+ SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 18, 0)
		[
			SNew(SCheckBox).IsChecked(bAuthorityOnly ? ECheckBoxState::Checked : ECheckBoxState::Unchecked)
			.OnCheckStateChanged_Lambda([this](ECheckBoxState State) { bAuthorityOnly = State == ECheckBoxState::Checked; })
			[SNew(STextBlock).Text(LOCTEXT("Authority", "Blueprint authority only"))]
		]
		+ SHorizontalBox::Slot().AutoWidth()
		[
			SNew(SCheckBox).IsChecked(bCosmetic ? ECheckBoxState::Checked : ECheckBoxState::Unchecked)
			.OnCheckStateChanged_Lambda([this](ECheckBoxState State) { bCosmetic = State == ECheckBoxState::Checked; })
			[SNew(STextBlock).Text(LOCTEXT("Cosmetic", "Blueprint cosmetic"))]
		]
	]
	+ SScrollBox::Slot().Padding(4, 0, 4, 6)
	[
		SNew(SHorizontalBox)
		+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
		[SNew(STextBlock).Font(FAppStyle::GetFontStyle("NormalFontBold")).Text(LOCTEXT("Entries", "Metadata entries"))]
		+ SHorizontalBox::Slot().AutoWidth()
		[
			SNew(SComboButton).OnGetMenuContent_Lambda([this]
			{
				FMenuBuilder Menu(true, nullptr);
				for (const TCHAR* Key : { TEXT("DisplayName"), TEXT("AdvancedDisplay"), TEXT("WorldContext"),
					TEXT("DefaultToSelf"), TEXT("AutoCreateRefTerm"), TEXT("HidePin"), TEXT("DevelopmentOnly") })
				{
					if (Custom.ContainsByPredicate([Key](const auto& Item){ return Item->Key.Equals(Key, ESearchCase::IgnoreCase); })) continue;
					Menu.AddMenuEntry(FText::FromString(Key), FText(), FSlateIcon(), FUIAction(FExecuteAction::CreateSP(
						this, &SClingMethodForm::AddMetadata, FClingFunctionMeta{Key, {}, FCString::Strcmp(Key, TEXT("DevelopmentOnly")) == 0})));
				}
				Menu.AddMenuSeparator();
				Menu.AddMenuEntry(LOCTEXT("Custom", "Custom key"), FText(), FSlateIcon(),
					FUIAction(FExecuteAction::CreateSP(this, &SClingMethodForm::AddMetadata, FClingFunctionMeta{})));
				return Menu.MakeWidget();
			})
			.ButtonContent()[SNew(STextBlock).Text(LOCTEXT("AddMeta", "+ Metadata"))]
		]
	]
	+ SScrollBox::Slot()[SAssignNew(Rows, SVerticalBox)];
}

void SClingMethodForm::AddMetadata(FClingFunctionMeta Item)
{
	Custom.Add(MakeShared<FClingFunctionMeta>(MoveTemp(Item)));
	RebuildMetadata();
}

void SClingMethodForm::RebuildMetadata()
{
	Rows->ClearChildren();
	if (Custom.IsEmpty())
	{
		Rows->AddSlot().AutoHeight().Padding(6, 8)
		[SNew(STextBlock).ColorAndOpacity(FSlateColor::UseSubduedForeground()).Text(LOCTEXT("Empty", "No additional metadata"))];
	}
	for (const auto& Item : Custom)
	{
		Rows->AddSlot().AutoHeight().Padding(4, 4)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1)
			[
				SNew(SEditableTextBox).Text(FText::FromString(Item->Key)).HintText(LOCTEXT("Key", "Key"))
				.OnTextChanged_Lambda([Item](const FText& Value){ Item->Key = Value.ToString(); })
			]
			+ SHorizontalBox::Slot().FillWidth(1.5f).Padding(8, 0)
			[
				SNew(SEditableTextBox).Text(FText::FromString(Item->Value)).HintText(LOCTEXT("Value", "Value"))
				.IsEnabled_Lambda([Item] { return !Item->bFlag; })
				.OnTextChanged_Lambda([Item](const FText& Value){ Item->Value = Value.ToString(); })
			]
			+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
			[
				SNew(SCheckBox).IsChecked(Item->bFlag ? ECheckBoxState::Checked : ECheckBoxState::Unchecked)
				.OnCheckStateChanged_Lambda([Item](ECheckBoxState V){ Item->bFlag = V == ECheckBoxState::Checked; })
				[SNew(STextBlock).Text(LOCTEXT("Flag", "Flag"))]
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(8, 0, 0, 0)
			[
				SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton").Text(INVTEXT("×"))
				.ToolTipText(LOCTEXT("RemoveMeta", "Remove this metadata entry"))
				.OnClicked_Lambda([this, Item]{ Custom.Remove(Item); RebuildMetadata(); return FReply::Handled(); })
			]
		];
	}
}

bool SClingMethodForm::TryRead(FClingMethodSignature& Method, FString& Error) const
{
	Error = !InitError.IsEmpty() ? InitError : PendingError;
	if (!Error.IsEmpty() || !Model->Read(Method, Error)) return false;
	Method.Name = NameBox->GetText().ToString().TrimStartAndEnd();
	Method.bAuthorityOnly = bAuthorityOnly;
	Method.bCosmetic = bCosmetic;
	int32 Next = 0;
	TArray<FClingFunctionMeta> Metadata;
	// Keep the relative order of inspector-owned keys and custom keys.
	for (const auto& Item : Method.Metadata)
	{
		if (ClingFunctionMetadata::IsInspectorKey(Item.Key)) Metadata.Add(Item);
		else if (Custom.IsValidIndex(Next)) Metadata.Add(*Custom[Next++]);
	}
	while (Next < Custom.Num()) Metadata.Add(*Custom[Next++]);
	Method.Metadata = MoveTemp(Metadata);
	return ClingFunctionMetadata::Validate(Method, Error);
}

FText SClingMethodForm::Preview() const
{
	FClingMethodSignature Method;
	FString Error;
	if (!TryRead(Method, Error)) return FText::FromString(Error);
	return FText::FromString(Method.FunctionMacro(true) + TEXT("\n") + Method.Declaration());
}

#if WITH_DEV_AUTOMATION_TESTS
FClingMethodSignature SClingMethodForm::Read() const
{
	FClingMethodSignature Method;
	FString Error;
	TryRead(Method, Error);
	return Method;
}
void SClingMethodForm::AddParameter(const FClingMethodParameter& Parameter)
{
	Model->AddPin(Parameter, PendingError);
	Model->Refresh();
}
void SClingMethodForm::SetReturn(const FString& Type)
{
	Model->SetReturn(Type, PendingError);
	Model->Refresh();
}
void SClingMethodForm::RemoveParameter(int32 Index)
{
	auto* Entry = Model->Entry();
	if (!Entry || !Entry->UserDefinedPins.IsValidIndex(Index)) return;
	Entry->RemoveUserDefinedPin(Entry->UserDefinedPins[Index]);
	Model->Refresh();
}
void SClingMethodForm::MoveParameter(int32 Index, int32 Step)
{
	auto* Entry = Model->Entry();
	if (!Entry || !Entry->UserDefinedPins.IsValidIndex(Index) || !Entry->UserDefinedPins.IsValidIndex(Index + Step)) return;
	Entry->UserDefinedPins.Swap(Index, Index + Step);
	Model->Refresh();
}
#endif
#undef LOCTEXT_NAMESPACE
