#include "Asset/ClingScriptVariableDetails.h"

#include "Asset/ClingScriptClassFilter.h"
#include "Asset/ClingScriptDefaults.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/SClingScriptViews.h"
#include "DetailCategoryBuilder.h"
#include "DetailLayoutBuilder.h"
#include "DetailWidgetRow.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "IDetailPropertyRow.h"
#include "IDetailsView.h"
#include "IPropertyUtilities.h"
#include "IStructureDetailsView.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Math/UnitConversion.h"
#include "PropertyEditorModule.h"
#include "ScopedTransaction.h"
#include "StructUtils/PropertyBag.h"
#include "UObject/StructOnScope.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "ClingScriptVariableDetails"

namespace ClingVariableDetails
{
static FString Options(const FClingScriptDocument& Doc, const FClingScriptDocument::FMember& Field)
{
	return Doc.Text.Mid(Field.DeclarationOffset, Field.SpecifiersEnd - Field.DeclarationOffset);
}

static TSharedRef<STextBlock> Label(const FText& Text)
{
	return SNew(STextBlock).Text(Text).Font(IDetailLayoutBuilder::GetDetailFont()).ToolTipText(Text);
}
}

TSharedRef<SWidget> SClingScriptViews::MakeVariableDetails(const FClingScriptDocument::FMember& Field)
{
	// My Blueprint edits a skeleton variable through an FProperty wrapper.
	// A draft may not even have a skeleton yet. Use an isolated description
	// and UE's Details layout, and publish to NewVariables only on compile.
	auto Struct = MakeShared<FStructOnScope>(FBPVariableDescription::StaticStruct());
	auto& Variable = *reinterpret_cast<FBPVariableDescription*>(Struct->GetStructMemory());
	Variable.VarName = FName(*Field.Name);
	Variable.VarType = Field.FieldPin;
	Field.Property.ApplyTo(Variable, nullptr);
	FDetailsViewArgs Args;
	Args.bHideSelectionTip = true;
	Args.bLockable = false;
	Args.bUpdatesFromSelection = false;
	Args.NameAreaSettings = FDetailsViewArgs::HideNameArea;
	auto& Properties = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
	auto Panel = Properties.CreateStructureDetailView(Args, FStructureDetailsViewArgs(), nullptr);
	Panel->GetDetailsView()->SetGenericLayoutDetailsDelegate(FOnGetDetailCustomizationInstance::CreateSPLambda(this,
		[this, Name = Field.Name, Pin = Variable.VarType, Selection = VariableSelection]() -> TSharedRef<IDetailCustomization>
		{
			auto Customization = MakeShared<FClingScriptVariableDetails>(SharedThis(this), Name, Pin);
			// PropertyEditor can finish a deferred refresh of the previous
			// selection after we have already opened a different variable.
			if (Selection == VariableSelection) VariableDetails = Customization;
			return Customization;
		}));
	Panel->GetOnFinishedChangingPropertiesDelegate().AddSPLambda(this, [this](const FPropertyChangedEvent& Event)
	{
		if (!Asset.IsValid() || !Asset->GeneratedClass || Asset->bBeingCompiled || Event.ChangeType == EPropertyChangeType::Interactive) return;
		const auto* CDO = Asset->GeneratedClass->GetDefaultObject(false);
		if (CDO && Event.GetNumObjectsBeingEdited() == 1 && Event.GetObjectBeingEdited(0) == CDO)
			FBlueprintEditorUtils::MarkBlueprintAsModified(Asset.Get(), Event);
	});
	Panel->SetStructureData(Struct);
	return SNew(SBox).IsEnabled(this, &SClingScriptViews::CanEdit)[Panel->GetWidget().ToSharedRef()];
}

