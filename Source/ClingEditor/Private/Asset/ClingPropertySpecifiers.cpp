#include "Asset/ClingPropertySpecifiers.h"

#include "Asset/ClingMethodDeclarationReader.h"
#include "Algo/Find.h"
#include "EdGraphSchema_K2.h"
#include "Engine/Blueprint.h"
#include "GameFramework/Actor.h"

namespace ClingPropertySpecifiers
{
// Mirror UhtPropertyMemberSpecifiers for flags that K2 can implement
// directly. Do not accept options requiring generated callbacks or net code.
using EGroup = FClingPropertySpecifiers::EGroup;
using FOption = FClingPropertySpecifiers::FOption;

static constexpr FOption Options[] = {
	{ TEXT("EditAnywhere"), CPF_Edit, EGroup::Edit },
	{ TEXT("EditDefaultsOnly"), CPF_Edit | CPF_DisableEditOnInstance, EGroup::Edit },
	{ TEXT("EditInstanceOnly"), CPF_Edit | CPF_DisableEditOnTemplate, EGroup::Edit },
	{ TEXT("VisibleAnywhere"), CPF_Edit | CPF_EditConst, EGroup::Edit },
	{ TEXT("VisibleDefaultsOnly"), CPF_Edit | CPF_EditConst | CPF_DisableEditOnInstance, EGroup::Edit },
	{ TEXT("VisibleInstanceOnly"), CPF_Edit | CPF_EditConst | CPF_DisableEditOnTemplate, EGroup::Edit },
	{ TEXT("BlueprintReadOnly"), CPF_BlueprintVisible | CPF_BlueprintReadOnly, EGroup::Blueprint },
	{ TEXT("BlueprintReadWrite"), CPF_BlueprintVisible, EGroup::Blueprint },
	{ TEXT("BlueprintAssignable"), CPF_BlueprintAssignable },
	{ TEXT("BlueprintCallable"), CPF_BlueprintCallable },
	{ TEXT("BlueprintAuthorityOnly"), CPF_BlueprintAuthorityOnly },
	{ TEXT("SimpleDisplay"), CPF_SimpleDisplay, EGroup::Display },
	{ TEXT("AdvancedDisplay"), CPF_AdvancedDisplay, EGroup::Display },
	{ TEXT("EditFixedSize"), CPF_EditFixedSize },
	{ TEXT("NoClear"), CPF_NoClear },
	{ TEXT("Interp"), CPF_Edit | CPF_BlueprintVisible | CPF_Interp },
	{ TEXT("Transient"), CPF_Transient },
	{ TEXT("DuplicateTransient"), CPF_DuplicateTransient },
	{ TEXT("NonPIEDuplicateTransient"), CPF_NonPIEDuplicateTransient },
	{ TEXT("TextExportTransient"), CPF_TextExportTransient },
	{ TEXT("NonTransactional"), CPF_NonTransactional },
	{ TEXT("SaveGame"), CPF_SaveGame },
	{ TEXT("SkipSerialization"), CPF_SkipSerialization },
	{ TEXT("AssetRegistrySearchable"), CPF_AssetRegistrySearchable },
};

static constexpr uint64 ManagedFlags()
{
	uint64 Mask = 0;
	for (const FOption& Option : Options) Mask |= Option.Flags;
	return Mask;
}

static FString DefaultLabel(const FBPVariableDescription& Variable)
{
	return FName::NameToDisplayString(Variable.VarName.ToString(), Variable.VarType.PinCategory == UEdGraphSchema_K2::PC_Boolean);
}
}

TConstArrayView<FClingPropertySpecifiers::FOption> FClingPropertySpecifiers::SupportedOptions()
{
	return ClingPropertySpecifiers::Options;
}

