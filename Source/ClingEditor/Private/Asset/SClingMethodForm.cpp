#include "Asset/SClingMethodForm.h"

#include "Asset/ClingFunctionMetadata.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/ClingSignatureGraph.h"
#include "CppHighLight/CppRichTextSyntaxHighlightMarshaller.h"
#include "EdGraphSchema_K2.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "SKismetInspector.h"
#include "Styling/AppStyle.h"
#include "Styling/StyleColors.h"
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

TSharedRef<SWidget> SClingMethodForm::FieldPicker(TSharedPtr<FClingMethodParameter> Row, TArray<FString> ScriptClasses)
{
	return SNew(SHorizontalBox)
		+ SHorizontalBox::Slot().FillWidth(1)
		[
			SNew(SEditableTextBox)
			.Text_Lambda([Row] { return FText::FromString(Row->Type); })
			.HintText(LOCTEXT("EnterType", "C++ type"))
			.ToolTipText(LOCTEXT("ChooseType", "Choose a type or enter a reflected C++ type such as TArray<FVector> or TSubclassOf<UBP_Item>."))
			.OnTextChanged_Lambda([Row](const FText& Text) { Row->Type = Text.ToString(); })
		]
		+ SHorizontalBox::Slot().AutoWidth()
		[
			SNew(SComboButton).ToolTipText(LOCTEXT("TypeMenu", "Choose a common type"))
			.OnGetMenuContent_Lambda([Row, ScriptClasses = MoveTemp(ScriptClasses)]
			{
				FMenuBuilder Menu(true, nullptr);
				if (!ScriptClasses.IsEmpty())
				{
					Menu.AddSubMenu(LOCTEXT("ClassReferences", "Script Blueprint Class References"),
						LOCTEXT("ClassReferenceHelp", "Choose a base class. Assign a class in Class Defaults after compiling."),
						FNewMenuDelegate::CreateLambda([Row, ScriptClasses](FMenuBuilder& Choices)
						{
							for (const FString& Type : ScriptClasses)
								Choices.AddMenuEntry(FText::FromString(Type), FText(), FSlateIcon(),
									FUIAction(FExecuteAction::CreateLambda([Row, Type] { Row->Type = Type; })));
						}));
				}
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
	if (Args._Method) OriginalBody = Args._Body;
	BuildContext = Args._BuildContext;
	OnBodyChanged = Args._OnBodyChanged;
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
				.OnValueChanged(this, &SClingMethodForm::SelectPage)
				.UniformPadding(FMargin(10, 4))
				+ SSegmentedControl<int32>::Slot(0).Text(LOCTEXT("Details", "Signature"))
				+ SSegmentedControl<int32>::Slot(3).Text(LOCTEXT("Parameters", "Parameters & precision"))
				+ SSegmentedControl<int32>::Slot(1).Text(LOCTEXT("Metadata", "Metadata"))
				+ SSegmentedControl<int32>::Slot(2).Text(LOCTEXT("Body", "C++ body"))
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
					SNew(SVerticalBox)
					+ SVerticalBox::Slot().AutoHeight()
					[
						SNew(SBox).MaxDesiredHeight(88)
						[
							SNew(SScrollBox)
							+ SScrollBox::Slot().Padding(10, 4)
							[SNew(STextBlock).AutoWrapText(true).Font(FCoreStyle::GetDefaultFontStyle("Mono", 9))
								.ColorAndOpacity(FSlateColor::UseSubduedForeground()).Text(this, &SClingMethodForm::Preview, true)]
						]
					]
					+ SVerticalBox::Slot().FillHeight(1)[SAssignNew(BodySlot, SBox)]
				]
				+ SWidgetSwitcher::Slot()
				[
					SNew(SScrollBox)
					+ SScrollBox::Slot().Padding(4, 6, 4, 12)
					[
						SNew(STextBlock).AutoWrapText(true).Text(LOCTEXT("PrecisionHelp",
							"Set reference and const in Signature. Choose the C++ precision here. Changing precision also changes the Blueprint pin type."))
					]
					+ SScrollBox::Slot()[SAssignNew(ParameterRows, SVerticalBox)]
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
				for (const TCHAR* Key : { TEXT("DisplayName"), TEXT("ReturnDisplayName"), TEXT("AdvancedDisplay"), TEXT("WorldContext"),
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
	for (const auto& Item : Custom) Rows->AddSlot().AutoHeight().Padding(4, 4)[MetadataRow(Item)];
}

TSharedRef<SWidget> SClingMethodForm::MetadataRow(TSharedPtr<FClingFunctionMeta> Item, TSharedPtr<FUserPinInfo> Pin)
{
	return SNew(SHorizontalBox)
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
			.OnClicked_Lambda([this, Item, Pin]
			{
				if (Pin)
				{
					Model->MetadataFor(Pin).Remove(Item);
					RebuildParameters();
				}
				else
				{
					Custom.Remove(Item);
					RebuildMetadata();
				}
				return FReply::Handled();
			})
		];
}

void SClingMethodForm::AddParameterMetadata(TSharedPtr<FUserPinInfo> Pin, FClingFunctionMeta Item)
{
	Model->MetadataFor(Pin).Add(MakeShared<FClingFunctionMeta>(MoveTemp(Item)));
	RebuildParameters();
}

TSharedRef<SWidget> SClingMethodForm::PrecisionPicker(TSharedPtr<FUserPinInfo> Pin, bool bMapValue)
{
	using K2 = UEdGraphSchema_K2;
	const auto& Type = Pin->PinType;
	const FText Label = bMapValue ? LOCTEXT("MapValue", "Value") :
		Type.IsMap() ? LOCTEXT("MapKey", "Key") :
		Type.IsContainer() ? LOCTEXT("Element", "Element") : LOCTEXT("Precision", "Precision");
	return SNew(SHorizontalBox)
		+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
		[SNew(STextBlock).Text(Label)]
		+ SHorizontalBox::Slot().AutoWidth()
		[
			SNew(SSegmentedControl<FName>)
			.Value_Lambda([Pin, bMapValue]
			{
				return bMapValue ? Pin->PinType.PinValueType.TerminalSubCategory : Pin->PinType.PinSubCategory;
			})
			.OnValueChanged_Lambda([this, Pin, bMapValue](FName Value)
			{
				if (Model->SetPrecision(Pin, bMapValue, Value)) RebuildParameters();
			})
			.UniformPadding(FMargin(12, 3))
			+ SSegmentedControl<FName>::Slot(K2::PC_Float).Text(LOCTEXT("Float", "float (32-bit)"))
			+ SSegmentedControl<FName>::Slot(K2::PC_Double).Text(LOCTEXT("Double", "double (64-bit)"))
		];
}

void SClingMethodForm::RebuildParameters()
{
	using K2 = UEdGraphSchema_K2;
	ParameterRows->ClearChildren();
	FClingMethodSignature Current;
	FString Reason;
	const bool bValid = Model->Read(Current, Reason);
	if (!bValid)
		ParameterRows->AddSlot().AutoHeight().Padding(4, 6)
			[SNew(STextBlock).AutoWrapText(true).Text(FText::FromString(Reason))];
	auto List = [this, &Current, bValid](UK2Node_EditablePinBase* Node, bool bOutput)
	{
		if (!Node) return;
		for (const auto& Pin : Node->UserDefinedPins)
		{
			if (!Pin) continue;
			const bool bReturn = bOutput && Pin->PinName == K2::PN_ReturnValue;
			FText Kind = bReturn ? LOCTEXT("Result", "Return") :
				bOutput ? LOCTEXT("Output", "Output") : LOCTEXT("Input", "Input");
			FString Cpp = Pin->PinName.ToString();
			bool bWritesBack = false;
			if (bValid)
			{
				if (bReturn) Cpp = Current.Type;
				else if (const auto* Param = Current.Parameters.FindByPredicate([&](const auto& P) { return P.Name == Cpp; }))
				{
					Cpp = Param->Declaration(true);
					bWritesBack = Param->Mode == EClingParameterMode::InOut;
					if (bWritesBack)
						Kind = LOCTEXT("InOut", "Input by reference");
				}
			}
			TSharedPtr<SHorizontalBox> Heading;
			ParameterRows->AddSlot().AutoHeight().Padding(4, 10, 4, 4)
			[
				SAssignNew(Heading, SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
				[
					SNew(STextBlock).Font(FAppStyle::GetFontStyle("NormalFontBold"))
					.AutoWrapText(true).Text(FText::Format(LOCTEXT("Pin", "{0}  ·  {1}"), Kind, FText::FromString(Cpp)))
				]
			];
			if (bReturn)
			{
				Heading->AddSlot().AutoWidth().VAlign(VAlign_Center)
				[SNew(STextBlock).Text(LOCTEXT("ReturnLabel", "Metadata → ReturnDisplayName"))];
			}
			else
			{
				Heading->AddSlot().AutoWidth()
				[
					SNew(SComboButton).OnGetMenuContent_Lambda([this, Pin]
					{
						FMenuBuilder Menu(true, nullptr);
						for (const TCHAR* Key : { TEXT("DisplayName"), TEXT("ToolTip"), TEXT("ClampMin"),
							TEXT("ClampMax"), TEXT("UIMin"), TEXT("UIMax"), TEXT("Units") })
						{
							if (Model->MetadataFor(Pin).ContainsByPredicate([Key](const auto& M)
								{ return M->Key.Equals(Key, ESearchCase::IgnoreCase); })) continue;
							Menu.AddMenuEntry(FText::FromString(Key), FText(), FSlateIcon(),
								FUIAction(FExecuteAction::CreateSP(this, &SClingMethodForm::AddParameterMetadata,
									Pin, FClingFunctionMeta{Key, {}, false})));
						}
						Menu.AddMenuSeparator();
						Menu.AddMenuEntry(LOCTEXT("Custom", "Custom key"), FText(), FSlateIcon(),
							FUIAction(FExecuteAction::CreateSP(this, &SClingMethodForm::AddParameterMetadata, Pin, FClingFunctionMeta{})));
						return Menu.MakeWidget();
					})
					.ButtonContent()[SNew(STextBlock).Text(LOCTEXT("AddParamMeta", "+ UPARAM"))]
				];
			}
			const auto& Type = Pin->PinType;
			if (Type.PinCategory == K2::PC_Real)
				ParameterRows->AddSlot().AutoHeight().Padding(8, 4)[PrecisionPicker(Pin, false)];
			if (bWritesBack && Type.IsArray() && Type.PinCategory == K2::PC_Real && Type.PinSubCategory == K2::PC_Float)
			{
				ParameterRows->AddSlot().AutoHeight().Padding(8, 2, 8, 4)
				[
					SNew(STextBlock).ColorAndOpacity(FStyleColors::Warning).AutoWrapText(true)
					.Text(LOCTEXT("ArrayWriteBack", "Passing a double array here can round every element to float, even those the function leaves unchanged. Match the caller's precision to avoid this."))
				];
			}
			if (Type.IsMap() && Type.PinValueType.TerminalCategory == K2::PC_Real)
				ParameterRows->AddSlot().AutoHeight().Padding(8, 4)[PrecisionPicker(Pin, true)];
			if (!bReturn)
				for (const auto& Item : Model->MetadataFor(Pin))
					ParameterRows->AddSlot().AutoHeight().Padding(8, 4)[MetadataRow(Item, Pin)];
		}
	};
	List(Model->Entry(), false);
	List(Model->Result(), true);
	if (ParameterRows->NumSlots() == 0)
	{
		ParameterRows->AddSlot().AutoHeight().Padding(4, 8)
			[SNew(STextBlock).Text(LOCTEXT("NoPins", "Add an input or output on the Signature tab."))];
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

// These two lines never enter the editable buffer, undo stack, or source offsets.
TSharedRef<SWidget> SClingMethodForm::FrameBody(TAttribute<FText> Signature, TSharedRef<SWidget> Editor,
	TSharedPtr<SWidget> Action)
{
	const auto Font = FCoreStyle::GetDefaultFontStyle("Mono", 10);
	const auto* Background = FAppStyle::GetBrush("ToolPanel.DarkGroupBorder");
	return SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight()
		[
			SNew(SBorder).BorderImage(Background).Padding(36, 6, 10, 6)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
				[
					SNew(SBox).MaxDesiredHeight(120)
					[
						SNew(SMultiLineEditableText).IsReadOnly(true).AutoWrapText(true).Font(Font)
						.Marshaller(FCppRichTextSyntaxHighlightMarshaller::CreateForScriptDocument())
						.Text_Lambda([Signature] { return FText::FromString(Signature.Get().ToString() + TEXT(" {")); })
					]
				]
				+ SHorizontalBox::Slot().AutoWidth().Padding(8, 0, 0, 0)
				[Action ? Action.ToSharedRef() : SNullWidget::NullWidget]
			]
		]
		+ SVerticalBox::Slot().FillHeight(1)[Editor]
		+ SVerticalBox::Slot().AutoHeight()
		[
			SNew(SBorder).BorderImage(Background).Padding(36, 6, 10, 6)
			[SNew(STextBlock).Font(Font).Text(INVTEXT("}"))]
		];
}

void SClingMethodForm::SelectPage(int32 Value)
{
	Page = Value;
	if (Page == 3) RebuildParameters();
	if (Page != 2) return;

	// Open the provider only when needed. Keep a local buffer until Apply.
	// A return pin can change the suggested stub, never replace authored text.
	FClingMethodSignature Method;
	FString Error;
	TryRead(Method, Error);
	const FString Suggested = OriginalBody.IsSet() ? OriginalBody.GetValue() : FClingScriptDocument::DefaultMethodBody(Method);
	if (BodyEditor)
	{
		if (!OriginalBody.IsSet() && !EditedBody().IsSet() && Suggested != InitialBuffer)
		{
			BodyEditor->SetText(FText::FromString(Suggested));
			InitialBuffer = BodyEditor->GetText().ToString();
		}
		return;
	}
	SAssignNew(BodyEditor, SClingCodeEditor).Text(FText::FromString(Suggested))
		.BuildContext(BuildContext).OnTextChanged(OnBodyChanged);
	InitialBuffer = BodyEditor->GetText().ToString();
	BodySlot->SetContent(FrameBody(TAttribute<FText>::CreateSP(this, &SClingMethodForm::Preview, false), BodyEditor.ToSharedRef()));
}

TOptional<FString> SClingMethodForm::EditedBody() const
{
	if (!BodyEditor) return {};
	const FString Current = BodyEditor->GetText().ToString();
	if (Current.Equals(InitialBuffer, ESearchCase::CaseSensitive)) return {};
	return Current;
}

FText SClingMethodForm::Preview(bool bMacro) const
{
	FClingMethodSignature Method;
	FString Error;
	if (!TryRead(Method, Error)) return bMacro ? FText::FromString(Error) : INVTEXT("/* ... */");
	return FText::FromString(bMacro ? Method.FunctionMacro(true) : Method.Declaration());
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