bool FClingScriptVariableDetails::Apply(const FClingScriptPropertyEdit& Change)
{
	auto Editor = View.Pin();
	if (!Editor || Editor->VariableDetails.Pin().Get() != this || Editor->bUpdating || !Editor->CanEdit() ||
		Editor->View != SClingScriptViews::EView::Members || Editor->Selected != FieldName || Editor->HasOpenMemberForm()) return false;
	auto& BP = *Editor->Asset;
	FClingScriptDocument Candidate;
	FString Error, Updated;
	auto Reject = [&]
	{
		Editor->SetStatus(FText::FromString(Error), true);
		return false;
	};
	// An initializer may have changed in its own widget since this layout
	// was built. Splice into the latest draft, never a saved copy of it.
	if (!FClingScriptDocument::Parse(BP, FClingScriptDocument::Read(BP), Candidate, Error)) return Reject();
	const auto* Field = Candidate.Find(FieldName);
	if (!Field || Field->bMethod || Field->bCppField || Field->Type != Type ||
		!Macro.Equals(ClingVariableDetails::Options(Candidate, *Field), ESearchCase::CaseSensitive))
	{
		Error = LOCTEXT("Stale", "The variable changed. Select it again to edit the current declaration.").ToString();
		return Reject();
	}
	if (Change.Action == EAction::SetValue || Change.Action == EAction::SetFlag)
	{
		const auto* Option = ClingPropertyMetadata::Find(Presets, Change.Key);
		if (Option && !ClingPropertyMetadata::Validate(*Option, Change.Value, Metadata, Error)) return Reject();
	}
	if (!Change.Apply(Macro, Updated, Error)) return Reject();
	if (Updated.Equals(Macro, ESearchCase::CaseSensitive)) return true;
	const FString Source = Candidate.Text.Left(Field->DeclarationOffset) + Updated + Candidate.Text.Mid(Field->SpecifiersEnd);
	if (!FClingScriptDocument::Parse(BP, Source, Candidate, Error)) return Reject();
	FScopedTransaction Edit(LOCTEXT("EditVariable", "Edit Script Blueprint variable"));
	FClingScriptDocument::SetDraft(BP, Source);
	Editor->bEditing = false;
	Editor->Doc = MoveTemp(Candidate);
	Macro = MoveTemp(Updated);
	const auto& Property = Editor->Doc.Find(FieldName)->Property;
	Metadata = Property.Metadata;
	Presets = ClingPropertyMetadata::Describe(Pin, Property.Flags, Metadata, BP.ParentClass);
	Editor->SetStatus(LOCTEXT("Apply", "Variable updated in C++ Source. Compile to apply it to the class."));
	if (const auto Utils = Utilities.Pin()) Utils->RequestForceRefresh();
	return true;
}

bool FClingScriptVariableDetails::SetInitializer(bool bEnabled)
{
	const auto Editor = View.Pin();
	if (!Editor || Editor->VariableDetails.Pin().Get() != this || Editor->bUpdating || !Editor->CanEdit() ||
		Editor->View != SClingScriptViews::EView::Members || Editor->Selected != FieldName || Editor->HasOpenMemberForm() ||
		!FClingScriptDefault::HasLiteral(Type) || !Editor->ReadForNavigation()) return false;
	auto& Doc = Editor->Doc;
	const auto* Field = Doc.Find(FieldName);
	if (!Field || Field->bMethod || Field->bCppField || Field->Type != Type ||
		!Macro.Equals(ClingVariableDetails::Options(Doc, *Field), ESearchCase::CaseSensitive)) return false;
	if (Field->bHasInitializer == bEnabled) return true;

	// A new field has no compiled default yet. For an existing one, don't
	// silently replace the designer's current value with zero when opting in.
	FClingScriptDefault Initial;
	if (bEnabled && ClassValue.IsValid()) Initial.Read(*Editor->Asset, FName(*FieldName), Type);
	const FString Literal = bEnabled ? Initial.Literal(Type) : FString();
	const FString Source = bEnabled ? Doc.Replace(*Field, Literal) : Doc.WithoutInitializer(*Field);
	if (Source == Doc.Text || !Editor->ProjectMemberEdit(Source, *Field, Literal, !bEnabled)) return false;

	FScopedTransaction Edit(LOCTEXT("ToggleInitializer", "Change Script Blueprint initializer"));
	FClingScriptDocument::SetDraft(*Editor->Asset, Source);
	Editor->bEditing = false;
	// Disarm callbacks queued on the old value before the deferred refresh.
	Editor->PropertyView.Reset();
	Editor->DefaultEditor.Reset();
	Editor->DefaultLiteral = Literal;
	Editor->SetStatus(LOCTEXT("InitializerChanged", "Initializer updated in C++ Source. Compile to apply the draft."));
	if (const auto Utils = Utilities.Pin()) Utils->RequestForceRefresh();
	return true;
}