bool FClingPropertySpecifiers::Read(FClingMethodDeclarationReader& Reader, EOwner Owner, TArray<FOptionSpan>* Spans)
{
	using namespace ClingPropertySpecifiers;
	// UhtSpecifierParser uses a list of options and a separate key/value
	// list for meta. In particular, a comma in a quoted value is not a separator.
	auto ReadList = [&](auto ReadItem, bool bNested = false)
	{
		if (!Reader.Expect(TEXT("("))) return false;
		if (Reader.Accept(TEXT(")"))) return true;
		do
		{
			const FString Key = Reader.Identifier();
			const int32 Begin = Reader.At - Key.Len();
			if (Key.IsEmpty() || FChar::IsDigit(Key[0]) || Key.Len() >= NAME_SIZE || FName(*Key).IsNone())
				return Reader.Fail(TEXT("Expected a UPROPERTY specifier or metadata name."));
			if (!ReadItem(Key)) return false;
			if (Spans) Spans->Add({FName(*Key), Begin, Reader.At, bNested});
		} while (Reader.Accept(TEXT(",")));
		return Reader.Expect(TEXT(")"));
	};

	auto ReadMetadata = [&](const FString& Key, bool bValueRequired)
	{
		const FName Name(*Key);
		if (Name == FClingCppClass::DelegateTypeKey || Name == FClingScriptDelegate::SignatureKey)
			return Reader.Fail(TEXT("Reserved Script Blueprint metadata: ") + Key);
		if (Metadata.Contains(Name)) return Reader.Fail(TEXT("Duplicate UPROPERTY metadata: ") + Key);
		if (Name == TEXT("BlueprintGetter") || Name == TEXT("BlueprintSetter") || Name == TEXT("FieldNotify"))
			return Reader.Fail(TEXT("UPROPERTY requires generated accessors or notifications for ") + Key + TEXT("."));
		FString Value;
		const int32 KeyEnd = Reader.At;
		if (Reader.Accept(TEXT("=")))
		{
			Reader.Skip();
			const bool bQuoted = Reader.Peek() == '"';
			if (!Reader.ReadValue(Value)) return false;
			// UHT preserves quoted strings and canonicalizes bare booleans.
			if (!bQuoted && (Value.Equals(TEXT("true"), ESearchCase::IgnoreCase) ||
				Value.Equals(TEXT("false"), ESearchCase::IgnoreCase))) Value.ToUpperInline();
		}
		else if (bValueRequired) return Reader.Fail(TEXT("Expected '=' and a value for UPROPERTY ") + Key + TEXT("."));
		else Reader.At = KeyEnd; // A trailing comment does not belong to a metadata flag.
		if ((Name == TEXT("Category") || Name == TEXT("DisplayName")) &&
			(Value.TrimStartAndEnd().IsEmpty() || Value.Contains(TEXT("\n")) || Value.Contains(TEXT("\r"))))
			return Reader.Fail(TEXT("Expected a non-empty single line for UPROPERTY ") + Key + TEXT("."));
		Metadata.Add(Name, MoveTemp(Value));
		return true;
	};

	TSet<FName> Seen;
	TMap<EGroup, FString> Selected;
	return ReadList([&](const FString& Key)
	{
		const FName Name(*Key);
		if (Name == TEXT("meta"))
			return Reader.Expect(TEXT("=")) && ReadList([&](const FString& Item) { return ReadMetadata(Item, false); }, true);
		if (Name == TEXT("Category") || Name == TEXT("DisplayName")) return ReadMetadata(Key, true);
		if (Seen.Contains(Name)) return Reader.Fail(TEXT("Duplicate UPROPERTY specifier: ") + Key);
		Seen.Add(Name);
		const FOption* Option = Algo::FindByPredicate(Options, [&](const FOption& Item)
		{
			return Key.Equals(Item.Name, ESearchCase::IgnoreCase);
		});
		if (!Option) return Reader.Fail(TEXT("Unsupported UPROPERTY specifier: ") + Key + TEXT("."));
		if (Option->Group != EGroup::None)
		{
			if (const FString* Earlier = Selected.Find(Option->Group))
				return Reader.Fail(TEXT("Conflicting UPROPERTY specifiers: ") + *Earlier + TEXT(" and ") + Key + TEXT("."));
			Selected.Add(Option->Group, Key);
		}
		if (Owner == EOwner::ScriptStruct &&
			(Option->Flags & (DelegateFlags | CPF_DuplicateTransient | CPF_TextExportTransient | CPF_NonPIEDuplicateTransient)))
			return Reader.Fail(TEXT("UPROPERTY specifier ") + Key + TEXT(" is only allowed on class members."));
		const int32 End = Reader.At;
		Reader.Skip();
		if (Reader.Peek() == '=') return Reader.Fail(TEXT("UPROPERTY specifier ") + Key + TEXT(" takes no value."));
		Reader.At = End;
		Flags |= Option->Flags;
		return true;
	});
}

