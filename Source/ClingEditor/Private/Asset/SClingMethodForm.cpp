#include "Asset/SClingMethodForm.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ClingScriptBlueprint.h"
#include "Styling/AppStyle.h"
#include "Styling/CoreStyle.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "ClingMethodForm"

namespace ClingMethodForm
{
static FText ModeLabel(EClingParameterMode Mode)
{
	switch (Mode)
	{
	case EClingParameterMode::ConstReference: return LOCTEXT("Ref", "Const ref");
	case EClingParameterMode::Output: return LOCTEXT("Output", "Output");
	case EClingParameterMode::InOut: return LOCTEXT("InOut", "In / out");
	default: return LOCTEXT("Value", "Input");
	}
}
}

TSharedRef<SWidget> SClingMethodForm::TypePicker(FRow Row, ETypeUse Use, FName OwnerPackage)
{
	return SNew(SHorizontalBox)
		+ SHorizontalBox::Slot().FillWidth(1)
		[
			SNew(SEditableTextBox)
			.Text_Lambda([Row] { return FText::FromString(Row->Type); })
			.HintText(LOCTEXT("EnterType", "C++ type"))
			.ToolTipText(LOCTEXT("ChooseType", "Choose a common type or type a native Blueprint type such as TArray<FVector>."))
			.OnTextChanged_Lambda([Row](const FText& Text)
			{
				if (Row->Type != Text.ToString()) Row->ScriptPath.Reset();
				Row->Type = Text.ToString();
			})
		]
		+ SHorizontalBox::Slot().AutoWidth()
		[
			SNew(SComboButton)
			.ToolTipText(LOCTEXT("TypeMenu", "Choose a common type"))
			.OnGetMenuContent_Lambda([Row, Use, OwnerPackage]
			{
				FMenuBuilder Menu(true, nullptr);
				auto Choices = [&](std::initializer_list<const TCHAR*> Names)
				{
					for (const TCHAR* Name : Names)
					{
						Menu.AddMenuEntry(FText::FromString(Name), FText(), FSlateIcon(),
							FUIAction(FExecuteAction::CreateLambda([Row, Name] { Row->Type = Name; Row->ScriptPath.Reset(); })));
					}
				};
				if (Use == ETypeUse::Return) Choices({ TEXT("void") });
				if (Use == ETypeUse::Parameter)
				{
					Menu.AddSubMenu(LOCTEXT("Peers", "Script Blueprint"), LOCTEXT("PeersHint", "Choose a Script Blueprint. Apply also adds its include."),
						FNewMenuDelegate::CreateLambda([Row, OwnerPackage](FMenuBuilder& Sub)
						{
							TArray<FAssetData> Assets;
							FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get()
								.GetAssetsByClass(UClingScriptBlueprint::StaticClass()->GetClassPathName(), Assets);
							Assets.Sort([](const auto& A, const auto& B) { return A.PackageName.LexicalLess(B.PackageName); });
							int32 Count = 0;
							for (const auto& Data : Assets)
							{
								if (Data.PackageName == OwnerPackage || !Data.PackageName.ToString().StartsWith(TEXT("/Game/"))) continue;
								++Count;
								Sub.AddMenuEntry(FText::FromName(Data.PackageName), FText(), FSlateIcon(),
									FUIAction(FExecuteAction::CreateLambda([Row, Data]
									{
										auto* Script = Cast<UClingScriptBlueprint>(Data.GetAsset());
										if (!Script || !Script->ParentClass) return;
										Row->Mode = EClingParameterMode::Value;
										Row->Type = FString(Script->ParentClass->GetPrefixCPP()) + Script->GetName() + TEXT("*");
										Row->ScriptPath = Script->GetPathName();
										Row->Default.Reset();
									})));
							}
							if (Count == 0) Sub.AddMenuEntry(LOCTEXT("None", "No saved Script Blueprints"), FText(), FSlateIcon(), FUIAction());
						}));
					Menu.AddMenuSeparator();
				}
				Choices({ TEXT("bool"), TEXT("uint8"), TEXT("int32"), TEXT("int64"), TEXT("float"), TEXT("double"),
					TEXT("FName"), TEXT("FString"), TEXT("FText") });
				Menu.AddMenuSeparator();
				Choices({ TEXT("FVector2D"), TEXT("FVector"), TEXT("FRotator"), TEXT("FTransform"), TEXT("FLinearColor"), TEXT("FColor") });
				Menu.AddMenuSeparator();
				if (Use == ETypeUse::Field) Choices({ TEXT("TObjectPtr<UObject>"), TEXT("TObjectPtr<AActor>") });
				else Choices({ TEXT("UObject*"), TEXT("AActor*") });
				Choices({ TEXT("TSubclassOf<AActor>"), TEXT("TSoftObjectPtr<AActor>"), TEXT("TSoftClassPtr<AActor>") });
				Menu.AddMenuSeparator();
				Choices({ TEXT("TArray<FString>"), TEXT("TArray<TObjectPtr<AActor>>"), TEXT("TSet<FName>"), TEXT("TMap<FName, int32>") });
				return Menu.MakeWidget();
			})
		];
}