void FClingScriptVariableDetails::AddAccess(IDetailCategoryBuilder& Category, EGroup Group, const FText& Label)
{
	// Read the actual token. Interp implies Edit and BlueprintVisible, but
	// must not cause us to invent EditAnywhere or BlueprintReadWrite.
	const FString Selected = FClingScriptPropertyEdit::SelectedOption(Macro, Group);
	auto& Row = Category.AddCustomRow(Label, Group == EGroup::Display);
	Row.NameContent()[ClingVariableDetails::Label(Label)];
	Row.ValueContent()
	[
		SNew(SComboButton)
		.OnGetMenuContent_Lambda([this, Selected, Group]
		{
			FMenuBuilder Menu(true, nullptr);
			if (!Selected.IsEmpty())
				Menu.AddMenuEntry(LOCTEXT("Unspecified", "Unspecified"), FText(), FSlateIcon(),
					FUIAction(FExecuteAction::CreateSPLambda(this, [this, Selected] { Apply({EAction::DisableSpecifier, Selected, {}}); })));
			for (const auto& Option : FClingPropertySpecifiers::SupportedOptions())
			{
				if (Option.Group != Group) continue;
				const FString Key = Option.Name;
				Menu.AddMenuEntry(FText::FromString(Key), FText(), FSlateIcon(),
					FUIAction(FExecuteAction::CreateSPLambda(this, [this, Key] { Apply({EAction::EnableSpecifier, Key, {}}); }),
						FCanExecuteAction(), FIsActionChecked::CreateLambda([Key, Selected] { return Key == Selected; })),
					NAME_None, EUserInterfaceActionType::RadioButton);
			}
			return Menu.MakeWidget();
		})
		.ButtonContent()[ClingVariableDetails::Label(Selected.IsEmpty() ? LOCTEXT("Unspecified", "Unspecified") : FText::FromString(Selected))]
	];
}

void FClingScriptVariableDetails::AddText(IDetailCategoryBuilder& Category, FName Key, const FText& Label, bool bRemovable)
{
	const FString SourceValue = Metadata.FindRef(Key);
	const bool bFilter = FClingScriptClassFilter::Supports(Pin, Key);
	const FString Value = bFilter ? DisplayFilter(SourceValue) : SourceValue;
	const auto* Option = ClingPropertyMetadata::Find(Presets, Key.ToString());
	const FText Help = Option ? Option->Help : Label;
	const FText Tip = SourceValue == Value ? Help : FText::Format(LOCTEXT("SourceFilter", "{0}\n{1}"), Help, FText::FromString(SourceValue));
	const bool bFixed = Option && ((Option->Input == ClingPropertyMetadata::EInput::Flag && Value.IsEmpty()) ||
		(Option->Input == ClingPropertyMetadata::EInput::Enabled && Value == TEXT("true")));
	auto& Row = Category.AddCustomRow(FText::FromString(Key.ToString() + TEXT(" ") + Label.ToString()));
	Row.NameContent()[SNew(STextBlock).Font(IDetailLayoutBuilder::GetDetailFont()).Text(Label).ToolTipText(Option ? Option->Help : Label)];
	auto Inputs = SNew(SHorizontalBox);
	Inputs->AddSlot().FillWidth(1)
	[
		SNew(SEditableTextBox)
		.Tag(FName(*(TEXT("UECling.Metadata.") + Key.ToString())))
		.Text(FText::FromString(Value))
		.IsReadOnly(bFixed)
		.ToolTipText(Tip)
		.HintText(bRemovable ? LOCTEXT("Flag", "Flag (no value)") : FText::GetEmpty())
		.OnTextCommitted_Lambda([this, Key, bRemovable, Value](const FText& Text, ETextCommit::Type)
		{
			const FString NewText = Text.ToString();
			if (!NewText.Equals(Value, ESearchCase::CaseSensitive) &&
				!Apply({!NewText.IsEmpty() ? EAction::SetValue : bRemovable ? EAction::SetFlag : EAction::RemoveMetadata, Key.ToString(), NewText}))
			{
				if (auto Utils = Utilities.Pin()) Utils->RequestForceRefresh();
			}
		})
	];
	if (Option && !Suggestions(*Option).IsEmpty())
		Inputs->AddSlot().AutoWidth()
		[
			SNew(SComboButton)
			.ToolTipText(LOCTEXT("ChooseValue", "Choose a value"))
			.OnGetMenuContent(this, &FClingScriptVariableDetails::ValueMenu, Key.ToString())
		];
	if (bRemovable)
		Inputs->AddSlot().AutoWidth().Padding(3, 0)
		[
			SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton")
			.Text(LOCTEXT("Remove", "Remove"))
			.ToolTipText(FText::Format(LOCTEXT("RemoveKey", "Remove {0} from UPROPERTY"), Label))
			.OnClicked_Lambda([this, Key] { Apply({EAction::RemoveMetadata, Key.ToString(), {}}); return FReply::Handled(); })
		];
	Row.ValueContent().MinDesiredWidth(170)[Inputs];
}