bool FClingPropertySpecifiers::ReadInitializer(FClingMethodDeclarationReader& Reader, bool& bPresent, int32& Begin, int32& End)
{
	// UhtPropertyParser::PropertyParsed accepts both '=' and '{'. Keep the
	// punctuation and comments outside the range replaced by the value widget.
	Begin = End = Reader.At;
	const bool bEquals = Reader.Accept(TEXT("="));
	const bool bBraces = Reader.Accept(TEXT("{"));
	bPresent = bEquals || bBraces;
	if (!bPresent) return true;
	Reader.Skip();
	Begin = Reader.At;
	if (!Reader.ScanUntil(bBraces ? '}' : ';', &End)) return false;
	if (bBraces) return Reader.Expect(TEXT("}"));
	return End != Begin || Reader.Fail(TEXT("Expected an initializer after '='."));
}

bool FClingPropertySpecifiers::MayRemoveMetadata(const FBPVariableDescription& Variable, const FString& AcceptedText) const
{
	// A body-only edit normally needs no second parse of the old document
	// (which can resolve imports). Only a candidate removal needs proof of
	// ownership. An occurrence in a comment can cost a parse, never a deletion.
	if (!Metadata.Contains(TEXT("Category")) && !Variable.Category.EqualTo(UEdGraphSchema_K2::VR_DefaultCategory)) return true;
	if (!Metadata.Contains(TEXT("DisplayName")) && !Variable.FriendlyName.Equals(
		ClingPropertySpecifiers::DefaultLabel(Variable), ESearchCase::CaseSensitive)) return true;
	for (const auto& Entry : Variable.MetaDataArray)
	{
		if (!Metadata.Contains(Entry.DataKey) && AcceptedText.Contains(Entry.DataKey.ToString())) return true;
	}
	return false;
}

bool FClingPropertySpecifiers::ApplyTo(FBPVariableDescription& Variable, const FClingPropertySpecifiers* Previous) const
{
	uint64 NewFlags = (Variable.PropertyFlags & ~ClingPropertySpecifiers::ManagedFlags()) | Flags;
	// Preserve PostSetupObjectPinType's restriction on level Actor references.
	if (Variable.VarType.PinCategory == UEdGraphSchema_K2::PC_Object)
	{
		const auto* Class = Cast<UClass>(Variable.VarType.PinSubCategoryObject.Get());
		if (Class && Class->IsChildOf<AActor>()) NewFlags |= CPF_DisableEditOnTemplate;
	}
	bool bChanged = NewFlags != Variable.PropertyFlags;
	Variable.PropertyFlags = NewFlags;

	// KismetCompiler uses dedicated fields for these two, then applies
	// MetaDataArray to the generated property. Do not leave stale overrides.
	const FName Category(TEXT("Category")), DisplayName(TEXT("DisplayName"));
	if (Metadata.Contains(Category) || (Previous && Previous->Metadata.Contains(Category)))
	{
		const FString* Value = Metadata.Find(Category);
		const FText Target = Value ? FText::FromString(*Value) : UEdGraphSchema_K2::VR_DefaultCategory;
		if (!Variable.Category.ToString().Equals(Target.ToString(), ESearchCase::CaseSensitive))
		{
			Variable.Category = Target;
			bChanged = true;
		}
	}
	if (Metadata.Contains(DisplayName) || (Previous && Previous->Metadata.Contains(DisplayName)))
	{
		const FString* Value = Metadata.Find(DisplayName);
		const FString Target = Value ? *Value : ClingPropertySpecifiers::DefaultLabel(Variable);
		if (!Variable.FriendlyName.Equals(Target, ESearchCase::CaseSensitive))
		{
			Variable.FriendlyName = Target;
			bChanged = true;
		}
	}
	if (Previous)
	{
		for (const auto& Pair : Previous->Metadata)
		{
			if (!Metadata.Contains(Pair.Key) && Variable.HasMetaData(Pair.Key))
			{
				Variable.RemoveMetaData(Pair.Key);
				bChanged = true;
			}
		}
	}
	for (const auto& Pair : Metadata)
	{
		const FString* Filter = ResolvedClassFilters.Find(Pair.Key);
		const FString& Value = Filter ? *Filter : Pair.Value;
		if (Pair.Key == Category || Pair.Key == DisplayName)
		{
			if (Variable.HasMetaData(Pair.Key))
			{
				Variable.RemoveMetaData(Pair.Key);
				bChanged = true;
			}
		}
		else if (!Variable.HasMetaData(Pair.Key) || !Variable.GetMetaData(Pair.Key).Equals(Value, ESearchCase::CaseSensitive))
		{
			Variable.SetMetaData(Pair.Key, Value);
			bChanged = true;
		}
	}
	return bChanged;
}