TSharedRef<SWidget> SClingMethodForm::DirectionPicker(FRow Row)
{
	return SNew(SComboButton)
		.ToolTipText(LOCTEXT("ModeHelp", "Input by value, read-only const T&, output T&, or a modifiable UPARAM(ref) T& input."))
		.OnGetMenuContent_Lambda([Row]
		{
			FMenuBuilder Menu(true, nullptr);
			for (auto Mode : { EClingParameterMode::Value, EClingParameterMode::ConstReference, EClingParameterMode::Output, EClingParameterMode::InOut })
			{
				Menu.AddMenuEntry(ClingMethodForm::ModeLabel(Mode), FText(), FSlateIcon(),
					FUIAction(FExecuteAction::CreateLambda([Row, Mode] { Row->Mode = Mode; })));
			}
			return Menu.MakeWidget();
		})
		.ButtonContent()[SNew(STextBlock).Text_Lambda([Row] { return ClingMethodForm::ModeLabel(Row->Mode); })];
}

void SClingMethodForm::Construct(const FArguments& Args)
{
	const auto* Initial = Args._Method;
	ScriptPackage = Args._OwnerPackage;
	Result = MakeShared<FClingMethodParameter>();
	Result->Type = Initial ? Initial->Type : TEXT("void");
	if (Initial)
	{
		bConst = Initial->bConst;
		bPure = Initial->bPure;
		for (const auto& Param : Initial->Parameters) Parameters.Add(MakeShared<FClingMethodParameter>(Param));
	}
	ChildSlot
	[
		SNew(SBorder).Padding(16).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder"))
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 16)
			[
				SNew(STextBlock).Font(FCoreStyle::GetDefaultFontStyle("Bold", 16))
				.Text(Initial ? LOCTEXT("Edit", "Edit signature") : LOCTEXT("Add", "New function"))
			]
			+ SVerticalBox::Slot().FillHeight(1)
			[
				SNew(SScrollBox)
				+ SScrollBox::Slot().Padding(0, 0, 12, 0)
				[
					SNew(SVerticalBox)
					+ SVerticalBox::Slot().AutoHeight()
					[
						SNew(SHorizontalBox)
						+ SHorizontalBox::Slot().FillWidth(1.5f).Padding(0, 0, 10, 0)
						[
							SNew(SVerticalBox)
							+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 4)
							[SNew(STextBlock).Text(LOCTEXT("Name", "Function name"))]
							+ SVerticalBox::Slot().AutoHeight()
							[SAssignNew(NameBox, SEditableTextBox).Text(Initial ? FText::FromString(Initial->Name) : FText())
								.IsReadOnly(Args._LockName)
								.ToolTipText(Args._LockName ? LOCTEXT("PublishedName", "Published names stay stable for Blueprint callers. Add a new function to change this name.") : FText::GetEmpty())
								.HintText(LOCTEXT("NameHint", "e.g. CalculateDamage"))]
						]
						+ SHorizontalBox::Slot().FillWidth(1)
						[
							SNew(SVerticalBox)
							+ SVerticalBox::Slot().AutoHeight().Padding(0, 0, 0, 4)
							[SNew(STextBlock).Text(LOCTEXT("Return", "Return type"))]
							+ SVerticalBox::Slot().AutoHeight()[TypePicker(Result, ETypeUse::Return)]
						]
					]
					+ SVerticalBox::Slot().AutoHeight().Padding(0, 12, 0, 4)
					[SNew(STextBlock).Text(LOCTEXT("Category", "Blueprint category"))]
					+ SVerticalBox::Slot().AutoHeight()
					[
						SNew(SHorizontalBox)
						+ SHorizontalBox::Slot().FillWidth(1)
						[SAssignNew(Category, SEditableTextBox).Text(Initial ? FText::FromString(Initial->Category) : FText())
							.HintText(LOCTEXT("CategoryHint", "Optional, e.g. Combat|Damage"))]
						+ SHorizontalBox::Slot().AutoWidth().Padding(12, 0).VAlign(VAlign_Center)
						[
							SNew(SCheckBox).IsChecked(bPure ? ECheckBoxState::Checked : ECheckBoxState::Unchecked)
							.OnCheckStateChanged_Lambda([this](ECheckBoxState State) { bPure = State == ECheckBoxState::Checked; })
							[SNew(STextBlock).Text(LOCTEXT("Pure", "Blueprint pure"))]
						]
						+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
						[
							SNew(SCheckBox).IsChecked(bConst ? ECheckBoxState::Checked : ECheckBoxState::Unchecked)
							.OnCheckStateChanged_Lambda([this](ECheckBoxState State) { bConst = State == ECheckBoxState::Checked; })
							[SNew(STextBlock).Text(LOCTEXT("Const", "Const"))]
						]
					]
					+ SVerticalBox::Slot().AutoHeight().Padding(0, 20, 0, 6)
					[
						SNew(SHorizontalBox)
						+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
						[SNew(STextBlock).Font(FAppStyle::GetFontStyle("NormalFontBold")).Text(LOCTEXT("Parameters", "Parameters"))]
						+ SHorizontalBox::Slot().AutoWidth()
						[
							SNew(SButton).Text(LOCTEXT("AddParam", "+ Parameter"))
							.OnClicked_Lambda([this]
							{
								AddParameter({TEXT("int32"), FString()});
								return FReply::Handled();
							})
						]
					]
					+ SVerticalBox::Slot().AutoHeight()[SAssignNew(Rows, SVerticalBox)]
					+ SVerticalBox::Slot().AutoHeight().Padding(0, 16, 0, 6)
					[
						SNew(SBorder).BorderImage(FAppStyle::GetBrush("ToolPanel.DarkGroupBorder")).Padding(10)
						[SNew(STextBlock).AutoWrapText(true).Text_Lambda([this] { return FText::FromString(Read().Declaration()); })]
					]
					+ SVerticalBox::Slot().AutoHeight()
					[
						SNew(STextBlock).AutoWrapText(true).ColorAndOpacity(FSlateColor::UseSubduedForeground())
						.Text(LOCTEXT("Note", "Apply updates the draft. Compile to publish the function to Blueprints."))
					]
				]
			]
			+ SVerticalBox::Slot().AutoHeight().HAlign(HAlign_Right).Padding(0, 12, 0, 0)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 10, 0)
				[SNew(SButton).Text(LOCTEXT("Cancel", "Cancel")).OnClicked(Args._OnCancel)]
				+ SHorizontalBox::Slot().AutoWidth()
				[SNew(SButton).ButtonStyle(FAppStyle::Get(), "PrimaryButton").Text(LOCTEXT("Apply", "Apply")).OnClicked(Args._OnApply)]
			]
		]
	];
	RebuildParameters();
}