TSharedRef<SWidget> FClingScriptVariableDetails::MetadataMenu()
{
	using namespace ClingPropertyMetadata;
	FMenuBuilder Menu(true, nullptr);
	Menu.AddSearchWidget();
	FText CurrentSection;
	for (const FOption& Option : Presets)
	{
		if (Metadata.Contains(FName(*Option.Key))) continue;
		if (!CurrentSection.IdenticalTo(Option.Section))
		{
			if (!CurrentSection.IsEmpty()) Menu.EndSection();
			CurrentSection = Option.Section;
			Menu.BeginSection(FName(*Option.Key), CurrentSection);
		}
		Menu.AddMenuEntry(FText::FromString(Option.Key), Option.Help, FSlateIcon(), FUIAction(
			FExecuteAction::CreateSP(this, &FClingScriptVariableDetails::SelectMetadata,
				Option.Key, Option.Input == EInput::Flag, Option.Initial)));
	}
	if (!CurrentSection.IsEmpty()) Menu.EndSection();
	Menu.AddMenuSeparator();
	Menu.AddMenuEntry(LOCTEXT("CustomMetadata", "Custom key…"), LOCTEXT("CustomHint", "Add a project-specific value or flag."),
		FSlateIcon(), FUIAction(FExecuteAction::CreateSP(this, &FClingScriptVariableDetails::SelectMetadata, FString(), false, FString())));
	return Menu.MakeWidget();
}

TArray<FString> FClingScriptVariableDetails::Suggestions(const ClingPropertyMetadata::FOption& Option) const
{
	if (Option.Input == ClingPropertyMetadata::EInput::Boolean) return {TEXT("true"), TEXT("false")};
	if (!Option.Choices.IsEmpty()) return Option.Choices;
	const FString& Key = Option.Key;
	TArray<FString> Choices;
	const auto Editor = View.Pin();
	if (!Editor || !Editor->Asset.IsValid()) return Choices;
	if (FClingScriptClassFilter::Supports(Pin, FName(*Key)))
	{
		ScriptClassPaths.GenerateKeyArray(Choices);
		return Choices;
	}
	if (Key == TEXT("Units") || Key == TEXT("ForceUnits"))
	{
		for (int32 I = 0; I < static_cast<int32>(EUnit::Unspecified); ++I)
		{
			const TCHAR* Unit = FUnitConversion::GetUnitDisplayString(static_cast<EUnit>(I));
			if (Unit && *Unit && FUnitConversion::UnitFromString(Unit).IsSet()) Choices.AddUnique(Unit);
		}
	}
	else if (Key == TEXT("TitleProperty"))
	{
		if (const auto* Element = Cast<UScriptStruct>(Pin.PinSubCategoryObject.Get()))
		{
			for (TFieldIterator<FProperty> It(Element); It; ++It)
				if (!It->HasAnyPropertyFlags(CPF_Deprecated)) Choices.Add(It->GetName());
		}
	}
	else if (Key == TEXT("EditCondition") || Key == TEXT("DisplayAfter") || Key == TEXT("ForceRebuildProperty") || Key == TEXT("ArrayClamp"))
	{
		const bool bBool = Key == TEXT("EditCondition");
		const bool bArray = Key == TEXT("ArrayClamp");
		// A member can exist only in the current draft. Avoid consulting a
		// previous generation's local fields or loading dependent assets.
		for (const auto& Member : Editor->Doc.Members)
		{
			if (Member.Name == FieldName || Member.bMethod || Member.bCppField) continue;
			if (bBool && Member.Type != TEXT("bool")) continue;
			if (bArray && !Member.Type.StartsWith(TEXT("TArray<"))) continue;
			Choices.Add(Member.Name);
		}
		if (const UClass* Parent = Editor->Asset->ParentClass)
		{
			for (TFieldIterator<FProperty> It(Parent); It; ++It)
			{
				if (!It->HasAnyPropertyFlags(CPF_Edit | CPF_BlueprintVisible) || It->HasAnyPropertyFlags(CPF_Deprecated)) continue;
				if (bBool && !It->IsA<FBoolProperty>()) continue;
				if (bArray && !It->IsA<FArrayProperty>()) continue;
				Choices.AddUnique(It->GetName());
			}
		}
	}
	else if (Key == TEXT("GetOptions") || Key == TEXT("GetKeyOptions") || Key == TEXT("GetValueOptions"))
	{
		// Inspect published signatures only. Never call user code to populate this list.
		const UClass* Owner = Editor->Asset->GeneratedClass ? Editor->Asset->GeneratedClass.Get() : Editor->Asset->ParentClass.Get();
		if (Owner)
		{
			for (TFieldIterator<UFunction> It(Owner); It; ++It)
			{
				const auto* Return = CastField<FArrayProperty>(It->GetReturnProperty());
				if (It->NumParms == 1 && Return && (Return->Inner->IsA<FStrProperty>() || Return->Inner->IsA<FNameProperty>()))
					Choices.AddUnique(It->GetName());
			}
		}
	}
	else if (Key == TEXT("ValidEnumValues") || Key == TEXT("InvalidEnumValues") || Key == TEXT("DefaultType"))
	{
		if (const UEnum* Enum = Key == TEXT("DefaultType") ? StaticEnum<EPropertyBagPropertyType>() : Cast<UEnum>(Pin.PinSubCategoryObject.Get()))
		{
			for (int32 I = 0; I < Enum->NumEnums(); ++I)
				if (!Enum->HasMetaData(TEXT("Hidden"), I) && !Enum->GetNameStringByIndex(I).EndsWith(TEXT("_MAX")))
					Choices.Add(Enum->GetNameStringByIndex(I));
		}
	}
	return Choices;
}

