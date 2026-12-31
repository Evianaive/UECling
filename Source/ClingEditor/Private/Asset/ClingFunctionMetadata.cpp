#include "Asset/ClingFunctionMetadata.h"
#include "K2Node_FunctionEntry.h"

namespace ClingFunctionMetadata
{
namespace
{
bool Flag(const FClingFunctionMeta& Item)
{
	return Item.bFlag || Item.Value.Equals(TEXT("true"), ESearchCase::IgnoreCase);
}

bool KeyIs(const FString& Key, const TCHAR* Expected)
{
	return Key.Equals(Expected, ESearchCase::IgnoreCase);
}

bool IsKey(const FString& Key)
{
	if (Key.IsEmpty() || Key.Len() >= NAME_SIZE || FChar::IsDigit(Key[0])) return false;
	for (const TCHAR Ch : Key)
		if (Ch != '_' && !FChar::IsAlnum(Ch)) return false;
	return true;
}
}

bool IsInspectorKey(const FString& Key)
{
	return KeyIs(Key, TEXT("ToolTip")) || KeyIs(Key, TEXT("Keywords")) || KeyIs(Key, TEXT("CompactNodeTitle")) ||
		KeyIs(Key, TEXT("DeprecatedFunction")) || KeyIs(Key, TEXT("DeprecationMessage")) ||
		KeyIs(Key, TEXT("UnsafeDuringActorConstruction"));
}

bool Validate(const FClingMethodSignature& Method, FString& Error)
{
	auto Reject = [&](FString Why) { Error = MoveTemp(Why); return false; };
	if (Method.bExec && Method.bPure) return Reject(TEXT("An Exec function cannot be BlueprintPure."));
	if (Method.bCallInEditor && (Method.Parameters.Num() || Method.HasReturn()))
		return Reject(TEXT("CallInEditor requires a void function with no parameters."));
	if (Method.Category.Contains(TEXT("\n")) || Method.Category.Contains(TEXT("\r")))
		return Reject(TEXT("Choose a single-line Blueprint category."));

	// K2 reads these keys as promises about the call frame or lifetime.
	// A free-form entry must never opt a synchronous game-thread bridge into
	// a different calling convention, override a default, or enable worker use.
	static const TSet<FName> Reserved{
		TEXT("BlueprintThreadSafe"), TEXT("ThreadSafe"), TEXT("Latent"), TEXT("LatentInfo"),
		TEXT("CustomThunk"), TEXT("CustomStructureParam"), TEXT("ArrayParm"), TEXT("ArrayTypeDependentParams"),
		TEXT("MapParam"), TEXT("MapKeyParam"), TEXT("MapValueParam"), TEXT("SetParam"),
		TEXT("DeterminesOutputType"), TEXT("DynamicOutputParam"), TEXT("ExpandEnumAsExecs"), TEXT("ExpandBoolAsExecs"),
		TEXT("CommutativeAssociativeBinaryOperator"), TEXT("BlueprintAutocast"), TEXT("BlueprintInternalUseOnly"),
		TEXT("NativeMakeFunc"), TEXT("NativeBreakFunc"), TEXT("BlueprintCallable"), TEXT("BlueprintPure"),
		TEXT("Category"), TEXT("CallInEditor"), TEXT("Exec"), TEXT("BlueprintAuthorityOnly"), TEXT("BlueprintCosmetic")
	};
	// K2 also writes input defaults into this same namespace, even when
	// empty. Object and class pins are excluded by SetDefaultInputValueMetaData.
	const auto WritesInputMetadata = [](const FClingMethodParameter& P)
	{
		return !P.IsOutput() && !P.Type.EndsWith(TEXT("*")) && !P.Type.StartsWith(TEXT("TSubclassOf<"));
	};
	for (const auto& P : Method.Parameters)
	{
		TSet<FName> ParameterKeys;
		for (const auto& Item : P.Metadata)
		{
			if (!IsKey(Item.Key)) return Reject(TEXT("Invalid metadata key on ") + P.Name + TEXT(": ") + Item.Key);
			const FName ParameterKey(*Item.Key);
			if (ParameterKey.IsNone() || ParameterKeys.Contains(ParameterKey))
				return Reject(TEXT("Duplicate or reserved metadata key on ") + P.Name + TEXT(": ") + Item.Key);
			ParameterKeys.Add(ParameterKey);
			if (Reserved.Contains(ParameterKey) || Item.Key.StartsWith(TEXT("CPP_Default_")) ||
				ParameterKey == TEXT("ref") || ParameterKey == TEXT("const") || ParameterKey == TEXT("out") ||
				ParameterKey == TEXT("ReturnDisplayName"))
				return Reject(TEXT("Use the signature controls for ") + P.Name + TEXT(": ") + Item.Key);
			if ((ParameterKey == TEXT("DisplayName") || ParameterKey == TEXT("ToolTip")) &&
				(Item.bFlag || Item.Value.TrimStartAndEnd().IsEmpty()))
				return Reject(TEXT("Enter a value for ") + P.Name + TEXT(".") + Item.Key);
		}
		if (!WritesInputMetadata(P)) continue;
		const FName Key(*P.Name);
		if (Reserved.Contains(Key) || P.Name.StartsWith(TEXT("CPP_Default_")) || IsInspectorKey(P.Name) ||
			Key == TEXT("WorldContext") || Key == TEXT("AutoCreateRefTerm") || Key == TEXT("AdvancedDisplay") ||
			Key == TEXT("DefaultToSelf") || Key == TEXT("HidePin") || Key == TEXT("InternalUseParam") ||
			Key == TEXT("ReturnDisplayName"))
			return Reject(TEXT("Input pin name conflicts with UFunction metadata: ") + P.Name);
	}

	TSet<FName> Keys;
	for (const auto& Item : Method.Metadata)
	{
		if (!IsKey(Item.Key)) return Reject(TEXT("Invalid metadata key: ") + Item.Key);
		const FName Key(*Item.Key);
		if (Key.IsNone() || Keys.Contains(Key)) return Reject(TEXT("Duplicate or reserved metadata key: ") + Item.Key);
		Keys.Add(Key);
		// FKismetCompilerContext stores a Blueprint pin default directly under
		// its name and copies the custom map last. Never shadow that value.
		if (Method.Parameters.ContainsByPredicate([&](const auto& P)
			{ return WritesInputMetadata(P) && Item.Key.Equals(P.Name, ESearchCase::IgnoreCase); }))
			return Reject(TEXT("Metadata conflicts with an input pin default: ") + Item.Key);

		if (Reserved.Contains(Key) || Item.Key.StartsWith(TEXT("CPP_Default_")))
			return Reject(TEXT("This key is controlled by the signature or requires a different execution model: ") + Item.Key);
		if (Key == TEXT("DeprecatedFunction") || Key == TEXT("UnsafeDuringActorConstruction"))
		{
			if (!Flag(Item)) return Reject(TEXT("Use the bare flag or remove it: ") + Item.Key);
		}
		else if (IsInspectorKey(Item.Key) || Key == TEXT("DisplayName") || Key == TEXT("ReturnDisplayName"))
		{
			if (Item.bFlag || Item.Value.TrimStartAndEnd().IsEmpty()) return Reject(TEXT("Enter a value for ") + Item.Key);
			if (Key == TEXT("ReturnDisplayName") && !Method.HasReturn())
				return Reject(TEXT("ReturnDisplayName requires a return value."));
		}
		if (Key == TEXT("WorldContext") || Key == TEXT("DefaultToSelf") || Key == TEXT("HidePin") ||
			Key == TEXT("InternalUseParam") || Key == TEXT("AdvancedDisplay") || Key == TEXT("AutoCreateRefTerm"))
		{
			if (Key == TEXT("AdvancedDisplay") && !Item.Value.IsEmpty() && Item.Value.IsNumeric() &&
				FCString::Atoi(*Item.Value) >= 0 && Item.Value.Equals(LexToString(FCString::Atoi(*Item.Value)))) continue;
			TArray<FString> Names;
			Item.Value.ParseIntoArray(Names, TEXT(","), false);
			if (!Names.Num() || (Names.Num() > 1 && Key != TEXT("AdvancedDisplay") && Key != TEXT("AutoCreateRefTerm")))
				return Reject(TEXT("Expected a parameter name for ") + Item.Key);
			for (FString& Name : Names)
			{
				Name.TrimStartAndEndInline();
				const auto* P = Method.Parameters.FindByPredicate([&](const auto& Param) { return Param.Name == Name; });
				if (!P || ((Key == TEXT("WorldContext") || Key == TEXT("DefaultToSelf")) &&
						(!P->Type.EndsWith(TEXT("*")) || P->IsMutable())) ||
					(Key == TEXT("AutoCreateRefTerm") && P->Mode != EClingParameterMode::ConstReference))
					return Reject(TEXT("Incompatible or missing pin for ") + Item.Key + TEXT(": ") + Name);
			}
		}
	}
	const auto* Deprecated = Method.FindMeta(TEXT("DeprecatedFunction"));
	if (Method.FindMeta(TEXT("DeprecationMessage")) && !Deprecated)
		return Reject(TEXT("DeprecationMessage also needs DeprecatedFunction."));
	return true;
}

void Apply(UK2Node_FunctionEntry& Entry, const FClingMethodSignature& Method)
{
	Entry.ClearExtraFlags(FUNC_BlueprintPure | FUNC_Const | FUNC_Exec | FUNC_BlueprintAuthorityOnly | FUNC_BlueprintCosmetic);
	if (Method.bPure) Entry.AddExtraFlags(FUNC_BlueprintPure);
	if (Method.bConst) Entry.AddExtraFlags(FUNC_Const);
	if (Method.bExec) Entry.AddExtraFlags(FUNC_Exec);
	if (Method.bAuthorityOnly) Entry.AddExtraFlags(FUNC_BlueprintAuthorityOnly);
	if (Method.bCosmetic) Entry.AddExtraFlags(FUNC_BlueprintCosmetic);
	auto& Data = Entry.MetaData;
	Data = FKismetUserDeclaredFunctionMetadata();
	Data.Category = FText::FromString(Method.Category);
	Data.bCallInEditor = Method.bCallInEditor;
	for (const auto& Item : Method.Metadata)
	{
		const FName Key(*Item.Key);
		if (Key == TEXT("ToolTip")) Data.ToolTip = FText::FromString(Item.Value);
		else if (Key == TEXT("Keywords")) Data.Keywords = FText::FromString(Item.Value);
		else if (Key == TEXT("CompactNodeTitle")) Data.CompactNodeTitle = FText::FromString(Item.Value);
		else if (Key == TEXT("DeprecatedFunction")) Data.bIsDeprecated = true;
		else if (Key == TEXT("DeprecationMessage")) Data.DeprecationMessage = Item.Value;
		else if (Key == TEXT("UnsafeDuringActorConstruction")) Data.bIsUnsafeDuringActorConstruction = true;
		else Data.SetMetaData(Key, Item.bFlag ? FString(TEXT("true")) : FString(Item.Value));
	}
}

bool Read(const UK2Node_FunctionEntry& Entry, FClingMethodSignature& Method, FString& Error)
{
	const auto& Data = Entry.MetaData;
	if (Data.bThreadSafe)
	{
		Error = TEXT("Script Blueprint methods execute on the game thread. Turn off Thread Safe.");
		return false;
	}
	if (Entry.HasAnyExtraFlags(FUNC_Private | FUNC_Protected))
	{
		Error = TEXT("Script Blueprint functions are public. Use a C++ method for an internal helper.");
		return false;
	}
	Method.bConst = Entry.HasAnyExtraFlags(FUNC_Const);
	Method.bPure = Entry.HasAnyExtraFlags(FUNC_BlueprintPure);
	Method.bCallInEditor = Data.bCallInEditor;
	Method.bExec = Entry.HasAnyExtraFlags(FUNC_Exec);
	Method.bAuthorityOnly = Entry.HasAnyExtraFlags(FUNC_BlueprintAuthorityOnly);
	Method.bCosmetic = Entry.HasAnyExtraFlags(FUNC_BlueprintCosmetic);
	Method.Category = Data.Category.ToString();
	auto Update = [&](const TCHAR* Key, const FString& Value, bool bFlag = false)
	{
		const int32 I = Method.Metadata.IndexOfByPredicate([&](const auto& Item) { return KeyIs(Item.Key, Key); });
		if (Value.IsEmpty())
		{
			if (I != INDEX_NONE) Method.Metadata.RemoveAt(I);
		}
		else if (I == INDEX_NONE) Method.Metadata.Add({Key, bFlag ? FString() : Value, bFlag});
		else if (!bFlag) Method.Metadata[I].Value = Value;
	};
	Update(TEXT("ToolTip"), Data.ToolTip.ToString());
	Update(TEXT("Keywords"), Data.Keywords.ToString());
	Update(TEXT("CompactNodeTitle"), Data.CompactNodeTitle.ToString());
	Update(TEXT("DeprecatedFunction"), Data.bIsDeprecated ? TEXT("true") : TEXT(""), true);
	Update(TEXT("DeprecationMessage"), Data.bIsDeprecated ? Data.DeprecationMessage : FString());
	Update(TEXT("UnsafeDuringActorConstruction"), Data.bIsUnsafeDuringActorConstruction ? TEXT("true") : TEXT(""), true);
	return true;
}
}