void SClingMethodForm::SetReturn(const FString& Type)
{
	Result->Type = Type;
}

void SClingMethodForm::AddParameter(const FClingMethodParameter& Parameter)
{
	Parameters.Add(MakeShared<FClingMethodParameter>(Parameter));
	RebuildParameters();
}

void SClingMethodForm::RemoveParameter(int32 Index)
{
	if (!Parameters.IsValidIndex(Index)) return;
	Parameters.RemoveAt(Index);
	RebuildParameters();
}

void SClingMethodForm::MoveParameter(int32 Index, int32 Step)
{
	if (!Parameters.IsValidIndex(Index) || !Parameters.IsValidIndex(Index + Step)) return;
	Parameters.Swap(Index, Index + Step);
	RebuildParameters();
}

void SClingMethodForm::RebuildParameters()
{
	Rows->ClearChildren();
	if (Parameters.IsEmpty())
	{
		Rows->AddSlot().AutoHeight().Padding(0, 4)
		[SNew(STextBlock).Text(LOCTEXT("Empty", "No parameters")).ColorAndOpacity(FSlateColor::UseSubduedForeground())];
	}
	for (int32 Index = 0; Index < Parameters.Num(); ++Index)
	{
		auto Row = Parameters[Index];
		Rows->AddSlot().AutoHeight().Padding(0, 3)
		[
			SNew(SBorder).Padding(8).BorderImage(FAppStyle::GetBrush("ToolPanel.DarkGroupBorder"))
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot().AutoHeight()
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
					[SNew(SBox).WidthOverride(96)[DirectionPicker(Row)]]
					+ SHorizontalBox::Slot().FillWidth(1).Padding(6, 0)
					[TypePicker(Row, ETypeUse::Parameter, ScriptPackage)]
					+ SHorizontalBox::Slot().FillWidth(1)
					[
						SNew(SEditableTextBox).Text(FText::FromString(Row->Name))
						.HintText(LOCTEXT("ParamName", "Parameter name"))
						.OnTextChanged_Lambda([Row](const FText& Text) { Row->Name = Text.ToString(); })
					]
					+ SHorizontalBox::Slot().AutoWidth().Padding(4, 0, 0, 0)
					[
						SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton").Text(INVTEXT("↑"))
						.ToolTipText(LOCTEXT("Up", "Move up")).IsEnabled(Index > 0)
						.OnClicked_Lambda([this, Index] { MoveParameter(Index, -1); return FReply::Handled(); })
					]
					+ SHorizontalBox::Slot().AutoWidth()
					[
						SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton").Text(INVTEXT("↓"))
						.ToolTipText(LOCTEXT("Down", "Move down")).IsEnabled(Index + 1 < Parameters.Num())
						.OnClicked_Lambda([this, Index] { MoveParameter(Index, 1); return FReply::Handled(); })
					]
					+ SHorizontalBox::Slot().AutoWidth()
					[
						SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton").Text(INVTEXT("×"))
						.ToolTipText(LOCTEXT("Remove", "Remove parameter"))
						.OnClicked_Lambda([this, Index] { RemoveParameter(Index); return FReply::Handled(); })
					]
				]
				+ SVerticalBox::Slot().AutoHeight().Padding(102, 4, 0, 0)
				[
					SNew(SEditableTextBox).Text_Lambda([Row] { return FText::FromString(Row->Default); })
					.Visibility_Lambda([Row] { return Row->IsMutable() ? EVisibility::Collapsed : EVisibility::Visible; })
					.HintText(LOCTEXT("Default", "Optional C++ default value"))
					.OnTextChanged_Lambda([Row](const FText& Text) { Row->Default = Text.ToString(); })
				]
			]
		];
	}
}

FClingMethodSignature SClingMethodForm::Read() const
{
	FClingMethodSignature Method;
	Method.Name = NameBox->GetText().ToString().TrimStartAndEnd();
	Method.Type = Result->Type.TrimStartAndEnd();
	Method.bConst = bConst;
	Method.bPure = bPure;
	Method.Category = Category->GetText().ToString().TrimStartAndEnd();
	for (const auto& Row : Parameters)
	{
		auto& P = Method.Parameters.Add_GetRef(*Row);
		P.Name.TrimStartAndEndInline();
		P.Type.TrimStartAndEndInline();
		P.Default.TrimStartAndEndInline();
		if (P.IsMutable()) P.Default.Reset();
	}
	return Method;
}
#undef LOCTEXT_NAMESPACE