// Shorten only known generated paths. An unchanged textbox must never rewrite
// an explicit path in the source, even if it is the only choice at the moment.
FString FClingScriptVariableDetails::DisplayFilter(const FString& Value) const
{
	if (!Value.Contains(TEXT("/"))) return Value;
	TArray<FString> Tokens;
	Value.ParseIntoArrayWS(Tokens, TEXT(","), true);
	bool bShortened = false;
	for (auto& Token : Tokens)
	{
		const FString* Choice = ScriptObjectPaths.FindKey(Token);
		if (!Choice) Choice = ScriptClassPaths.FindKey(Token);
		if (Choice)
		{
			Token = *Choice;
			bShortened = true;
		}
	}
	return bShortened ? FString::Join(Tokens, TEXT(", ")) : Value;
}

TSharedRef<SWidget> FClingScriptVariableDetails::ValueMenu(FString ExistingKey)
{
	FMenuBuilder Menu(true, nullptr);
	const auto* Option = ClingPropertyMetadata::Find(Presets, ExistingKey);
	const TArray<FString> Choices = Option ? Suggestions(*Option) : NewChoices;
	const FString Key = ExistingKey.IsEmpty() ? NewKey->GetText().ToString() : ExistingKey;
	const bool bClassFilter = FClingScriptClassFilter::Supports(Pin, FName(*Key));
	const bool bList = Key == TEXT("ValidEnumValues") || Key == TEXT("InvalidEnumValues") ||
		(bClassFilter && Key != TEXT("MetaClass"));
	FString Prefix;
	TArray<FString> Selected;
	if (bList)
	{
		Prefix = ExistingKey.IsEmpty() ? NewValue->GetText().ToString() : Metadata.FindRef(FName(*ExistingKey));
		Prefix.TrimEndInline();
		(bClassFilter ? DisplayFilter(Prefix) : Prefix).ParseIntoArray(Selected, TEXT(","));
		for (FString& Item : Selected) Item.TrimStartAndEndInline();
		if (!Prefix.IsEmpty() && !Prefix.EndsWith(TEXT(","))) Prefix += TEXT(",");
	}
	if (bClassFilter || Choices.Num() > 8) Menu.AddSearchWidget();
	for (const FString& Choice : Choices)
	{
		// Picking another class or enumerator must not drop a list already entered by hand.
		const bool bSelected = bList && Selected.Contains(Choice);
		const FString& Spelling = bClassFilter ? ScriptObjectPaths.FindChecked(Choice) : Choice;
		const FString Value = Prefix + Spelling;
		const FText ToolTip = bClassFilter ? FText::FromString(Spelling) : FText();
		Menu.AddMenuEntry(FText::FromString(Choice), ToolTip, FSlateIcon(),
			FUIAction(FExecuteAction::CreateSPLambda(this, [this, ExistingKey, Value]
			{
				if (ExistingKey.IsEmpty()) NewValue->SetText(FText::FromString(Value));
				else Apply({EAction::SetValue, ExistingKey, Value});
			}), FCanExecuteAction::CreateLambda([bSelected] { return !bSelected; })));
	}
	return Menu.MakeWidget();
}

