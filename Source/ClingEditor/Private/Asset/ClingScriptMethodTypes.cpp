#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/ClingScriptDefaults.h"
#include "ClingMethodSignature.h"
#include "ClingScriptBlueprint.h"
#include "CppHighLight/ClingScriptKeywords.h"
#include "EdGraphSchema_K2.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/Kismet2NameValidators.h"
#include "UObject/UObjectGlobals.h"

namespace ClingScriptMethodEditor
{
namespace MethodTypes
{
using K2 = UEdGraphSchema_K2;

// Don't load arbitrary modules, accept an ambiguous short name, or treat a
// Blueprint-generated struct as if it had a native C++ representation.
template <typename T, typename Predicate>
static T* UniqueNative(const FString& Name, Predicate Matches)
{
	if (Name.IsEmpty() || Name.Len() >= NAME_SIZE) return nullptr;
	TArray<UObject*> Candidates;
	StaticFindAllObjectsFastSafe(Candidates, T::StaticClass(), FName(*Name));
	T* Result = nullptr;
	for (UObject* Candidate : Candidates)
	{
		T* Object = Cast<T>(Candidate);
		if (!IsValid(Object) || !Object->GetPackage()->HasAnyPackageFlags(PKG_CompiledIn) || !Matches(Object)) continue;
		if (Result) return nullptr;
		Result = Object;
	}
	return Result;
}

static bool Unwrap(const FString& Type, const TCHAR* Prefix, FString& Inner)
{
	if (!Type.StartsWith(Prefix, ESearchCase::CaseSensitive) || !Type.EndsWith(TEXT(">"))) return false;
	Inner = Type.Mid(FCString::Strlen(Prefix), Type.Len() - FCString::Strlen(Prefix) - 1);
	return !Inner.IsEmpty();
}

static bool Scalar(const FString& Type, FEdGraphPinType& Pin, const TMap<FString, FString>* VisibleClasses,
	TMap<FString, FString>* UsedClasses)
{
	if (MakePin(Type, Pin)) return true;
	if (Type == TEXT("uint8")) Pin.PinCategory = K2::PC_Byte;
	else if (Type == TEXT("int64")) Pin.PinCategory = K2::PC_Int64;
	else if (Type == TEXT("FText")) Pin.PinCategory = K2::PC_Text;
	else if (Type.StartsWith(TEXT("F"), ESearchCase::CaseSensitive))
	{
		auto* Struct = UniqueNative<UScriptStruct>(Type.Mid(1), [&](UScriptStruct* S)
		{
			return S->GetCppStructOps() && S->GetStructCPPName() == Type && K2::IsAllowableBlueprintVariableType(S);
		});
		if (!Struct) return false;
		Pin.PinCategory = K2::PC_Struct;
		Pin.PinSubCategoryObject = Struct;
	}
	else if (Type.StartsWith(TEXT("E"), ESearchCase::CaseSensitive))
	{
		auto* Enum = UniqueNative<UEnum>(Type, [&](UEnum* E)
		{
			return E->GetCppForm() == UEnum::ECppForm::EnumClass && E->GetUnderlyingType() == UEnum::EUnderlyingType::uint8 &&
				E->CppType == Type && K2::IsAllowableBlueprintVariableType(E);
		});
		if (!Enum) return false;
		Pin.PinCategory = K2::PC_Byte;
		Pin.PinSubCategoryObject = Enum;
	}
	else
	{
		FString ClassName;
		if (Unwrap(Type, TEXT("TSubclassOf<"), ClassName)) Pin.PinCategory = K2::PC_Class;
		else if (Unwrap(Type, TEXT("TSoftObjectPtr<"), ClassName)) Pin.PinCategory = K2::PC_SoftObject;
		else if (Unwrap(Type, TEXT("TSoftClassPtr<"), ClassName)) Pin.PinCategory = K2::PC_SoftClass;
		else if (Type.EndsWith(TEXT("*")))
		{
			Pin.PinCategory = K2::PC_Object;
			ClassName = Type.LeftChop(1);
		}
		else return false;
		// A class reference stores a UClass, not an instance of the peer. Use
		// the exact logical import already resolved by the declaration reader.
		// Never guess a *_C name or silently widen the constraint to its base.
		if (Pin.PinCategory == K2::PC_Class && VisibleClasses)
		{
			if (const FString* Path = VisibleClasses->Find(ClassName))
			{
				const auto* Asset = FindObject<UClingScriptBlueprint>(nullptr, **Path);
				UClass* Class = IsValid(Asset) ? Asset->GeneratedClass.Get() : nullptr;
				if (!IsValid(Class) || !Asset->bNativeMethod || !Asset->ParentClass || Class->ClassGeneratedBy != Asset ||
					!ClassName.Equals(FString(Asset->ParentClass->GetPrefixCPP()) + Asset->GetName(), ESearchCase::CaseSensitive) ||
					Asset->ConflictsWithNativeClassName() || !K2::IsAllowableBlueprintVariableType(Class, true)) return false;
				Pin.PinSubCategoryObject = Class;
				Pin.bIsUObjectWrapper = true;
				if (UsedClasses) UsedClasses->Add(ClassName, *Path);
				return true;
			}
		}
		UClass* Class = UniqueNative<UClass>(ClassName.Mid(1), [&](UClass* C)
		{
			return C->HasAnyClassFlags(CLASS_Native) && !C->HasAnyClassFlags(CLASS_Interface | CLASS_NewerVersionExists) &&
				FString(C->GetPrefixCPP()) + C->GetName() == ClassName && K2::IsAllowableBlueprintVariableType(C);
		});
		if (!Class || Class == UClass::StaticClass()) return false;
		Pin.PinSubCategoryObject = Class;
		Pin.bIsUObjectWrapper = Pin.PinCategory != K2::PC_Object;
	}
	return true;
}
}

UDelegateFunction* FindNativeGetter(const FString& Type, const UClass* Scope)
{
	// Resolve inherited nested types within their declaring class. A global
	// short-name match could silently bind a different module's getter.
	FString OwnerName, ShortName;
	if (!Type.Split(TEXT("::"), &OwnerName, &ShortName))
	{
		if (!Scope) return nullptr;
		ShortName = Type;
	}
	if (!ShortName.StartsWith(TEXT("F"), ESearchCase::CaseSensitive) || ShortName.Contains(TEXT("<"))) return nullptr;
	const FString Name = ShortName.Mid(1) + HEADER_GENERATED_DELEGATE_SIGNATURE_SUFFIX;
	return MethodTypes::UniqueNative<UDelegateFunction>(Name, [&](const UDelegateFunction* Function)
	{
		const auto* Owner = Cast<UClass>(Function->GetOuter());
		return Owner && Owner->HasAnyClassFlags(CLASS_Native) && !Owner->HasAnyClassFlags(CLASS_NewerVersionExists) &&
			(OwnerName.IsEmpty() ? Scope && Scope->IsChildOf(Owner) :
				OwnerName.Equals(FString(Owner->GetPrefixCPP()) + Owner->GetName(), ESearchCase::CaseSensitive)) &&
			Function->GetName().Equals(Name, ESearchCase::CaseSensitive) &&
			Function->HasAnyFunctionFlags(FUNC_Delegate) && !Function->HasAnyFunctionFlags(FUNC_MulticastDelegate) &&
			Function->NumParms == 1 && Function->GetReturnProperty();
	});
}

UDelegateFunction* FindNativeMulticast(const FString& Type)
{
	if (!Type.StartsWith(TEXT("F"), ESearchCase::CaseSensitive)) return nullptr;
	const FString Signature = Type.Mid(1) + HEADER_GENERATED_DELEGATE_SIGNATURE_SUFFIX;
	return MethodTypes::UniqueNative<UDelegateFunction>(Signature, [&](const UDelegateFunction* Function)
	{
		return Function->GetName().Equals(Signature, ESearchCase::CaseSensitive) &&
			Function->HasAllFunctionFlags(FUNC_Delegate | FUNC_MulticastDelegate) && !Function->IsA<USparseDelegateFunction>();
	});
}

bool MakeMethodPin(const FString& Type, FEdGraphPinType& Pin, FString& Reason,
	const TMap<FString, FString>* VisibleClasses, TMap<FString, FString>* UsedClasses)
{
	using namespace MethodTypes;
	Pin = {};
	FString Inner;
	EPinContainerType Container = EPinContainerType::None;
	if (Unwrap(Type, TEXT("TArray<"), Inner)) Container = EPinContainerType::Array;
	else if (Unwrap(Type, TEXT("TSet<"), Inner)) Container = EPinContainerType::Set;
	else if (Unwrap(Type, TEXT("TMap<"), Inner)) Container = EPinContainerType::Map;
	else Inner = Type;

	FString Key = Inner, Value;
	if (Container == EPinContainerType::Map && !Inner.Split(TEXT(", "), &Key, &Value))
	{
		Reason = TEXT("TMap requires a key and a value type.");
		return false;
	}
	if (Container != EPinContainerType::None)
	{
		// K2 containers may hold unresolved UObject handles. A raw pointer
		// element would bypass UE's resolve and GC write barriers.
		auto Element = [&](FString& Spelling)
		{
			FString Class;
			if (Unwrap(Spelling, TEXT("TObjectPtr<"), Class))
			{
				Spelling = Class + TEXT("*");
				return true;
			}
			if (!Spelling.Contains(TEXT("*"))) return true;
			Reason = TEXT("Use TObjectPtr<T> for object elements, e.g. TArray<TObjectPtr<AActor>>.");
			return false;
		};
		if (!Element(Key) || !Element(Value)) return false;
	}
	FEdGraphPinType ValuePin;
	if (!Scalar(Key, Pin, VisibleClasses, UsedClasses) ||
		(Container == EPinContainerType::Map && !Scalar(Value, ValuePin, VisibleClasses, UsedClasses)))
	{
		if (VisibleClasses && Type.Contains(TEXT("TSubclassOf<"), ESearchCase::CaseSensitive))
		{
			Reason = TEXT("Cannot resolve class constraint in '") + Type + TEXT("'. Use a native Blueprint type or include the published ")
				TEXT("Script Blueprint (e.g. #include \"ScriptBlueprint/Game/BP_Item.h\" for UBP_Item). Use its U/A prefix without _C.");
			return false;
		}
		Reason = TEXT("No unique, loaded native Blueprint type for '") + Type +
			TEXT("'. Use a reflected UE type, a UObject pointer or a single-level TArray, TSet or TMap.");
		return false;
	}
	if ((Container == EPinContainerType::Set || Container == EPinContainerType::Map) && !FBlueprintEditorUtils::HasGetTypeHash(Pin))
	{
		Reason = TEXT("Blueprint sets and maps require a hashable key: ") + Key;
		return false;
	}
	Pin.ContainerType = Container;
	if (Container == EPinContainerType::Map) Pin.PinValueType = FEdGraphTerminalType::FromPinType(ValuePin);
	return true;
}

bool IsParameterName(const FString& Name)
{
	if (Name.IsEmpty() || Name.Len() >= FKismetNameValidator::GetMaximumNameLength() || !FChar::IsAlpha(Name[0]) ||
		Name.Contains(TEXT("__")) || ClingScriptSyntax::IsKeyword(Name)) return false;
	for (TCHAR C : Name) if (C > 127 || (!FChar::IsAlnum(C) && C != '_')) return false;
	const FName Key(*Name);
	return !Key.IsNone() && Key != UEdGraphSchema_K2::PN_Execute && Key != UEdGraphSchema_K2::PN_Then &&
		Key != UEdGraphSchema_K2::PN_Self && Key != UEdGraphSchema_K2::PN_ReturnValue && Key != TEXT("Super") &&
		Key != TEXT("StaticClass") && Key != TEXT("ClingArguments") && Key != TEXT("ClingResult");
}

// Only accept literals with an unambiguous K2 representation. Keep the user's
// C++ literal for direct calls and the equivalent pin value for graph calls.
bool SetMethodDefault(FClingMethodParameter& Param)
{
	const FString& Type = Param.Type;
	const FString& Literal = Param.Default;
	if (Param.IsMutable()) return false;
	if ((Type.EndsWith(TEXT("*")) || Type.StartsWith(TEXT("TSubclassOf<"))) && Literal == TEXT("nullptr"))
	{
		Param.PinDefault = TEXT("None");
		return true;
	}
	if (Type == TEXT("int64") || Type == TEXT("uint8"))
	{
		int64 Value = 0;
		if (!LexTryParseString(Value, *Literal) || LexToString(Value) != Literal ||
			(Type == TEXT("uint8") && (Value < 0 || Value > 255))) return false;
		Param.PinDefault = Literal;
		return true;
	}
	if (Type.StartsWith(TEXT("E")) && Literal.StartsWith(Type + TEXT("::"), ESearchCase::CaseSensitive))
	{
		FEdGraphPinType Pin;
		FString Reason;
		if (!MakeMethodPin(Type, Pin, Reason)) return false;
		const UEnum* Enum = Cast<UEnum>(Pin.PinSubCategoryObject.Get());
		const int32 Index = Enum ? Enum->GetIndexByNameString(Literal, EGetByNameFlags::CaseSensitive) : INDEX_NONE;
		if (Index == INDEX_NONE || Enum->HasMetaData(TEXT("Hidden"), Index)) return false;
		Param.PinDefault = Enum->GetNameStringByIndex(Index);
		return true;
	}
	FClingScriptDefault Parsed;
	if (!Parsed.Parse(Type, Literal)) return false;
	if (Type == TEXT("FString") || Type == TEXT("FName")) Param.PinDefault = Parsed.String;
	else if (Type == TEXT("FText"))
	{
		Param.PinDefault.Reset(); // WriteToBuffer appends, even when recreating an existing input.
		FTextStringHelper::WriteToBuffer(Param.PinDefault, FText::AsCultureInvariant(Parsed.String));
	}
	else if (Type == TEXT("FVector2D"))
	{
		Param.PinDefault = FString::Printf(TEXT("(X=%.17g,Y=%.17g)"), Parsed.Number[0], Parsed.Number[1]);
	}
	else if (Type == TEXT("FColor"))
	{
		Param.PinDefault = FString::Printf(TEXT("(R=%d,G=%d,B=%d,A=%d)"), int32(Parsed.Number[0]), int32(Parsed.Number[1]),
			int32(Parsed.Number[2]), int32(Parsed.Number[3]));
	}
	else if (Type == TEXT("FVector") || Type == TEXT("FRotator"))
	{
		Param.PinDefault = FString::Printf(TEXT("%.17g,%.17g,%.17g"), Parsed.Number[0], Parsed.Number[1], Parsed.Number[2]);
	}
	else if (Type == TEXT("FLinearColor"))
	{
		Param.PinDefault = FString::Printf(TEXT("(R=%.9g,G=%.9g,B=%.9g,A=%.9g)"),
			Parsed.Number[0], Parsed.Number[1], Parsed.Number[2], Parsed.Number[3]);
	}
	else Param.PinDefault = Parsed.Literal(Type);
	return true;
}
}