void FClingScriptVariableDetails::SelectMetadata(FString Key, bool bFlag, FString Initial)
{
	const auto* Option = ClingPropertyMetadata::Find(Presets, Key);
	bCustomKey = Key.IsEmpty();
	bNewFlag = bFlag;
	NewHelp = Option ? Option->Help : FText::GetEmpty();
	NewChoices = Option ? Suggestions(*Option) : TArray<FString>();
	NewKey->SetText(FText::FromString(Key));
	NewValue->SetIsReadOnly(Option && Option->Input == ClingPropertyMetadata::EInput::Enabled);
	NewValue->SetText(FText::FromString(Initial));
}

FReply FClingScriptVariableDetails::AddEntry()
{
	const FString Key = NewKey->GetText().ToString().TrimStartAndEnd();
	const FString Value = NewValue->GetText().ToString();
	if (Key.Len() < NAME_SIZE && Metadata.Contains(FName(*Key)))
	{
		if (auto Editor = View.Pin()) Editor->SetStatus(LOCTEXT("Duplicate", "This key already exists. Edit its row instead."), true);
	}
	else if (!Key.IsEmpty() && (bNewFlag || !Value.IsEmpty()))
	{
		if (Apply({bNewFlag ? EAction::SetFlag : EAction::SetValue, Key, Value}))
		{
			SelectMetadata({}, false, {});
			bCustomKey = false;
		}
	}
	return FReply::Handled();
}

void FClingScriptVariableDetails::AddMetadata(IDetailCategoryBuilder& Category)
{
	bCustomKey = bNewFlag = false;
	NewHelp = FText::GetEmpty();
	NewChoices.Reset();
	NewKey = SNew(SEditableTextBox).HintText(LOCTEXT("CustomName", "Key"))
		.Visibility_Lambda([this] { return bCustomKey ? EVisibility::Visible : EVisibility::Collapsed; });
	NewValue = SNew(SEditableTextBox).HintText(LOCTEXT("Value", "Value"))
		.Tag(TEXT("UECling.MetadataValue"))
		.ToolTipText_Lambda([this] { return NewHelp; })
		.IsEnabled_Lambda([this] { return bCustomKey || !NewKey->GetText().IsEmpty(); })
		.Visibility_Lambda([this] { return bNewFlag ? EVisibility::Collapsed : EVisibility::Visible; })
		.OnTextCommitted_Lambda([this](const FText&, ETextCommit::Type How)
		{
			if (How == ETextCommit::OnEnter) AddEntry();
		});
	auto& Row = Category.AddCustomRow(LOCTEXT("AddFilter", "Add metadata"));
	Row.NameContent()
	[
		SNew(SComboButton).Tag(TEXT("UECling.AddMetadata"))
		.ToolTipText_Lambda([this] { return NewHelp.IsEmpty() ? LOCTEXT("PickKey", "Search metadata for this type, or choose Custom key.") : NewHelp; })
		.OnGetMenuContent(this, &FClingScriptVariableDetails::MetadataMenu)
		.ButtonContent()
		[
			SNew(STextBlock).Font(IDetailLayoutBuilder::GetDetailFont()).Text_Lambda([this]
			{
				return bCustomKey || NewKey->GetText().IsEmpty() ? LOCTEXT("AddMetadata", "+ Metadata") : NewKey->GetText();
			})
		]
	];
	Row.ValueContent().MinDesiredWidth(200)
	[
		SNew(SHorizontalBox)
		+ SHorizontalBox::Slot().FillWidth(1)[NewKey.ToSharedRef()]
		+ SHorizontalBox::Slot().FillWidth(1)[NewValue.ToSharedRef()]
		+ SHorizontalBox::Slot().AutoWidth()
		[
			SNew(SComboButton).Tag(TEXT("UECling.MetadataChoices"))
			.Visibility_Lambda([this] { return NewChoices.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible; })
			.ToolTipText(LOCTEXT("ChooseValue", "Choose a value"))
			.OnGetMenuContent(this, &FClingScriptVariableDetails::ValueMenu, FString())
		]
		+ SHorizontalBox::Slot().AutoWidth().Padding(4, 0)
		[
			SNew(SCheckBox)
			.Visibility_Lambda([this] { return bCustomKey || bNewFlag ? EVisibility::Visible : EVisibility::Collapsed; })
			.IsEnabled_Lambda([this] { return bCustomKey; })
			.IsChecked_Lambda([this] { return bNewFlag ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
			.OnCheckStateChanged_Lambda([this](ECheckBoxState State) { bNewFlag = State == ECheckBoxState::Checked; })
			.ToolTipText(LOCTEXT("FlagTip", "Write this key without a value."))
			[ClingVariableDetails::Label(LOCTEXT("NewFlag", "Flag"))]
		]
		+ SHorizontalBox::Slot().AutoWidth()
		[
			SNew(SButton).Tag(TEXT("UECling.CommitMetadata")).Text(LOCTEXT("Add", "Add"))
			.IsEnabled_Lambda([this] { return !NewKey->GetText().IsEmpty() && (bNewFlag || !NewValue->GetText().IsEmpty()); })
			.OnClicked(this, &FClingScriptVariableDetails::AddEntry)
		]
	];
	TArray<FName> Keys;
	Metadata.GetKeys(Keys);
	Keys.Sort(FNameLexicalLess());
	for (const FName Key : Keys)
	{
		if (Key != TEXT("Category") && Key != TEXT("DisplayName") && Key != TEXT("ToolTip") &&
			Key != FClingCppClass::DelegateTypeKey && Key != FClingScriptDelegate::SignatureKey)
			AddText(Category, Key, FText::FromName(Key), true);
	}
}

void FClingScriptVariableDetails::CustomizeDetails(IDetailLayoutBuilder& Layout)
{
	using namespace ClingVariableDetails;
	Layout.HideCategory(TEXT("BPVariableDescription"));
	Layout.HideCategory(TEXT("BPVariableRepNotify"));
	auto Editor = View.Pin();
	if (!Editor || Editor->VariableDetails.Pin().Get() != this || !Editor->Asset.IsValid() || Editor->Selected != FieldName) return;
	const auto* Field = Editor->Doc.Find(FieldName);
	if (!Field || Field->bMethod || Field->bCppField) return;
	Macro = Options(Editor->Doc, *Field);
	Type = Field->Type;
	Metadata = Field->Property.Metadata;
	if (FClingScriptClassFilter::Supports(Pin, TEXT("AllowedClasses")))
		ScriptClassPaths = FClingScriptClassFilter().Choices(&ScriptObjectPaths);
	Presets = ClingPropertyMetadata::Describe(Pin, Field->Property.Flags, Metadata, Editor->Asset->ParentClass);
	Utilities = Layout.GetPropertyUtilities();
	auto& BP = *Editor->Asset;
	BP.OnCompiled().AddSPLambda(this, [this](UBlueprint*)
	{
		if (const auto Utils = Utilities.Pin()) Utils->RequestForceRefresh();
	});
	auto& Variable = Layout.EditCategory(TEXT("Variable"), LOCTEXT("Variable", "Variable"), ECategoryPriority::TypeSpecific);
	AddText(Variable, TEXT("Category"), LOCTEXT("Category", "Category"), false);
	AddText(Variable, TEXT("DisplayName"), LOCTEXT("Display", "Display Name"), false);
	AddText(Variable, TEXT("ToolTip"), LOCTEXT("Tooltip", "Tooltip"), false);
	AddAccess(Variable, EGroup::Edit, LOCTEXT("Edit", "Edit Access"));
	AddAccess(Variable, EGroup::Blueprint, LOCTEXT("Blueprint", "Blueprint Access"));
	AddAccess(Variable, EGroup::Display, LOCTEXT("DisplayMode", "Display Mode"));
	for (const auto& Entry : FClingPropertySpecifiers::SupportedOptions())
	{
		if (Entry.Group != EGroup::None || (Entry.Flags & FClingPropertySpecifiers::DelegateFlags)) continue;
		const FString Key = Entry.Name;
		const bool bEnabled = (Field->Property.Flags & Entry.Flags) == Entry.Flags;
		if (!bEnabled && Key == TEXT("EditFixedSize") && !Type.StartsWith(TEXT("TArray<")) &&
			!Type.StartsWith(TEXT("TMap<")) && !Type.StartsWith(TEXT("TSet<"))) continue;
		auto& Row = Variable.AddCustomRow(FText::FromString(Key), Key != TEXT("SaveGame") && Key != TEXT("Transient"));
		Row.NameContent()[Label(FText::FromString(FName::NameToDisplayString(Key, false)))];
		Row.ValueContent()
		[
			SNew(SCheckBox).IsChecked(bEnabled ? ECheckBoxState::Checked : ECheckBoxState::Unchecked)
			.OnCheckStateChanged_Lambda([this, Key](ECheckBoxState State)
			{
				Apply({State == ECheckBoxState::Checked ? EAction::EnableSpecifier : EAction::DisableSpecifier, Key, {}});
			})
		];
	}

	auto& Defaults = Layout.EditCategory(TEXT("DefaultValue"), LOCTEXT("DefaultValue", "Default Value"), ECategoryPriority::Important);
	const FName Name(*FieldName);
	auto* Published = BP.GeneratedClass ? FindFProperty<FProperty>(BP.GeneratedClass, Name) : nullptr;
	if (Published && Published->GetOwnerClass() == BP.GeneratedClass && Published->HasAnyPropertyFlags(CPF_Edit) &&
		!Published->HasAnyPropertyFlags(CPF_DisableEditOnTemplate))
	{
		if (auto* Row = Defaults.AddExternalObjectProperty({BP.GeneratedClass->GetDefaultObject()}, Name))
		{
			Row->DisplayName(LOCTEXT("ClassValue", "Class Default"));
			Row->ToolTip(LOCTEXT("ClassValueHint", "Current value on the compiled class. A new explicit initializer replaces it on compile. Removing the initializer keeps this value."));
			ClassValue = Row->GetPropertyHandle();
		}
	}
	if (FClingScriptDefault::HasLiteral(Type))
	{
		auto& Initial = Defaults.AddCustomRow(LOCTEXT("InitialFilter", "C++ Initializer"));
		const auto Hint = LOCTEXT("InitialHint", "Check to write a value in C++ Source. Uncheck to omit the initializer. This is different from explicitly setting zero.");
		Initial.NameContent()
		[
			SNew(SCheckBox).Tag(TEXT("UECling.UseInitializer")).ToolTipText(Hint)
			.IsChecked_Lambda([Weak = View, Name = FieldName]
			{
				const auto Current = Weak.Pin();
				const auto* Member = Current ? Current->Doc.Find(Name) : nullptr;
				return Member && Member->bHasInitializer ? ECheckBoxState::Checked : ECheckBoxState::Unchecked;
			})
			.OnCheckStateChanged_Lambda([this](ECheckBoxState State) { SetInitializer(State == ECheckBoxState::Checked); })
			[SNew(STextBlock).Text(LOCTEXT("Initial", "C++ Initializer")).Font(IDetailLayoutBuilder::GetDetailFont())]
		];
		if (Field->bHasInitializer)
			Initial.ValueContent().MinDesiredWidth(160)[Editor->MakeDefaultValue(*Field)];
		else
			Initial.ValueContent()[SNew(STextBlock).Text(LOCTEXT("NoInitial", "Not set")).ToolTipText(Hint)
				.ColorAndOpacity(FSlateColor::UseSubduedForeground()).Font(IDetailLayoutBuilder::GetDetailFont())];
	}
	else if (!ClassValue.IsValid())
		Defaults.AddCustomRow(LOCTEXT("Unavailable", "Class Default")).WholeRowContent()
		[SNew(STextBlock).AutoWrapText(true).Text(LOCTEXT("CompileFirst", "Compile with EditAnywhere or EditDefaultsOnly to edit a class default."))];

	AddMetadata(Layout.EditCategory(TEXT("Metadata"), LOCTEXT("Metadata", "Metadata"), ECategoryPriority::Variable));
	auto& Source = Layout.EditCategory(TEXT("Declaration"), LOCTEXT("Declaration", "C++ Declaration"));
	Source.AddCustomRow(LOCTEXT("Source", "Source")).WholeRowContent()
	[
		SNew(STextBlock).AutoWrapText(true).Text_Lambda([Weak = View, Name = FieldName]()
		{
			const auto Current = Weak.Pin();
			const auto* Member = Current ? Current->Doc.Find(Name) : nullptr;
			if (!Member) return FText::GetEmpty();
			const auto* CurrentBP = Current->Asset.Get();
			const FString& Text = CurrentBP && CurrentBP->bHasMethodDraft ? CurrentBP->MethodDraft : Current->Doc.Text;
			const int32 End = Member->DeclarationEnd + Text.Len() - Current->Doc.Text.Len();
			return FText::FromString(Text.Mid(Member->DeclarationOffset, End - Member->DeclarationOffset));
		})
	];
}

#undef LOCTEXT_NAMESPACE
