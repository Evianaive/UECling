#include "ClingScriptBlueprint.h"
#include "ClingCompileTrace.h"
#include "Algo/AllOf.h"
#include "ClingMethodBuild.h"
#include "ClingBlueprintFunctionLibrary.h"
#include "ClingInterpreterSession.h"
#include "ClingScriptArtifact.h"
#include "HAL/IConsoleManager.h"
#include "Misc/CommandLine.h"
#include "UObject/UnrealType.h"
#include "UObject/StructOnScope.h"

#if WITH_EDITOR
namespace ClingScriptMethod
{
// Both the bindings and live Blueprint properties are game-thread only. This
// includes re-entrant editor operations from a callback into script code.
static int32 DispatchDepth = 0;
static uint64 NextGeneration = 0;
static int32 UseSlots = 1;
static FAutoConsoleVariableRef SlotSwitch(TEXT("UECling.SBP.UseSlots"), UseSlots,
	TEXT("Dispatch eligible Script Blueprint self and peer calls through versioned method slots."));
#if WITH_DEV_AUTOMATION_TESTS
static FClingSlotCounters* Counters = nullptr;
#define CLING_SLOT_COUNT(Field) do { if (ClingScriptMethod::Counters) ++ClingScriptMethod::Counters->Field; } while (false)
#else
#define CLING_SLOT_COUNT(Field) do {} while (false)
#endif
// ProcessEvent cannot return a bridge failure. Scope it to the synchronous call.
static FString* FrameError = nullptr;

// Derive the identity from the reflected type, never from a byte count alone.
// int32 and float, for example, must not be interchangeable.
static FString ClassName(const UClass* Class)
{
	if (Class)
	{
		const auto* Asset = Cast<UClingScriptBlueprint>(Class->ClassGeneratedBy);
		if (Asset && Asset->bNativeMethod && Asset->ParentClass && Asset->GeneratedClass == Class)
			return FString(Asset->ParentClass->GetPrefixCPP()) + Asset->GetName();
	}
	if (!Class || !Class->HasAnyClassFlags(CLASS_Native) || Class->HasAnyClassFlags(CLASS_NewerVersionExists)) return {};
	return FString(Class->GetPrefixCPP()) + Class->GetName();
}

static FString TypeOf(const FProperty* P, const FClingMethodBinding* Binding, bool bStored = false,
	const FClingMethodSignature* Signature = nullptr)
{
	if (!P || P->ArrayDim != 1) return {};
	FString Type;
	if (CastField<FIntProperty>(P)) Type = TEXT("int32");
	else if (CastField<FInt64Property>(P)) Type = TEXT("int64");
	else if (CastField<FFloatProperty>(P)) Type = TEXT("float");
	else if (CastField<FDoubleProperty>(P)) Type = TEXT("double");
	else if (const auto* Getter = CastField<FDelegateProperty>(P))
	{
		const UFunction* Sig = Getter->SignatureFunction;
		const UClass* Owner = Sig ? Cast<UClass>(Sig->GetOuter()) : nullptr;
		FString Name = Sig ? Sig->GetName() : FString();
		if (bStored && Owner && Owner->HasAnyClassFlags(CLASS_Native) && !Owner->HasAnyClassFlags(CLASS_NewerVersionExists) &&
			Sig->HasAnyFunctionFlags(FUNC_Delegate) && !Sig->HasAnyFunctionFlags(FUNC_MulticastDelegate) &&
			Sig->NumParms == 1 && Sig->GetReturnProperty() &&
			Name.RemoveFromEnd(HEADER_GENERATED_DELEGATE_SIGNATURE_SUFFIX, ESearchCase::CaseSensitive))
			Type = ClassName(Owner) + TEXT("::F") + Name;
	}
	else if (const auto* Dispatcher = CastField<FMulticastInlineDelegateProperty>(P))
	{
		if (bStored && Dispatcher->SignatureFunction)
			Type = P->GetMetaData(FClingCppClass::DelegateTypeKey);
	}
	else if (CastField<FStrProperty>(P)) Type = TEXT("FString");
	else if (CastField<FNameProperty>(P)) Type = TEXT("FName");
	else if (CastField<FTextProperty>(P)) Type = TEXT("FText");
	else if (const auto* Bool = CastField<FBoolProperty>(P))
	{
		if (Bool->IsNativeBool()) Type = TEXT("bool");
	}
	else if (const auto* Byte = CastField<FByteProperty>(P))
	{
		Type = Byte->Enum ? Byte->Enum->CppType : TEXT("uint8");
	}
	else if (const auto* Enum = CastField<FEnumProperty>(P))
	{
		if (Enum->GetEnum() && Enum->GetUnderlyingProperty()->IsA<FByteProperty>()) Type = Enum->GetEnum()->CppType;
	}
	else if (const auto* Struct = CastField<FStructProperty>(P))
	{
		if (Struct->Struct && Struct->Struct->GetCppStructOps()) Type = Struct->Struct->GetStructCPPName();
	}
	else if (const auto* Class = CastField<FClassProperty>(P))
	{
		const FString Name = ClassName(Class->MetaClass);
		if (Signature && Class->MetaClass && !Class->MetaClass->HasAnyClassFlags(CLASS_Native))
		{
			// Equal C++ spellings and layout are insufficient for two SBPs from
			// different packages. Check the exact constraint, including map values.
			const FString* Path = Signature->ScriptClassPaths.Find(Name);
			if (!Path || !Class->MetaClass->ClassGeneratedBy || *Path != Class->MetaClass->ClassGeneratedBy->GetPathName()) return {};
		}
		Type = TEXT("TSubclassOf<") + Name + TEXT(">");
	}
	else if (const auto* SoftClass = CastField<FSoftClassProperty>(P))
		Type = TEXT("TSoftClassPtr<") + ClassName(SoftClass->MetaClass) + TEXT(">");
	else if (const auto* SoftObject = CastField<FSoftObjectProperty>(P))
		Type = TEXT("TSoftObjectPtr<") + ClassName(SoftObject->PropertyClass) + TEXT(">");
	else if (const auto* Object = CastField<FObjectProperty>(P))
		Type = bStored ? TEXT("TObjectPtr<") + ClassName(Object->PropertyClass) + TEXT(">") : ClassName(Object->PropertyClass) + TEXT("*");
	else if (const auto* Array = CastField<FArrayProperty>(P))
		Type = TEXT("TArray<") + TypeOf(Array->Inner, Binding, true, Signature) + TEXT(">");
	else if (const auto* Set = CastField<FSetProperty>(P))
		Type = TEXT("TSet<") + TypeOf(Set->ElementProp, Binding, true, Signature) + TEXT(">");
	else if (const auto* Map = CastField<FMapProperty>(P))
		Type = TEXT("TMap<") + TypeOf(Map->KeyProp, Binding, true, Signature) + TEXT(", ") +
			TypeOf(Map->ValueProp, Binding, true, Signature) + TEXT(">");

	if (!Binding) return Type;
	const FIntPoint* Layout = Binding->Layouts.Find(Type);
	if (!Layout || Layout->X != P->GetSize() || Layout->Y != P->GetMinAlignment()) return {};
	return Type;
}

static FString NativeField(const FProperty* P, const FClingMethodBinding* Binding = nullptr)
{
	// These are C++ fields in a checked script layout. BlueprintReadOnly and
	// BlueprintVisible govern graph access, not access from native methods.
	return TypeOf(P, Binding, true);
}

static void CollectType(const FString& Type, TArray<FString>& Types)
{
	if (Type == TEXT("void") || Types.Contains(Type)) return;
	Types.Add(Type);
	if (Type.StartsWith(TEXT("TArray<")) || Type.StartsWith(TEXT("TSet<")) || Type.StartsWith(TEXT("TMap<")))
	{
		const int32 Start = Type.Find(TEXT("<")) + 1;
		const FString Inner = Type.Mid(Start, Type.Len() - Start - 1);
		FString Key, Value;
		if (Inner.Split(TEXT(", "), &Key, &Value))
		{
			CollectType(Key, Types);
			CollectType(Value, Types);
		}
		else CollectType(Inner, Types);
	}
}

// UE 5.9's Kismet compiler uses IntCastChecked<int16> for ParmsSize.
// Preflight the actual aligned storage before asking K2 to build a graph.
static bool FitsBlueprintFrame(const FClingMethodBinding& Binding, const FClingMethodSignature& Method, FString& Error)
{
	uint64 Size = 0;
	auto Add = [&](const FString& Type)
	{
		const FIntPoint* Shape = Binding.Layouts.Find(Type);
		if (!Shape || Shape->X <= 0 || Shape->Y <= 0 || !FMath::IsPowerOfTwo(Shape->Y)) return false;
		Size = Align(Size, uint64(Shape->Y)) + uint64(Shape->X);
		return Size <= MAX_int16;
	};
	for (bool bOutput : {false, true})
	{
		for (const auto& Param : Method.Parameters)
		{
			if (Param.IsOutput() == bOutput && !Add(Param.Type))
			{
				Error = TEXT("Blueprint parameter storage exceeds the K2 limit at ") + Method.Name + TEXT(".") + Param.Name;
				return false;
			}
		}
	}
	if (Method.HasReturn() && !Add(Method.Type))
	{
		Error = TEXT("Blueprint result exceeds the K2 parameter storage limit for ") + Method.Name;
		return false;
	}
	return true;
}

static bool CheckFunction(const FClingMethodBinding& Binding, const FClingMethodSignature& Method,
	UFunction* Function, FString& Error)
{
	if (!Function || !Function->HasAnyFunctionFlags(FUNC_BlueprintCallable) ||
		Function->HasAnyFunctionFlags(FUNC_BlueprintPure) != Method.bPure ||
		Function->HasAnyFunctionFlags(FUNC_Const) != Method.bConst ||
		Function->NumParms != Method.Parameters.Num() + (Method.HasReturn() ? 1 : 0))
	{
		Error = TEXT("Missing or incompatible Blueprint signature for ") + Method.Name;
		return false;
	}
	auto Check = [&](FName Name, const FString& Type, bool bOutput, bool bReturn, bool bMutable)
	{
		FProperty* P = FindFProperty<FProperty>(Function, Name);
		const bool bOut = P && P->HasAnyPropertyFlags(CPF_OutParm);
		const bool bRef = P && P->HasAnyPropertyFlags(CPF_ReferenceParm);
		const bool bConst = P && P->HasAnyPropertyFlags(CPF_ConstParm);
		if (!P || !P->HasAnyPropertyFlags(CPF_Parm) || P->HasAnyPropertyFlags(CPF_ReturnParm) != bReturn ||
			(bOutput ? !bOut : (bOut && !bRef)) || (bMutable && (!bRef || !bOut || bConst)) ||
			TypeOf(P, &Binding, false, &Method) != Type)
		{
			Error = FString::Printf(TEXT("Incompatible pin %s.%s. Expected %s. Found %s (out=%d, ref=%d, const=%d, size=%d, alignment=%d)."),
				*Method.Name, *Name.ToString(), *Type, P ? *P->GetCPPType() : TEXT("missing"),
				bOut, bRef, bConst, P ? P->GetSize() : 0, P ? P->GetMinAlignment() : 0);
			return false;
		}
		return true;
	};
	for (const auto& Param : Method.Parameters)
	{
		if (!Check(FName(*Param.Name), Param.Type, Param.IsOutput(), false, Param.Mode == EClingParameterMode::InOut))
			return false;
	}
	return !Method.HasReturn() || Check(TEXT("ReturnValue"), Method.Type, true, true, false);
}

using FAddresses = TArray<void*, TInlineAllocator<16>>;

// Incoming addresses belong to the compiled view. ProcessEvent needs initialized
// property storage at UFunction offsets, including nontrivial results and refs.
static bool CallPublic(UObject* Object, const UClingScriptBlueprint& Owner, const FClingMethodBinding& Binding,
	const FClingMethodSignature& Signature, void** Args, void* Result, FString& Error)
{
	if (!Error.IsEmpty()) return false;
	const FName Name(*Signature.Name);
	UFunction* Declared = Owner.GeneratedClass ? Owner.GeneratedClass->FindFunctionByName(Name) : nullptr;
	UFunction* Actual = IsValid(Object) ? Object->FindFunction(Name) : nullptr;
	UFunction* Ancestor = Actual;
	while (Ancestor && Ancestor != Declared) Ancestor = Ancestor->GetSuperFunction();
	if (!Ancestor || !Object->IsA(Owner.GeneratedClass) || Actual->HasAnyFunctionFlags(FUNC_Net | FUNC_Static) ||
		!CheckFunction(Binding, Signature, Actual, Error))
	{
		if (Error.IsEmpty()) Error = TEXT("Invalid override target for ") + Signature.Name;
		return false;
	}
	FStructOnScope Frame(Actual);
	uint8* Memory = Frame.GetStructMemory();
	auto Transfer = [&](FProperty* Property, const FString& Type, void* Value, bool bWriteFrame)
	{
		void* Slot = Property->ContainerPtrToValuePtr<void>(Memory);
		if (Type.EndsWith(TEXT("*")))
		{
			auto* Ref = CastFieldChecked<FObjectProperty>(Property);
			if (bWriteFrame) Ref->SetObjectPropertyValue(Slot, *static_cast<UObject**>(Value));
			else *static_cast<UObject**>(Value) = Ref->GetObjectPropertyValue(Slot);
		}
		else if (bWriteFrame) Property->CopyCompleteValue(Slot, Value);
		else Property->CopyCompleteValue(Value, Slot);
	};
	for (int32 I = 0; I < Signature.Parameters.Num(); ++I)
	{
		const auto& P = Signature.Parameters[I];
		if (P.IsOutput()) continue;
		// Borrowed script inputs already carry the object, not the address of a pointer.
		UObject* Borrowed = static_cast<UObject*>(Args[I]);
		Transfer(FindFProperty<FProperty>(Actual, FName(*P.Name)), P.Type,
			P.ScriptPath.IsEmpty() ? Args[I] : &Borrowed, true);
	}
	TGuardValue<FString*> Capture(FrameError, &Error);
	CLING_SLOT_COUNT(PublicEvents);
	Object->ProcessEvent(Actual, Memory);
	if (!Error.IsEmpty()) return false;
	for (int32 I = 0; I < Signature.Parameters.Num(); ++I)
	{
		const auto& P = Signature.Parameters[I];
		if (P.IsMutable()) Transfer(FindFProperty<FProperty>(Actual, FName(*P.Name)), P.Type, Args[I], false);
	}
	if (Signature.HasReturn()) Transfer(Actual->GetReturnProperty(), Signature.Type, Result, false);
	return true;
}

static bool HasStorage(const UClingScriptBlueprint& Asset, const FClingMethodBinding& Active, UObject* Instance)
{
	const auto* Script = Cast<UClingScriptBlueprintGeneratedClass>(Asset.GeneratedClass);
	if (Active.Fields.Num() != Asset.NewVariables.Num() || !Active.Layout || !Script || !IsValid(Instance) || !Instance->IsA(Script) || !Script->UsesLayout(*Active.Layout))
		return false;
	for (const UClass* C = Instance->GetClass(); C && C != Script; C = C->GetSuperClass())
	{
		if (auto* Child = Cast<UClingScriptBlueprintGeneratedClass>(C); Child && Child->GetCppLayout() &&
			!Child->UsesLayout(*Child->GetCppLayout())) return false;
	}
	return true;
}
}

#if WITH_DEV_AUTOMATION_TESTS
void UClingScriptBlueprint::SetSlotCounters(FClingSlotCounters* Counters)
{
	check(IsInGameThread());
	ClingScriptMethod::Counters = Counters;
}
#endif

bool UClingScriptBlueprint::CanCompileMethods(FString& Error)
{
	if (IsInGameThread() && ClingScriptMethod::DispatchDepth == 0) return true;
	Error = TEXT("Compile on the game thread after all Script Blueprint calls have returned.");
	return false;
}

bool UClingScriptBlueprint::GenerateMethodSource(const FClingMethodProgram& Program, FClingMethodSource& Output, FString& Error) const
{
	check(IsInGameThread());
	Error.Reset();
	Output = {};
	if (!GetOutermost()->HasAnyPackageFlags(PKG_PlayInEditor) &&
		GetOutermost() != GetTransientPackage())
	{
		Output.CacheOwner = GetPathName();
		Output.bRestoreAccepted = Program.bRestoreAccepted;
	}
	if (!bNativeMethod)
	{
		Error = TEXT("This asset does not use Script Blueprint methods.");
		return false;
	}
	// All classes in this TU use the same physical class definitions as the
	// owning asset. The call context carries routing information, never storage.
	auto& Types = Output.Types;
	auto& NativeTypes = Output.NativeTypes;
	auto Collect = [&](const FClingMethodSignature& Signature)
	{
		auto Add = [&](const FString& Type)
		{
			if (!Signature.IsCppOnly()) ClingScriptMethod::CollectType(Type, Types);
			else if (Type != TEXT("void"))
			{
				Types.AddUnique(Type);
				NativeTypes.AddUnique(Type);
			}
		};
		Add(Signature.Type);
		for (const auto& P : Signature.Parameters)
			if (!Signature.IsCppOnly() || P.ScriptPath.IsEmpty()) Add(P.Type);
	};
	const bool bHasParent = !Program.Parent.AssetPath.IsEmpty();
	const bool bHasPeers = bHasParent || !Program.Interfaces.IsEmpty() || !Program.Cpp.Virtuals.IsEmpty();
	const auto& Own = Program.Cpp.Type;
	if (!Program.BaseClass || Own.IsEmpty() || Program.Cpp.Base.IsEmpty() ||
		(!bHasParent && !Program.BaseClass->HasAnyClassFlags(CLASS_Native)))
	{
		Error = TEXT("Choose a native C++ base or a compiled Script Blueprint. This parent has no C++ declaration.");
		return false;
	}
	TArray<FString> Keys;
	Program.Interfaces.GetKeys(Keys);
	Keys.Sort();
	TMap<FString, const FClingMethodInterface*> Interfaces;
	TSet<FString> Declarations;
	FString Headers;
	auto AddClass = [&](const FClingCppClass& C)
	{
		if (C.Type.IsEmpty() || C.Base.IsEmpty() || C.Type == C.Base) return false;
		if (Declarations.Contains(C.Type))
		{
			const auto* Other = Output.Classes.FindByPredicate([&](const auto& A){ return A.Type == C.Type; });
			if (!Other || C.Base != Other->Base || C.NativePath != Other->NativePath || C.AssetPath != Other->AssetPath ||
				C.Virtuals.Num() != Other->Virtuals.Num() ||
				!C.DelegateDeclarations.Equals(Other->DelegateDeclarations, ESearchCase::CaseSensitive)) return false;
			for (int32 I = 0; I < C.Virtuals.Num(); ++I)
				if (!C.Virtuals[I].CppSignature.Equals(Other->Virtuals[I].CppSignature, ESearchCase::CaseSensitive)) return false;
			return true;
		}
		if (!C.NativePath.IsEmpty() && !C.BaseHeader.IsEmpty())
			Headers += TEXT("#include \"") + C.BaseHeader + TEXT("\"\n");
		Headers += C.ComponentIncludes;
		Declarations.Add(C.Type);
		Output.Classes.Add(C);
		for (const auto& Field : C.Fields) ClingScriptMethod::CollectType(Field.Type, Types);
		for (const auto& Method : C.Virtuals) Collect(Method);
		for (const auto& Frame : C.DispatcherFrames) Collect(Frame);
		return true;
	};
	auto Import = [&](const FClingMethodInterface& API)
	{
		for (const auto& C : API.Classes)
			if (!AddClass(C)) return false;
		Headers += API.Includes + TEXT("\n");
		Interfaces.Add(API.Type, &API);
		return true;
	};
	if (bHasParent && !Import(Program.Parent))
	{
		Error = TEXT("Inconsistent or ambiguous C++ parent declaration.");
		return false;
	}
	for (const auto& Key : Keys)
	{
		if (!Import(Program.Interfaces[Key]))
		{
			Error = TEXT("Conflicting script type in ") + Key;
			return false;
		}
	}
	if (Declarations.Contains(Own) || !AddClass(Program.Cpp))
	{
		Error = TEXT("Conflicting Script Blueprint type: ") + Own;
		return false;
	}
	const bool bAssetAccess = Program.Methods.ContainsByPredicate([](const auto& Method)
	{
		return Method.Body.Contains(TEXT("ScriptAsset"), ESearchCase::CaseSensitive) ||
			Method.Body.Contains(TEXT("ScriptClass"), ESearchCase::CaseSensitive);
	});
	auto& Code = Output.Code;
	Code = TEXT("#include \"CoreMinimal.h\"\n#include \"UObject/Object.h\"\n");
	const bool bHasVirtuals = Output.Classes.ContainsByPredicate([](const auto& C){ return !C.Virtuals.IsEmpty(); });
	FString Preamble;
	if (bHasVirtuals) Preamble += TEXT("#include <atomic>\n");
	for (const auto& C : Output.Classes)
		if (C.BaseHeader == TEXT("GameFramework/Actor.h")) { Preamble += TEXT("#include \"GameFramework/Actor.h\"\n"); break; }
	if (bAssetAccess) Preamble += TEXT("#include \"UObject/SoftObjectPtr.h\"\n");
	Output.NativeIncludes = Preamble + Headers + Program.Includes;
	Output.NativeIncludes.ReplaceInline(TEXT("\r\n"), TEXT("\n"), ESearchCase::CaseSensitive);
	Code += Output.NativeIncludes +
		TEXT("\n#ifdef UECLING_SBP_CONTAINER_PCM\n#pragma clang module import UESBPContainerTemplates\n#endif\n")
		TEXT("#pragma clang diagnostic error \"-Wreturn-type\"\n");
	for (const auto& C : Output.Classes) Code += TEXT("class ") + C.Type + TEXT(";\n");
	const FString Local = Own.Left(1) + TEXT("Script");
	auto Alias = [&](const FString& Name)
	{
		if (Name.IsEmpty() || Name == Own) return true;
		if (Declarations.Contains(Name))
		{
			Error = TEXT("The class alias conflicts with an imported class: ") + Name;
			return false;
		}
		Code += TEXT("using ") + Name + TEXT(" = ") + Own + TEXT(";\n");
		return true;
	};
	if (!Alias(Local) || (Program.DeclaredName != Local && !Alias(Program.DeclaredName))) return false;

	Types.AddUnique(TEXT("FClingCall"));
	Code += TEXT(R"cpp(
struct FClingCall {
    void* Context;
    void (*Dispatch)(void*, UObject*, const TCHAR*, unsigned, void**, void*);
};
static thread_local const FClingCall* UEClingCurrent = nullptr;
struct FClingClassScope {
    const FClingCall* Previous;
    explicit FClingClassScope(const FClingCall* Call) : Previous(UEClingCurrent) { UEClingCurrent = Call; }
    ~FClingClassScope() { UEClingCurrent = Previous; }
};
static void UEClingDispatch(const UObject* Object, const TCHAR* Owner, unsigned Slot, void** Args, void* Out) {
    if (UEClingCurrent)
        UEClingCurrent->Dispatch(UEClingCurrent->Context, const_cast<UObject*>(Object), Owner, Slot, Args, Out);
}
static UClass* UEClingResolveClass(const TCHAR* Key) {
    UClass* Result = nullptr;
    UEClingDispatch(nullptr, Key, ~2u, nullptr, &Result);
    return Result;
}
template<class T> static UObject* ClingPeerObject(T* Object) { return Object; }
struct FClingPeerSlot { void* Storage; void* Value; };
)cpp");
	if (bHasPeers)
	{
		Code += TEXT(R"cpp(
struct FClingMissingResult final {};
template<class T> struct TClingPeerResult final {
    alignas(T) unsigned char Storage[sizeof(T)];
    FClingPeerSlot Slot{Storage, nullptr};
    TClingPeerResult() = default;
    TClingPeerResult(const TClingPeerResult&) = delete;
    TClingPeerResult& operator=(const TClingPeerResult&) = delete;
    ~TClingPeerResult() { if (Slot.Value) static_cast<T*>(Slot.Value)->~T(); }
    T Take() {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
        if (!Slot.Value) throw FClingMissingResult{};
        return static_cast<T&&>(*static_cast<T*>(Slot.Value));
#else
        static_assert(sizeof(T) == 0, "Cross-script native value returns require exceptions. Use an output parameter.");
#endif
    }
};
)cpp");
	}

	if (bHasVirtuals)
	{
		Code += TEXT(R"cpp(
using FClingVirtualDispatch = void (*)(const UObject*, const TCHAR*, const TCHAR*, const TCHAR*, void**, void*);
static std::atomic<FClingVirtualDispatch> UEClingVirtualHost{nullptr};
extern "C" __declspec(dllexport) void UEClingBindVirtuals_V1(FClingVirtualDispatch Host) {
    UEClingVirtualHost.store(Host, std::memory_order_release);
}
static void UEClingDispatchVirtual(const UObject* Object, const TCHAR* Owner, const TCHAR* Name,
                                   const TCHAR* Signature, void** Args, void* Out) {
    if (auto Host = UEClingVirtualHost.load(std::memory_order_acquire))
        Host(Object, Owner, Name, Signature, Args, Out);
}
)cpp");
	}
	TMap<FString, int32> Counts;
	for (const auto& C : Output.Classes)
	{
		const int32 Inherited = Counts.FindRef(C.Base);
		Counts.Add(C.Type, Inherited + C.Fields.Num());
		Code += C.BeginClass(false, C.NativePath.IsEmpty(), Inherited);
		for (const auto& Virtual : C.Virtuals)
		{
			// A failing override belongs to the user's declaration, not to the
			// generated forwarding code or a previous method's body.
			if (C.Type == Own)
			{
				const auto* Method = Program.Methods.FindByPredicate([&](const auto& M) { return M.Name == Virtual.Name; });
				if (Method) Code += FString::Printf(TEXT("#line %d \"%s.%s.cpp\"\n"),
					FMath::Max(1, Method->DeclarationLine), *GetName(), *Virtual.Name);
			}
			Code += TEXT("    ") + Virtual.CppSignature + TEXT("\n#line 1 \"UEClingVirtualDispatch.cpp\"\n");
			Code += Virtual.ForwardingBody(INDEX_NONE, *(TEXT("TEXT(\"") + C.Type + TEXT("\")")));
		}
		if (C.Type == Own) break;
		if (const auto* Found = Interfaces.Find(C.Type))
		{
			const auto& API = **Found;
			for (int32 I = 0; I < API.Methods.Num(); ++I)
			{
				const auto& M = API.Methods[I];
				if (M.bCppVirtual) continue; // emitted on its declaring class
				Collect(M);
				if (M.IsCppOnly() && M.HasReturn())
					Code += TEXT("    template<class ClingReturnType = ") + M.Type + TEXT(">\n");
				Code += TEXT("    ") + M.Declaration(true);
				if (M.bPure && !M.bConst) Code += TEXT(" const");
				Code += M.ForwardingBody(I, *(TEXT("TEXT(\"") + C.Type + TEXT("*\")")));
			}
		}
		Code += TEXT("};\n");
	}
	if (bAssetAccess)
	{
		Types.AddUnique(TEXT("FSoftObjectPath"));
		Code += TEXT(R"cpp(
    FSoftObjectPath UEClingAssetPath(const TCHAR* Key, unsigned Slot) const {
        void* Arg = &Key;
        FSoftObjectPath Path;
        ::UEClingDispatch(this, nullptr, Slot, &Arg, &Path);
        return Path;
    }
    template<class T> TSoftObjectPtr<T> ScriptAsset(const TCHAR* Key) const {
        return TSoftObjectPtr<T>(UEClingAssetPath(Key, ~0u));
    }
    template<class T> TSoftClassPtr<T> ScriptClass(const TCHAR* Key) const {
        return TSoftClassPtr<T>(UEClingAssetPath(Key, ~1u));
    }
)cpp");
	}
#if PLATFORM_WINDOWS
	// Only reflected calls have a stable dispatcher here. C++ helpers, virtuals
	// and preprocessing across bodies need a single translation unit.
	// Keep method boundaries available for the template producer even in a
	// class with only one method. The artifact planner is independent of it.
	if (!Output.CacheOwner.IsEmpty() && !bHasVirtuals && !Program.Methods.IsEmpty() &&
		!Program.Methods.ContainsByPredicate([](const auto& M)
		{
			if (M.IsCppOnly() || !M.HasCallFrame() || M.Body.Contains(TEXT("#")) ||
				M.Body.Contains(TEXT("UEClingBody_")) || M.Body.Contains(TEXT("__COUNTER__")) ||
				M.Body.Contains(TEXT("_Pragma")) || M.Body.Contains(TEXT("__pragma")) ||
				M.Body.Contains(TEXT("thread_local")) || M.Body.Contains(TEXT("__declspec"))) return true;
			// Reject local static storage, including comments or a line break
			// after the keyword. static_cast and static_assert are harmless.
			for (int32 At = 0; ; At += 6)
			{
				At = M.Body.Find(TEXT("static"), ESearchCase::CaseSensitive, ESearchDir::FromStart, At);
				if (At == INDEX_NONE) return false;
				auto Identifier = [](TCHAR Ch) { return FChar::IsAlnum(Ch) || Ch == TCHAR('_'); };
				if ((!At || !Identifier(M.Body[At - 1])) &&
					(At + 6 == M.Body.Len() || !Identifier(M.Body[At + 6]))) return true;
			}
		}))
	{
		Output.Edit = MakeShared<FClingScriptEdit>();
		if (const auto* Current = ActiveBinding()) Output.Edit->Base = Current->Version;
	}
#endif
	FString Exports;
	auto PublicMethod = [&](const FClingMethodSignature& M)
	{
		Code += TEXT("    ") + M.Declaration(true);
		if (M.bPure && !M.bConst) Code += TEXT(" const");
		Code += M.ForwardingBody(Output.DispatchNames.Add(FName(*M.Name)), TEXT("nullptr"));
	};
	// An unmarked C++ method could otherwise silently override a native
	// virtual and escape the stable dispatch path on the next body edit.
	Code += TEXT("#pragma clang diagnostic error \"-Wsuggest-override\"\n");
	for (const auto& Inherited : Program.Parent.Methods)
		if (!Inherited.IsCppOnly() && !Program.Methods.ContainsByPredicate(
			[&](const auto& M) { return M.Name == Inherited.Name; })) PublicMethod(Inherited);
	for (const auto& Method : Program.Methods)
	{
		const FString File = GetName() + TEXT(".") + Method.Name + TEXT(".cpp");
		if (Method.IsCppOnly())
		{
			const FString Signature = Method.bCppVirtual ?
				Method.VirtualDeclaration(TEXT("UEClingBody_") + Method.Name) : Method.CppSignature;
			Code += FString::Printf(TEXT("\n#line %d \"%s\"\n    %s {\n"),
				FMath::Max(1, Method.DeclarationLine), *File, *Signature);
		}
		else
		{
			PublicMethod(Method);
			FClingMethodSignature Body = Method;
			Body.Name = TEXT("UEClingBody_") + Method.Name;
			for (auto& Param : Body.Parameters) Param.Default.Reset();
			Code += TEXT("    ") + Body.Declaration(true) + (Method.bPure && !Method.bConst ? TEXT(" const") : TEXT("")) + TEXT(" {\n");
		}
#if PLATFORM_WINDOWS
		if (Output.Edit)
		{
			auto& Part = Output.Edit->Parts.AddDefaulted_GetRef();
			Part.Symbol = TEXT("UEClingMethod_") + Method.Name;
			Part.Begin = Code.Len() - 3; // opening " {\n" after the declaration
			Part.ExportBegin = Exports.Len();
		}
#endif
		if (Method.Body.Contains(TEXT("Self"), ESearchCase::CaseSensitive) && !Method.CppSignature.StartsWith(TEXT("static ")))
			Code += TEXT("        [[maybe_unused]] auto* const Self = this;\n");
		Code += FString::Printf(TEXT("#line %d \"%s\"\n"), Method.Line, *File);
		Output.BodyOffsets.Add(Method.Name, Code.Len());
		// A Slate method tab can turn only this body into CRLF while the
		// asset remains LF. Give the Worker and the slot comparison the
		// exact same source without rewriting the user's document.
		Code += Method.Body.Replace(TEXT("\r\n"), TEXT("\n"), ESearchCase::CaseSensitive);
		Code += TEXT("\n    }\n");
#if PLATFORM_WINDOWS
		if (Output.Edit) Output.Edit->Parts.Last().End = Code.Len();
#endif
		if (!Method.HasCallFrame()) continue;
		Collect(Method);
		Exports += TEXT("extern \"C\" __declspec(dllexport) void UEClingMethod_") + Method.Name +
			TEXT("(UObject* Object, const FClingCall* Call, void** Args, void* Result) {\n");
		if (bHasPeers) Exports += TEXT("#if defined(__cpp_exceptions) || defined(_CPPUNWIND)\n    try {\n#endif\n");
		Exports += TEXT("    FClingClassScope ClassScope(Call);\n    auto* Instance = static_cast<") + Own + TEXT("*>(Object);\n    ");
		const bool bNativeResult = Method.IsCppOnly() && Method.HasReturn();
		if (bNativeResult)
		{
			Exports += TEXT("using ClingReturnType = ") + Method.Type + TEXT(";\n")
				TEXT("    auto* Slot = static_cast<FClingPeerSlot*>(Result);\n")
				TEXT("    Slot->Value = ::new (Slot->Storage) ClingReturnType(");
		}
		else if (Method.HasReturn()) Exports += TEXT("*static_cast<") + Method.Type + TEXT("*>(Result) = ");
		Exports += FString(Method.IsCppOnly() && !Method.bCppVirtual ? TEXT("Instance->") : TEXT("Instance->UEClingBody_")) +
			Method.Name + TEXT("(");
		for (int32 I = 0; I < Method.Parameters.Num(); ++I)
		{
			const auto& Param = Method.Parameters[I];
			if (I) Exports += TEXT(", ");
			if (!Param.ScriptPath.IsEmpty())
				Exports += FString::Printf(TEXT("static_cast<%s>(static_cast<UObject*>(Args[%d]))"), *Param.Type, I);
			else if (Method.IsCppOnly() && Param.Mode == EClingParameterMode::Value)
				Exports += FString::Printf(TEXT("MoveTempIfPossible(*static_cast<%s*>(Args[%d]))"), *Param.Type, I);
			else Exports += FString::Printf(TEXT("*static_cast<%s*>(Args[%d])"), *Param.Type, I);
		}
		Exports += bNativeResult ? TEXT("));\n") : TEXT(");\n");
		if (bHasPeers)
			Exports += TEXT("#if defined(__cpp_exceptions) || defined(_CPPUNWIND)\n    } catch (const FClingMissingResult&) { return; }\n#endif\n");
		Exports += TEXT("}\n");
#if PLATFORM_WINDOWS
		if (Output.Edit) Output.Edit->Parts.Last().ExportEnd = Exports.Len();
#endif
	}
	Code += TEXT("};\n");
#if PLATFORM_WINDOWS
	if (Output.Edit)
	{
		for (auto& Part : Output.Edit->Parts)
		{
			Part.ExportBegin += Code.Len();
			Part.ExportEnd += Code.Len();
		}
	}
#endif
	Code += Exports;
#if PLATFORM_WINDOWS
	if (Output.Edit) Output.Edit->ConstructorBegin = Code.Len();
#endif
	Code += TEXT("extern \"C\" __declspec(dllexport) void UEClingConstruct_V1(const FObjectInitializer& Init, const uint8* Zero) {\n")
		TEXT("    ::new(static_cast<void*>(Init.GetObj())) ") + Own + TEXT("(Init, Zero);\n}\n");
#if PLATFORM_WINDOWS
	if (Output.Edit) Output.Edit->ConstructorEnd = Code.Len();
#endif
	Code += TEXT("#pragma clang diagnostic ignored \"-Winvalid-offsetof\"\n")
		TEXT("extern \"C\" __declspec(dllexport) void UEClingClassLayout_V1(unsigned* P) {\n");
	for (const auto& C : Output.Classes)
	{
		Code += FString::Printf(TEXT("    *P++ = sizeof(%s); *P++ = alignof(%s); *P++ = sizeof(%s); *P++ = alignof(%s);\n"),
			*C.Type, *C.Type, *C.Base, *C.Base);
		for (const auto& F : C.Fields)
			Code += FString::Printf(TEXT("    *P++ = __builtin_offsetof(%s, %s);\n"), *C.Type, *F.Name);
	}
	Code += TEXT("}\n");
	Code += TEXT("extern \"C\" __declspec(dllexport) void UEClingMethodLayout_V4(unsigned* P) {\n");
	for (const FString& Type : Types)
	{
		Code += FString::Printf(TEXT("    *P++ = sizeof(%s); *P++ = alignof(%s);\n"), *Type, *Type);
	}
	Code += TEXT("}\n");
	if (!NativeTypes.IsEmpty())
	{
		Code += TEXT("template<class T> static const char* ClingTypeIdentity() { return __FUNCSIG__; }\n")
			TEXT("extern \"C\" __declspec(dllexport) void UEClingNativeTypes(const char** Ids) {\n");
		for (const FString& Type : NativeTypes)
			Code += TEXT("    *Ids++ = ClingTypeIdentity<") + Type + TEXT(">();\n");
		Code += TEXT("}\n");
	}
	return true;
}

bool UClingScriptBlueprint::PrepareMethods(const FClingMethodProgram& Program, FClingMethodBinding& Candidate,
	FString& Error, FClingCompileTrace* Trace, FClingMethodBuild* Prepared) const
{
	check(IsInGameThread());
	TUniquePtr<FClingCompileTrace> Local;
	if (!Trace)
	{
		Local = MakeUnique<FClingCompileTrace>(TEXT("Script Blueprint"), GetPathName(),
			TEXT("Generate  >  Prepare methods  >  Validate"));
		Trace = Local.Get();
	}
	Trace->Step(TEXT("Generate Worker source"));
	Candidate = {};
	FClingMethodSource Source;
	if (!CanCompileMethods(Error) || !GenerateMethodSource(Program, Source, Error)) return false;
	for (const auto& Field : Program.Fields) Candidate.Fields.Emplace(FName(*Field.Key), Field.Value);
	Candidate.Interfaces = Program.Interfaces;
	for (const auto& Pair : Program.Interfaces)
	{
		auto* BP = FindObject<UClingScriptBlueprint>(nullptr, *Pair.Value.AssetPath);
		if (!IsValid(BP) || !BP->bNativeMethod || !BP->GeneratedClass)
		{
			Error = TEXT("Cannot bind the imported Script Blueprint class: ") + Pair.Value.AssetPath;
			return false;
		}
		Candidate.ClassImports.Add(Pair.Key, BP);
	}
	Candidate.Parent = Program.Parent;
	Candidate.DispatchNames = MoveTemp(Source.DispatchNames);
	const auto& Types = Source.Types;
	const auto& NativeTypes = Source.NativeTypes;
	FClingInterpreterSession Session;
	if (Prepared)
	{
		if (!Prepared->Take(Source.Code, Session, Error, &Candidate.CompilerMessages)) return false;
	}
	else if (!Session.CompileMethod(Source, *Trace, Error, Candidate.CompilerMessages)) return false;
	Candidate.CompilerLabel = Session.GetCompilerLabel();
	Candidate.CompilerDetail = Session.GetCompilerDetail();
	Trace->Step(TEXT("Check layouts and exports"));
	// The external session keeps published DLLs mapped for the Editor lifetime.
	using FQueryLayout = void (*)(uint32*);
	const auto Query = reinterpret_cast<FQueryLayout>(Session.GetArtifactExport(TEXT("UEClingMethodLayout_V4")));
	if (!Query)
	{
		Error = TEXT("Missing Script Blueprint type layout information.");
		return false;
	}
	TArray<uint32> Layouts;
	Layouts.SetNumZeroed(Types.Num() * 2);
	Query(Layouts.GetData());
	for (int32 I = 0; I < Types.Num(); ++I)
	{
		Candidate.Layouts.Add(Types[I], FIntPoint(Layouts[I * 2], Layouts[I * 2 + 1]));
	}
	if (!NativeTypes.IsEmpty())
	{
		using FTypeQuery = void (*)(const char**);
		const auto Identities = reinterpret_cast<FTypeQuery>(Session.GetArtifactExport(TEXT("UEClingNativeTypes")));
		if (!Identities) { Error = TEXT("Missing native script type information."); return false; }
		TArray<const char*> Names;
		Names.SetNumZeroed(NativeTypes.Num());
		Identities(Names.GetData());
		for (int32 I = 0; I < NativeTypes.Num(); ++I)
		{
			if (!Names[I] || !Names[I][0]) { Error = TEXT("Missing C++ type identity: ") + NativeTypes[I]; return false; }
			Candidate.NativeTypes.Add(NativeTypes[I], UTF8_TO_TCHAR(Names[I]));
		}
	}
	if (const FIntPoint* PathLayout = Candidate.Layouts.Find(TEXT("FSoftObjectPath"));
		PathLayout && *PathLayout != FIntPoint(sizeof(FSoftObjectPath), alignof(FSoftObjectPath)))
	{
		Error = TEXT("The Worker and Editor disagree on FSoftObjectPath layout.");
		return false;
	}
	if (Candidate.Layouts.FindRef(TEXT("FClingCall")) !=
		FIntPoint(sizeof(FClingMethodCall), alignof(FClingMethodCall)))
	{
		Error = TEXT("The Worker and Editor disagree on the Script Blueprint call frame layout.");
		return false;
	}
	const auto ClassQuery = reinterpret_cast<FQueryLayout>(Session.GetArtifactExport(TEXT("UEClingClassLayout_V1")));
	const auto Construct = reinterpret_cast<FClingScriptClassLayout::FConstruct>(
		Session.GetArtifactExport(TEXT("UEClingConstruct_V1")));
	if (!ClassQuery || !Construct || Source.Classes.IsEmpty())
	{
		Error = TEXT("Missing native Script Blueprint constructor or class layout.");
		return false;
	}
	TArray<uint32> Storage;
	for (const auto& C : Source.Classes) Storage.AddZeroed(4 + C.Fields.Num());
	ClassQuery(Storage.GetData());
#if PLATFORM_WINDOWS
	if (const auto Artifact = Session.GetScriptArtifact(); Artifact && !Artifact->MatchesConstructor(Storage, Layouts))
	{
		Error = TEXT("Script Blueprint method layout disagrees with the retained constructor. Previous version kept.");
		return false;
	}
#endif
	int32 At = 0;
	TMap<FString, TSharedPtr<const FClingScriptClassLayout>> Classes;
	for (const auto& C : Source.Classes)
	{
		auto L = MakeShared<FClingScriptClassLayout>();
		L->Type = C.Type;
		L->ParentTail = C.ParentTail;
		L->Size = Storage[At++];
		L->Alignment = Storage[At++];
		L->BaseSize = Storage[At++];
		L->BaseAlignment = Storage[At++];
		L->Parent = Classes.FindRef(C.Base);
		for (const auto& Method : C.Virtuals)
		{
			FString& Key = L->Virtuals.Add_GetRef(Method.CppSignature);
			auto AppendType = [&](const FString& Type)
			{
				if (Type == TEXT("void")) return;
				const auto Size = Candidate.Layouts.FindRef(Type);
				Key += FString::Printf(TEXT("\n%s %d/%d"), *Candidate.NativeTypes.FindRef(Type), Size.X, Size.Y);
			};
			AppendType(Method.Type);
			for (const auto& Param : Method.Parameters)
				if (Param.ScriptPath.IsEmpty()) AppendType(Param.Type);
				else Key += TEXT("\n") + Param.ScriptPath;
		}
		if (!L->Parent && C.NativePath.IsEmpty())
		{
			Error = TEXT("Missing C++ script declaration for ") + C.Base;
			return false;
		}
		if (L->Parent)
		{
			L->NativePath = L->Parent->NativePath;
			L->NativeSize = L->Parent->NativeSize;
			L->NativeAlignment = L->Parent->NativeAlignment;
			L->InheritedCount = L->Parent->InheritedCount + L->Parent->Fields.Num();
		}
		else
		{
			L->NativePath = C.NativePath;
			L->NativeSize = L->BaseSize;
			L->NativeAlignment = L->BaseAlignment;
		}
		if (L->BaseSize <= 0 || L->ParentTail < 0 || L->Size - L->BaseSize < L->ParentTail || L->Alignment < L->BaseAlignment ||
			L->Alignment > MAX_int16 || !FMath::IsPowerOfTwo(L->Alignment) || L->Size % L->Alignment)
		{
			Error = TEXT("Unsupported native layout for ") + C.Type;
			return false;
		}
		int32 End = L->BaseSize + L->ParentTail;
		for (const auto& F : C.Fields)
		{
			const int32 Offset = Storage[At++];
			const auto Info = Candidate.Layouts.FindRef(F.Type);
			if (Info.X <= 0 || Info.Y <= 0 || Offset < End || Offset > L->Size - Info.X ||
				Offset % Info.Y || L->Alignment < Info.Y)
			{
				Error = FString::Printf(TEXT("Invalid C++ field %s::%s at %d (size %d, alignment %d, previous end %d, ")
					TEXT("class %d/%d, base %d/%d, native UE %d/%d)."), *C.Type, *F.Name, Offset, Info.X, Info.Y, End,
					L->Size, L->Alignment, L->BaseSize, L->BaseAlignment, Program.BaseClass->GetStructureSize(),
					Program.BaseClass->GetMinAlignment());
				return false;
			}
			L->Fields.Add({FName(*F.Name), F.Type, Offset, Info.X, Info.Y, F.bReflected, F.Initializer, F.ComponentClassPath});
			End = Offset + Info.X;
		}
		Classes.Add(C.Type, L);
		if (C.Type == Program.Cpp.Type)
		{
			L->Construct = Construct;
			if (!L->CheckBase(Program.BaseClass, Error)) return false;
			Candidate.Layout = L;
		}
		else Candidate.ImportedLayouts.Add(C.Type + TEXT("*"), L);
	}
	if (!Candidate.Layout)
	{
		Error = TEXT("Missing C++ receiver layout.");
		return false;
	}
	for (const auto& Frame : Program.Cpp.DispatcherFrames)
		if (!ClingScriptMethod::FitsBlueprintFrame(Candidate, Frame, Error)) return false;
	for (const auto& Method : Program.Methods)
	{
		if (!Method.HasCallFrame()) continue;
		if (!Method.IsCppOnly() && !ClingScriptMethod::FitsBlueprintFrame(Candidate, Method, Error)) return false;
		const FString Symbol = TEXT("UEClingMethod_") + Method.Name;
		const auto Invoke = reinterpret_cast<FClingMethodBinding::FInvoke>(Session.GetArtifactExport(*Symbol));
		if (!Invoke)
		{
			Error = TEXT("Compiled module did not export ") + Symbol;
			return false;
		}
		const FName Name(*Method.Name);
		const int32 Slot = Method.IsCppOnly() ? INDEX_NONE : Candidate.DispatchNames.IndexOfByKey(Name);
		Candidate.ByName.Add(Name, Candidate.Entries.Add({Method, Invoke, Slot}));
	}
	if (Source.Classes.ContainsByPredicate([](const auto& C){ return !C.Virtuals.IsEmpty(); }))
	{
		using FDispatch = void (*)(const UObject*, const TCHAR*, const TCHAR*, const TCHAR*, void**, void*);
		const auto Bind = reinterpret_cast<void (*)(FDispatch)>(Session.GetArtifactExport(TEXT("UEClingBindVirtuals_V1")));
		if (!Bind)
		{
			Error = TEXT("Missing native Script Blueprint virtual dispatch.");
			return false;
		}
		// Only the stable host address crosses into the DLL. Never capture a
		// candidate, asset or function address here. All of them can change.
		Bind([](const UObject* Instance, const TCHAR* Type, const TCHAR* Name, const TCHAR* Signature, void** Args, void* Out)
		{
			if (!IsInGameThread() || IsGarbageCollecting() || !IsValid(Instance)) return;
			for (const UClass* C = Instance->GetClass(); C; C = C->GetSuperClass())
			{
				if (C->HasAnyClassFlags(CLASS_NewerVersionExists)) return;
				const auto* Script = Cast<UClingScriptBlueprintGeneratedClass>(C);
				if (!Script || !Script->GetCppLayout() ||
					!Script->GetCppLayout()->Type.Equals(Type, ESearchCase::CaseSensitive)) continue;
				const auto* Owner = Cast<UClingScriptBlueprint>(C->ClassGeneratedBy);
				const auto* Active = IsValid(Owner) && Owner->GeneratedClass == C ? Owner->ActiveBinding() : nullptr;
				const auto* Entry = Active ? Active->FindEntry(FName(Name, FNAME_Find)) : nullptr;
				if (!Entry || !Entry->Signature.bCppVirtual ||
					!Entry->Signature.CppSignature.Equals(Signature, ESearchCase::CaseSensitive)) return;
				// The C++ vfptr already chose the override. Qualified Super:: calls
				// must enter this exact owner's body, never redispatch on the leaf.
				FString Why;
				if (!Owner->InvokeNative(const_cast<UObject*>(Instance), *Active, *Entry, Args, Out, Why) && !Why.IsEmpty())
					UE_LOG(LogTemp, Warning, TEXT("Script Blueprint virtual %s::%s: %s"), Type, Name, *Why);
				return;
			}
		});
	}
	Candidate.Artifact = Session.GetScriptArtifact();
#if PLATFORM_WINDOWS
	if (Candidate.Artifact)
	{
		const auto& Expected = Candidate.Artifact->Expected;
		if (Expected && (!ActiveBinding() || ActiveBinding()->Version != Expected))
		{
			Error = TEXT("A newer Script Blueprint method set was published during compilation. Compile again.");
			return false;
		}
		Candidate.Version = Candidate.Artifact->Version;
	}
#endif
	Candidate.bReady = true;
	if (Local) Local->Finish(TEXT("prepared"));
	return true;
}

bool UClingScriptBlueprint::PublishMethods(FClingMethodBinding&& Candidate, FString& Error)
{
	check(IsInGameThread());
	if (!CanCompileMethods(Error)) return false;
	if (!GeneratedClass || Candidate.Fields.Num() != NewVariables.Num() || !Candidate.bReady)
	{
		Error = TEXT("The compiled method set does not match this Blueprint.");
		return false;
	}
	const auto* Script = Cast<UClingScriptBlueprintGeneratedClass>(GeneratedClass);
	if (!Script || !Candidate.Layout || !Script->UsesLayout(*Candidate.Layout))
	{
		Error = TEXT("The generated class could not install the compiled C++ layout for ") + GetPathName();
		return false;
	}
	for (int32 Index = 0; Index < Candidate.Fields.Num(); ++Index)
	{
		const auto& Field = Candidate.Fields[Index];
		FProperty* Property = FindFProperty<FProperty>(GeneratedClass, Field.Key);
		const auto* Slot = Candidate.Layout->Fields.FindByPredicate([&](const auto& F) { return F.bReflected && F.Name == Field.Key; });
		const FString Actual = ClingScriptMethod::NativeField(Property, &Candidate);
		if (!Property || !Slot || Actual.IsEmpty() || Field.Value != Actual || Field.Key != NewVariables[Index].VarName ||
			Property->GetOwnerClass() != GeneratedClass || Property->GetOffset_ForInternal() != Slot->Offset)
		{
			Error = TEXT("Incompatible Blueprint property: ") + Field.Key.ToString();
			return false;
		}
	}
	for (const auto& Pair : Candidate.ByName)
	{
		const auto& Entry = Candidate.Entries[Pair.Value];
		UFunction* Function = GeneratedClass->FindFunctionByName(Pair.Key);
		if (Entry.Signature.IsCppOnly())
		{
			if (Entry.Invoke && !Function) continue;
			Error = TEXT("C++ helper conflicts with a reflected function: ") + Pair.Key.ToString();
			return false;
		}
		if (!Function || Function->GetOuterUClass() != GeneratedClass || !Entry.Invoke ||
			!ClingScriptMethod::CheckFunction(Candidate, Entry.Signature, Function, Error))
		{
			if (Error.IsEmpty()) Error = TEXT("Missing Blueprint function: ") + Pair.Key.ToString();
			return false;
		}
	}
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		FString Additional;
		for (FProperty* Field : TFieldRange<FProperty>(Script, EFieldIteratorFlags::ExcludeSuper))
			if (!Candidate.Layout->Fields.ContainsByPredicate([&](const auto& F){ return F.Name == Field->GetFName(); }))
				Additional += FString::Printf(TEXT(" %s@%d+%d"), *Field->GetName(), Field->GetOffset_ForInternal(), Field->GetSize());
		UE_LOG(LogTemp, Display, TEXT("SBP storage %s C++=%d UE=%d inherited-tail=%d extra:%s"), *GetName(),
			Candidate.Layout->Size, Script->GetStructureSize(), Candidate.Layout->ParentTail, *Additional);
	}
	// UE can restore serialized source through undo without recompiling. Keep
	// the preceding entry set for one step, and reject any older revision.
	if (Binding.Revision == MethodRevision && Candidate.Revision != MethodRevision)
		PreviousBinding = MoveTemp(Binding);
	Candidate.Generation = ++ClingScriptMethod::NextGeneration;
	Binding = MoveTemp(Candidate);
#if PLATFORM_WINDOWS
	if (Binding.Artifact)
	{
		Binding.Artifact->Publish(GetPathName());
		Binding.Artifact.Reset();
	}
#endif
	return true;
}

bool UClingScriptBlueprint::InvokeMethod(UObject* Instance, int32 Value, int32& Result) const
{
	return InvokeNamedMethod(Instance, TEXT("Evaluate"), Value, Result);
}

bool UClingScriptBlueprint::InvokeNamedMethod(UObject* Instance, FName Name, int32 Value, int32& Result) const
{
	if (!IsInGameThread() || !bNativeMethod || !GeneratedClass || !IsValid(Instance) || !Instance->IsA(GeneratedClass)) return false;
	const auto* Active = ActiveBinding();
	if (!Active) return false;
	const auto* Entry = Active->FindEntry(Name);
	if (!Entry || !Entry->Signature.IsLegacy()) return false;
	void* Args[] = { &Value };
	FString Error;
	// The original Evaluate bridge may already be executing its own graph.
	if (Instance->FindFunction(Name) != GeneratedClass->FindFunctionByName(Name))
		return ClingScriptMethod::CallPublic(Instance, *this, *Active, Entry->Signature, Args, &Result, Error);
	return InvokeNative(Instance, *Active, *Entry, Args, &Result, Error);
}

bool UClingScriptBlueprint::ResolveInterface(UObject* Instance, const FClingMethodInterface& Expected,
	const FClingMethodBinding& Caller, TArray<FResolvedMethod>& Functions, FString& Error) const
{
	// Every inherited field and method requires its declaring asset's live binding.
	if ((!ActiveBinding() && Expected.InheritedOwners.IsEmpty()) || !IsValid(Instance) || !GeneratedClass ||
		!Instance->IsA(GeneratedClass) || GetPathName() != Expected.AssetPath)
	{
		Error = TEXT("Missing live Script Blueprint target. Compile ") + Expected.AssetPath;
		return false;
	}
	// Data-only classes also have a compiled layout and constructor. Check
	// each referenced property against the declaring class and element type.
	auto DeclaringAsset = [&](FName Name) -> const UClingScriptBlueprint*
	{
		const FString* Path = Expected.InheritedOwners.Find(Name);
		if (!Path) return this;
		for (UClass* Base = GeneratedClass->GetSuperClass(); Base; Base = Base->GetSuperClass())
		{
			auto* BP = Cast<UClingScriptBlueprint>(Base->ClassGeneratedBy);
			if (BP && BP->GeneratedClass == Base && BP->GetPathName() == *Path) return BP;
		}
		return nullptr;
	};
	const auto* ExpectedLayout = Caller.ImportedLayouts.Find(Expected.Type + TEXT("*"));
	const auto* Type = Cast<UClingScriptBlueprintGeneratedClass>(GeneratedClass);
	if (!Type || !ExpectedLayout || !*ExpectedLayout || !Type->UsesLayout(**ExpectedLayout))
	{
		Error = TEXT("Changed Script Blueprint layout. Recompile the caller of ") + Expected.Type;
		return false;
	}
	for (const auto& Field : Expected.Fields)
	{
		const FName Name(*Field.Key);
		const auto* Owner = DeclaringAsset(Name);
		const auto* Active = Owner ? Owner->ActiveBinding() : nullptr;
		const int32 Index = Active ? Active->Fields.IndexOfByPredicate([&](const auto& Item) { return Item.Key == Name; }) : INDEX_NONE;
		FProperty* Property = FindFProperty<FProperty>(Instance->GetClass(), Name);
		if (!Active || !Owner->NewVariables.IsValidIndex(Index) || Owner->NewVariables.Num() != Active->Fields.Num() ||
			Name != Owner->NewVariables[Index].VarName || Field.Value != Active->Fields[Index].Value ||
			!Property || Property->GetOwnerClass() != Owner->GeneratedClass || ClingScriptMethod::NativeField(Property, &Caller) != Field.Value)
		{
			Error = TEXT("Changed Script Blueprint property. Recompile the caller of ") + Expected.Type + TEXT("::") + Field.Key;
			return false;
		}
	}
	Functions.Reserve(Expected.Methods.Num());
	for (const auto& Method : Expected.Methods)
	{
		const FName Name(*Method.Name);
		const auto* Owner = DeclaringAsset(Name);
		const auto* Active = Owner ? Owner->ActiveBinding() : nullptr;
		const auto* Target = Active ? Active->FindEntry(Name) : nullptr;
		UFunction* Function = Owner ? Owner->GeneratedClass->FindFunctionByName(Name) : nullptr;
		if (Target && Target->Invoke && Method.IsCppOnly() && Target->Signature.IsCppOnly() && !Function &&
			Method.CppSignature.Equals(Target->Signature.CppSignature, ESearchCase::CaseSensitive))
		{
			const auto SameType = [&](const FString& Type)
			{
				if (Type == TEXT("void")) return true;
				const auto* A = Caller.NativeTypes.Find(Type);
				const auto* B = Active->NativeTypes.Find(Type);
				const auto Size = Caller.Layouts.FindRef(Type);
				return A && B && A->Equals(*B, ESearchCase::CaseSensitive) && Size.X > 0 && Size == Active->Layouts.FindRef(Type);
			};
			bool bCompatible = Method.Parameters.Num() == Target->Signature.Parameters.Num() && SameType(Method.Type);
			for (int32 I = 0; bCompatible && I < Method.Parameters.Num(); ++I)
			{
				const auto& Param = Method.Parameters[I];
				const auto& Actual = Target->Signature.Parameters[I];
				bCompatible = Param.ScriptPath == Actual.ScriptPath && Param.Mode == Actual.Mode &&
					Param.Type.Equals(Actual.Type, ESearchCase::CaseSensitive) && (!Param.ScriptPath.IsEmpty() || SameType(Param.Type));
			}
			if (bCompatible)
			{
				Functions.Add({Owner, Active->Generation, Active->ByName.FindChecked(Name)});
				continue;
			}
		}
		if (!Target || !Target->Invoke || Method.IsCppOnly() || Target->Signature.IsCppOnly() ||
			!Method.Declaration(false, false).Equals(Target->Signature.Declaration(false, false), ESearchCase::CaseSensitive) ||
			!Method.ScriptClassPaths.OrderIndependentCompareEqual(Target->Signature.ScriptClassPaths) ||
			!Function || Function->GetOuterUClass() != Owner->GeneratedClass || Method.bPure != Target->Signature.bPure ||
			!ClingScriptMethod::CheckFunction(Caller, Method, Function, Error))
		{
			Error = TEXT("Changed Script Blueprint method. Recompile the caller of ") + Expected.Type + TEXT("::") + Method.Name;
			return false;
		}
		Functions.Add({Owner, Active->Generation, Active->ByName.FindChecked(Name)});
	}
	return true;
}

// A slot is indexed by the caller's compiled ordinal, never by the target's
// declaration order. Only cache indices and weak identities across calls.
// A bounded per-publication cache accommodates alternating receiver classes.
// A changed binding anywhere in a chain invalidates that plan, including undo.
struct FClingDispatchPlan
{
	using FBinding = FClingMethodBinding;
	using FResolved = UClingScriptBlueprint::FResolvedMethod;
	struct FClass
	{
		TWeakObjectPtr<UClass> Class;
		TWeakObjectPtr<UClingScriptBlueprint> Asset;
		uint64 Generation;
		FGuid Layout;
	};
	struct FRoute
	{
		int32 ClassIndex = INDEX_NONE;
		int32 EntryIndex = INDEX_NONE;
		TWeakObjectPtr<UFunction> Function;
		// A K2 const input is a snapshot, even when the C++ declaration takes
		// a reference to a field which the method can itself modify.
		TArray<TPair<int32, int32>> Snapshots;
	};
	TArray<FClass, TInlineAllocator<3>> Chain;
	TArray<FRoute> Slots;
	TArray<FRoute> ParentSlots;
	bool bParentReady = false;

	static bool Eligible(const FClingMethodSignature& Method)
	{
		// Restrict the fast path to plain inputs without K2 copy-back or
		// authority, RPC or special event behaviour.
		auto Plain = [](const FString& Type)
		{
			return Type == TEXT("int32") || Type == TEXT("float") || Type == TEXT("double") ||
				Type == TEXT("bool") || Type == TEXT("FVector");
		};
		if (Method.IsCppOnly() || Method.bCallInEditor || Method.bAuthorityOnly || Method.bCosmetic || Method.bExec ||
			!Method.Metadata.IsEmpty() || (Method.HasReturn() && !Plain(Method.Type))) return false;
		for (const auto& P : Method.Parameters)
			if (!P.ScriptPath.IsEmpty() || !P.Metadata.IsEmpty() || P.IsMutable() || !Plain(P.Type)) return false;
		return true;
	}

	bool Matches(UClass* Class) const
	{
		for (const FClass& Stamp : Chain)
		{
			if (!Class || Class != Stamp.Class.Get() || Class->HasAnyClassFlags(CLASS_NewerVersionExists)) return false;
			const auto* Owner = Stamp.Asset.Get();
			if (!Owner || Owner->GeneratedClass != Class || Owner->bBeingCompiled || Class->ClassGeneratedBy != Owner) return false;
			const auto* Current = Owner->ActiveBinding();
			const auto& Layout = static_cast<UClingScriptBlueprintGeneratedClass*>(Class)->GetCppLayout();
			if (!Current || Current->Generation != Stamp.Generation || !Layout || Layout->Generation != Stamp.Layout) return false;
			Class = Class->GetSuperClass();
		}
		return Class && Class->HasAnyClassFlags(CLASS_Native);
	}

	FRoute Resolve(const UClingScriptBlueprint* Owner, FName Name, const FBinding& Caller, UObject* Instance) const
	{
		UFunction* Declared = Owner->GeneratedClass->FindFunctionByName(Name);
		UFunction* Actual = Instance->FindFunction(Name);
		if (!Declared || !Actual || Actual->HasAnyFunctionFlags(FUNC_Net | FUNC_Static | FUNC_Native |
			FUNC_BlueprintAuthorityOnly | FUNC_BlueprintCosmetic | FUNC_Exec)) return {};
		UFunction* Base = Actual;
		while (Base && Base != Declared) Base = Base->GetSuperFunction();
		if (!Base) return {};
		const auto* Local = Caller.FindEntry(Name);
		const auto* Signature = Local ? &Local->Signature : Caller.Parent.Methods.FindByPredicate(
			[&](const auto& M){ return FName(*M.Name) == Name; });
		if (!Signature || !Eligible(*Signature)) return {};
		for (int32 I = 0; I < Chain.Num(); ++I)
		{
			if (Chain[I].Class.Get() != Actual->GetOuterUClass()) continue;
			const auto* Target = Chain[I].Asset.Get()->ActiveBinding();
			const int32* Index = Target ? Target->ByName.Find(Name) : nullptr;
			if (!Index || !Eligible(Target->Entries[*Index].Signature)) return {};
			const auto& Impl = Target->Entries[*Index].Signature;
			if (Impl.Type != Signature->Type || Impl.Parameters.Num() != Signature->Parameters.Num() ||
				Impl.bPure != Signature->bPure || Impl.bConst != Signature->bConst) return {};
			FString Error;
			if (!ClingScriptMethod::CheckFunction(Caller, *Signature, Actual, Error)) return {};
			FRoute Route{I, *Index, Actual, {}};
			for (int32 P = 0; P < Impl.Parameters.Num(); ++P)
			{
				const auto& A = Signature->Parameters[P];
				const auto& B = Impl.Parameters[P];
				// CheckFunction validates by name. A direct call also needs identical order.
				if (A.Type != B.Type || A.Name != B.Name || A.Mode != B.Mode) return {};
				if (A.Mode == EClingParameterMode::ConstReference)
				{
					const auto Layout = Caller.Layouts.FindRef(A.Type);
					if (Layout.X <= 0 || Layout.X > int32(sizeof(FVector)) || Layout.Y > int32(alignof(FVector))) return {};
					Route.Snapshots.Emplace(P, Layout.X);
				}
			}
			return Route;
		}
		return {};
	}

	static FClingDispatchPlan* Get(const UClingScriptBlueprint* Owner, const FBinding& Binding, UObject* Object)
	{
		UClass* Type = Object->GetClass();
		if (!Cast<UClingScriptBlueprintGeneratedClass>(Type)) return nullptr;
		auto& Plans = Binding.Plans;
		for (int32 I = 0; I < Plans.Num(); ++I)
		{
			if (Plans[I]->Matches(Type))
			{
				if (I) Plans.Swap(0, I);
				return Plans[0].Get();
			}
		}
		if (!Owner->GeneratedClass || !Type->IsChildOf(Owner->GeneratedClass)) return nullptr;
		TSharedPtr<FClingDispatchPlan> Plan = MakeShared<FClingDispatchPlan>();
		for (UClass* C = Type; C && !C->HasAnyClassFlags(CLASS_Native); C = C->GetSuperClass())
		{
			const auto* Script = Cast<UClingScriptBlueprintGeneratedClass>(C);
			auto* BP = Cast<UClingScriptBlueprint>(C->ClassGeneratedBy);
			if (!Script || !BP || !BP->bNativeMethod || BP->GeneratedClass != C || BP->bBeingCompiled ||
				C->HasAnyClassFlags(CLASS_NewerVersionExists)) return nullptr;
			const auto* Active = BP->ActiveBinding();
			if (!Active || !Active->Layout || !Script->UsesLayout(*Active->Layout)) return nullptr;
			Plan->Chain.Add(FClass{C, BP, Active->Generation, Script->GetCppLayout()->Generation});
		}
		if (Plan->Chain.IsEmpty()) return nullptr;
		CLING_SLOT_COUNT(Plans);
		Plan->Slots.Reserve(Binding.DispatchNames.Num());
		for (FName Name : Binding.DispatchNames)
			Plan->Slots.Add(Plan->Resolve(Owner, Name, Binding, Object));
		Plans.RemoveAllSwap([Type](const auto& P)
		{
			return !P->Chain[0].Class.IsValid() || P->Chain[0].Class.Get() == Type;
		}, EAllowShrinking::No);
		constexpr int32 MaxReceiverClasses = 4;
		if (Plans.Num() == MaxReceiverClasses) Plans.Pop(EAllowShrinking::No);
		Plans.Insert(MoveTemp(Plan), 0);
		return Plans[0].Get();
	}

	bool Read(const FRoute& Route, FResolved& Out) const
	{
		const UFunction* Function = Route.Function.Get();
		if (!Function || !Chain.IsValidIndex(Route.ClassIndex)) return false;
		const auto& Stamp = Chain[Route.ClassIndex];
		if (Function->GetOuter() != Stamp.Class.Get()) return false;
		const auto* Owner = Stamp.Asset.Get();
		const auto* Target = Owner ? Owner->ActiveBinding() : nullptr;
		if (!Target || Target->Generation != Stamp.Generation || !Target->Entries.IsValidIndex(Route.EntryIndex)) return false;
		Out = {Owner, Stamp.Generation, Route.EntryIndex};
		return true;
	}

	// Resolve from the declared owner's table, even for an imported interface.
	// Return false only if nothing ran. An invocation error must not run K2 a second time.
	static bool TryInvoke(const UClingScriptBlueprint* Owner, const FBinding& Binding, UObject* Receiver,
		int32 Slot, void** Args, void* Out, FString& Error, bool bPeer)
	{
		if (!ClingScriptMethod::UseSlots || !Binding.DispatchNames.IsValidIndex(Slot)) return false;
		const auto* Plan = Get(Owner, Binding, Receiver);
		FResolved Callee{};
		if (!Plan || !Plan->Read(Plan->Slots[Slot], Callee)) return false;
		const auto* Current = Callee.Owner->ActiveBinding();
		if (!Current || Current->Generation != Callee.Generation || !Current->Entries.IsValidIndex(Callee.EntryIndex))
			return false;
		const auto& Entry = Current->Entries[Callee.EntryIndex];
		const auto& Snapshots = Plan->Slots[Slot].Snapshots;
		struct alignas(FVector) FPlainInput { uint8 Storage[sizeof(FVector)]; };
		TArray<FPlainInput, TInlineAllocator<2>> Values;
		ClingScriptMethod::FAddresses Addresses;
		if (!Snapshots.IsEmpty())
		{
			Addresses.Append(Args, Entry.Signature.Parameters.Num());
			Values.SetNumUninitialized(Snapshots.Num());
			for (int32 I = 0; I < Snapshots.Num(); ++I)
			{
				const auto& Copy = Snapshots[I];
				FMemory::Memcpy(Values[I].Storage, Args[Copy.Key], Copy.Value);
				Addresses[Copy.Key] = Values[I].Storage;
			}
			Args = Addresses.GetData();
		}
		if (bPeer) { CLING_SLOT_COUNT(PeerSlots); }
		else { CLING_SLOT_COUNT(Slots); }
		// Recursive calls can evict this plan. No cache entry is used past this point.
		if (!Callee.Owner->InvokeNative(Receiver, *Current, Entry, Args, Out, Error) && Error.IsEmpty())
			Error = TEXT("Failed to dispatch the selected script implementation.");
		return true;
	}

	// Explicit Super uses the declared parent, not the most-derived route.
	// ResolveInterface has already validated the complete accepted interface.
	void RememberParent(const TArray<FResolved>& Methods)
	{
		bParentReady = false;
		ParentSlots.Reset();
		for (const auto& Callee : Methods)
		{
			const auto* Binding = Callee.Owner->ActiveBinding();
			if (!Binding || Binding->Generation != Callee.Generation || !Binding->Entries.IsValidIndex(Callee.EntryIndex)) return;
			const auto& Signature = Binding->Entries[Callee.EntryIndex].Signature;
			if (!Eligible(Signature)) return;
			const int32 I = Chain.IndexOfByPredicate([&](const FClass& C){ return C.Asset.Get() == Callee.Owner; });
			const FName Name(*Signature.Name);
			UFunction* Function = Callee.Owner->GeneratedClass->FindFunctionByName(Name);
			if (I == INDEX_NONE || !Function) return;
			ParentSlots.Add(FRoute{I, Callee.EntryIndex, Function, {}});
		}
		bParentReady = true;
	}

	bool ReadParent(TArray<FResolved>& Out) const
	{
		if (!bParentReady) return false;
		for (const auto& Route : ParentSlots)
		{
			FResolved Target{};
			if (!Read(Route, Target)) { Out.Reset(); return false; }
			Out.Add(Target);
		}
		return true;
	}
};

// Both a Blueprint frame and a native caller pass pointers to initialized
// values. The single exception is a borrowed script parameter: it is the
// actual UObject, never a pointer to some other DLL's C++ adapter.
bool UClingScriptBlueprint::InvokeNative(UObject* Instance, const FClingMethodBinding& Active,
	const FClingMethodBinding::FEntry& Entry, void** Inputs, void* Result, FString& Error) const
{
	if (!IsInGameThread() || !IsValid(Instance) || !Entry.Invoke || !Error.IsEmpty()) return false;
	// Explicit Super and native helper calls may not re-enter K2.
	static IConsoleVariable* RecurseLimit = IConsoleManager::Get().FindConsoleVariable(TEXT("bp.ScriptRecurseLimit"));
	const int32 Limit = RecurseLimit ? RecurseLimit->GetInt() : 0;
	if (Limit > 0 && ClingScriptMethod::DispatchDepth + 1 >= Limit)
	{
		Error = FString::Printf(TEXT("Script Blueprint recursion limit (%d) reached in %s."), Limit, *Entry.Signature.Name);
		return false;
	}
	CLING_SLOT_COUNT(NativeCalls);
	TGuardValue<int32> InCall(ClingScriptMethod::DispatchDepth, ClingScriptMethod::DispatchDepth + 1);
	const auto& Params = Entry.Signature.Parameters;
	if (!ClingScriptMethod::HasStorage(*this, Active, Instance))
	{
		Error = TEXT("The live object no longer matches its C++ class. Compile ") + GetPathName();
		return false;
	}
	// NewObject<T>(), Cast<T>() and an external template can obtain an
	// imported object without passing a script parameter through the bridge.
	// Reject stale offsets *before* entering user code, even on those paths.
	for (const auto& Import : Active.ClassImports)
	{
		const auto* Target = Import.Value.Get();
		const auto* Expected = Active.ImportedLayouts.Find(Import.Key);
		const auto* Actual = IsValid(Target) ? Cast<UClingScriptBlueprintGeneratedClass>(Target->GeneratedClass) : nullptr;
		if (!Expected || !*Expected || !Actual || !Actual->GetCppLayout() ||
			!Actual->UsesLayout(*Actual->GetCppLayout()) || !Actual->GetCppLayout()->CanReadAs(**Expected))
		{
			Error = TEXT("Changed Script Blueprint layout. Recompile ") + GetPathName() + TEXT(" after updating ") + Import.Key;
			return false;
		}
	}
	// Validate before even a direct field access. Native parameters and Super
	// are actual class pointers. Resolved entries never escape this invocation.
	struct FTarget
	{
		const UClingScriptBlueprint* Owner = nullptr;
		UObject* Object = nullptr;
		const FClingMethodInterface* API = nullptr;
		TArray<FResolvedMethod> Methods;
	};
	struct FContext
	{
		const UClingScriptBlueprint* Owner;
		const FClingMethodBinding& Binding;
		UObject* Object;
		FString& Error;
		TArray<FTarget, TInlineAllocator<2>> Targets;
		// A generated forwarding body passes the same TEXT literal each time.
		// This hint lives in this call frame only. An index survives TArray growth.
		const TCHAR* LastKey = nullptr;
		int32 LastTarget = INDEX_NONE;

		bool Bind(UObject* Target, const FClingMethodInterface* API)
		{
			if (!API || !IsValid(Target))
			{
				Error = TEXT("Invalid Script Blueprint argument.");
				return false;
			}
			for (const auto& Item : Targets) if (Item.API == API && Item.Object == Target) return true;
			for (UClass* Class = Target->GetClass(); Class; Class = Class->GetSuperClass())
			{
				auto* Script = Cast<UClingScriptBlueprint>(Class->ClassGeneratedBy);
				if (Script && Script->GeneratedClass == Class && Script->GetPathName() == API->AssetPath)
				{
					FTarget& Out = Targets.AddDefaulted_GetRef();
					Out.Object = Target;
					Out.Owner = Script;
					Out.API = API;
					FClingDispatchPlan* Plan = nullptr;
					if (ClingScriptMethod::UseSlots && Target == Object && API == &Binding.Parent &&
						API->Fields.IsEmpty() && Binding.ClassImports.IsEmpty())
					{
						Plan = FClingDispatchPlan::Get(Owner, Binding, Target);
						if (Plan && Plan->ReadParent(Out.Methods)) return true;
					}
					if (API == &Binding.Parent) CLING_SLOT_COUNT(ParentChecks);
					if (!Script->ResolveInterface(Target, *API, Binding, Out.Methods, Error)) return false;
					if (Plan) Plan->RememberParent(Out.Methods);
					return true;
				}
			}
			Error = TEXT("Cannot bind the script parameter ") + API->Type;
			return false;
		}

		const FTarget* Bound(UObject* Receiver, const TCHAR* Key)
		{
			if (Key == LastKey && Targets.IsValidIndex(LastTarget) && Targets[LastTarget].Object == Receiver)
				return &Targets[LastTarget];
			const auto& Parent = Binding.Parent;
			const auto* API = Receiver == Object && !Parent.AssetPath.IsEmpty() && Parent.Type + TEXT("*") == Key
				? &Parent : Binding.Interfaces.Find(Key);
			if (!Bind(Receiver, API)) return nullptr;
			LastKey = Key;
			LastTarget = Targets.IndexOfByPredicate([&](const auto& T) { return T.API == API && T.Object == Receiver; });
			return Targets.IsValidIndex(LastTarget) ? &Targets[LastTarget] : nullptr;
		}
	};
	FContext Context{this, Active, Instance, Error, {}};
	for (int32 I = 0; I < Params.Num(); ++I)
	{
		const auto& Param = Params[I];
		if (!Param.ScriptPath.IsEmpty() && Inputs[I] &&
			!Context.Bind(static_cast<UObject*>(Inputs[I]), Active.Interfaces.Find(Param.Type))) return false;
	}
	if (!Active.Parent.AssetPath.IsEmpty() && (!Active.Parent.Fields.IsEmpty() || !Active.Parent.Methods.IsEmpty()) &&
		!Context.Bind(Instance, &Active.Parent)) return false;
	FClingMethodCall Call{&Context, [](void* Raw, UObject* Object, const TCHAR* Key, uint32 Slot, void** Args, void* Out)
	{
		auto& Self = *static_cast<FContext*>(Raw);
		if (!Self.Error.IsEmpty()) return;
		if (Slot == ~0u || Slot == ~1u)
		{
			const TCHAR* Name = *static_cast<const TCHAR* const*>(Args[0]);
			const auto* Ref = Name ? Self.Owner->ScriptAssets.Find(FName(Name, FNAME_Find)) : nullptr;
			if (Ref && Ref->bGeneratedClass == (Slot == ~1u)) *static_cast<FSoftObjectPath*>(Out) = Ref->Target;
			return;
		}
		if (Slot == ~2u)
		{
			auto Resolve = [&](const UClingScriptBlueprint* Asset) -> UClass*
			{
				for (UClass* C = Asset ? Asset->GeneratedClass.Get() : nullptr; C; C = C->GetSuperClass())
				{
					const auto* BP = Cast<UClingScriptBlueprint>(C->ClassGeneratedBy);
					if (!BP || BP->GeneratedClass != C || C->HasAnyClassFlags(CLASS_NewerVersionExists)) return nullptr;
					const auto* ActiveClass = Cast<UClingScriptBlueprintGeneratedClass>(C);
					if (ActiveClass && ActiveClass->GetCppLayout() && ActiveClass->GetCppLayout()->Type + TEXT("*") == Key) return C;
					if (ClingScriptMethod::ClassName(C) + TEXT("*") == Key) return C;
				}
				return nullptr;
			};
			UClass* Class = Resolve(Self.Owner);
			if (!Class)
			{
				for (const auto& Pair : Self.Binding.ClassImports)
					if ((Class = Resolve(Pair.Value.Get()))) break;
			}
			if (!Class) Self.Error = TEXT("Invalidated Script Blueprint StaticClass target.");
			*static_cast<UClass**>(Out) = Class;
			return;
		}
		if (!IsValid(Object)) { Self.Error = TEXT("Invalidated Script Blueprint call target."); return; }
		if (Key)
		{
			const auto* Target = Self.Bound(Object, Key);
			if (!Self.Error.IsEmpty()) return;
			if (!Target || Slot >= uint32(Target->Methods.Num()))
			{
				Self.Error = TEXT("Invalid Script Blueprint method slot.");
				return;
			}
			const bool bSuper = Target->API == &Self.Binding.Parent;
			if (bSuper) CLING_SLOT_COUNT(Super);
			const auto Callee = Target->Methods[Slot];
			const auto* Current = Callee.Owner->ActiveBinding();
			if (!Current || Current->Generation != Callee.Generation || !Current->Entries.IsValidIndex(Callee.EntryIndex))
			{
				Self.Error = TEXT("The script target has changed during the call.");
				return;
			}
			const auto& Method = Current->Entries[Callee.EntryIndex];
			if (!bSuper && !Method.Signature.IsCppOnly())
			{
				if (!FClingDispatchPlan::TryInvoke(Callee.Owner, *Current, Object,
					Method.DispatchSlot, Args, Out, Self.Error, true))
					ClingScriptMethod::CallPublic(Object, *Callee.Owner, *Current, Method.Signature, Args, Out, Self.Error);
			}
			else
				Callee.Owner->InvokeNative(Object, *Current, Method, Args, Out, Self.Error);
			return;
		}
		if (Slot >= uint32(Self.Binding.DispatchNames.Num()))
		{
			Self.Error = TEXT("Invalid Script Blueprint method slot.");
			return;
		}
		if (FClingDispatchPlan::TryInvoke(Self.Owner, Self.Binding,
			Object, int32(Slot), Args, Out, Self.Error, Object != Self.Object)) return;
		const FName Name = Self.Binding.DispatchNames[Slot];
		const auto* Local = Self.Binding.FindEntry(Name);
		const auto* Method = Local ? &Local->Signature : Self.Binding.Parent.Methods.FindByPredicate(
			[&](const auto& M) { return FName(*M.Name) == Name; });
		if (!Method || Method->IsCppOnly()) { Self.Error = TEXT("Missing reflected method ") + Name.ToString(); return; }
		ClingScriptMethod::CallPublic(Object, *Self.Owner, Self.Binding, *Method, Args, Out, Self.Error);
	}};
	Entry.Invoke(Instance, &Call, Inputs, Result);
	return Error.IsEmpty();
}

bool UClingScriptBlueprint::InvokeMethodFrame(UObject* Instance, UFunction* Function, TConstArrayView<FProperty*> Properties,
	TArrayView<void*> Values, FString& Error) const
{
	if (!IsInGameThread() || !bNativeMethod || !GeneratedClass || !IsValid(Instance) || !Instance->IsA(GeneratedClass) ||
		!Function || Function->GetOuterUClass() != GeneratedClass ||
		GeneratedClass->FindFunctionByName(Function->GetFName()) != Function) return false;
	const auto* Active = ActiveBinding();
	const auto* Entry = Active ? Active->FindEntry(Function->GetFName()) : nullptr;
	if (!Entry)
	{
		Error = TEXT("No compatible implementation. Compile the Script Blueprint in the Editor.");
		return false;
	}
	const auto& Signature = Entry->Signature;
	if (Signature.IsCppOnly())
	{
		Error = TEXT("A C++ helper cannot be called by a Blueprint frame.");
		return false;
	}
	if (!ClingScriptMethod::CheckFunction(*Active, Signature, Function, Error)) return false;
	if (Properties.Num() != Function->NumParms || Values.Num() != Function->NumParms) return false;

	// K2 passes live input slots and initialized result temporaries. Do not
	// assume the byte layout or the ordering of a ProcessEvent parameter blob.
	TArray<UObject*, TInlineAllocator<8>> Objects;
	for (int32 I = 0; I < Properties.Num(); ++I)
	{
		const auto* Param = I < Signature.Parameters.Num() ? &Signature.Parameters[I] : nullptr;
		FProperty* Actual = Properties[I];
		FProperty* Expected = Param ? FindFProperty<FProperty>(Function, FName(*Param->Name)) : Function->GetReturnProperty();
		const bool bInput = Param && !Param->IsOutput();
		if (!Expected || !Actual || !Values[I] || Actual->GetOwnerStruct() != Function ||
			(bInput ? Actual != Expected : Actual->HasAnyPropertyFlags(CPF_Parm)) ||
			!Actual->SameType(Expected) || Actual->GetSize() != Expected->GetSize() ||
			!IsAligned(Values[I], Actual->GetMinAlignment()))
		{
			Error = FString::Printf(TEXT("Invalid K2 frame at argument %d (%s, expected %s)."),
				I, Actual ? *Actual->GetName() : TEXT("missing"), Expected ? *Expected->GetName() : TEXT("missing"));
			return false;
		}
		// A UE object slot may contain a handle. Read/write it through the
		// property API instead of treating an unresolved TObjectPtr as a raw pointer.
		if ((Param ? Param->Type : Signature.Type).EndsWith(TEXT("*")))
		{
			if (Objects.IsEmpty()) Objects.SetNumZeroed(Properties.Num());
			Objects[I] = CastFieldChecked<FObjectProperty>(Actual)->GetObjectPropertyValue(Values[I]);
		}
	}
	ClingScriptMethod::FAddresses Args;
	for (int32 I = 0; I < Values.Num(); ++I)
	{
		const auto* Param = I < Signature.Parameters.Num() ? &Signature.Parameters[I] : nullptr;
		if (Param && !Param->ScriptPath.IsEmpty()) Args.Add(Objects[I]);
		else Args.Add((Param ? Param->Type : Signature.Type).EndsWith(TEXT("*")) ? &Objects[I] : Values[I]);
	}
	void* Result = Signature.HasReturn() ? Args.Last() : nullptr;
	if (!InvokeNative(Instance, *Active, *Entry, Args.GetData(), Result, Error)) return false;
	for (int32 I = 0; I < Objects.Num(); ++I)
	{
		if (Args[I] != Values[I] && (I == Signature.Parameters.Num() || Signature.Parameters[I].IsMutable()))
			CastFieldChecked<FObjectProperty>(Properties[I])->SetObjectPropertyValue(Values[I], Objects[I]);
	}
	return true;
}
#endif

DEFINE_FUNCTION(UClingBlueprintFunctionLibrary::execInvokeClingFrame)
{
	TArray<FProperty*, TInlineAllocator<16>> Properties;
	TArray<void*, TInlineAllocator<16>> Values;
	while (Stack.Code && *Stack.Code != EX_EndFunctionParms)
	{
		// Generated nodes use local variables only. A literal or expression
		// would require a result buffer and is not an addressable slot.
		if ((*Stack.Code != EX_LocalVariable && *Stack.Code != EX_LocalOutVariable) ||
			!Stack.Node || Properties.Num() >= Stack.Node->NumParms)
		{
			Stack.bAbortingExecution = true;
			UE_LOG(LogTemp, Warning, TEXT("Unexpected Script Blueprint frame for %s (token %u, argument %d)."),
				*GetNameSafe(Stack.Node), uint32(*Stack.Code), Properties.Num());
			return;
		}
		Stack.MostRecentProperty = nullptr;
		Stack.MostRecentPropertyAddress = nullptr;
		Stack.Step(Stack.Object, nullptr);
		Properties.Add(Stack.MostRecentProperty);
		Values.Add(Stack.MostRecentPropertyAddress);
	}
	P_FINISH;
	P_NATIVE_BEGIN;
	FString Error;
#if WITH_EDITOR
	if (IsInGameThread() && Stack.Node)
	{
		CLING_SLOT_COUNT(Frames);
		UClingScriptBlueprint* Owner = Cast<UClingScriptBlueprint>(Stack.Node->GetOuterUClass()->ClassGeneratedBy);
		if (Owner && Owner->InvokeMethodFrame(Stack.Object, Stack.Node, Properties, Values, Error)) return;
		if (ClingScriptMethod::FrameError)
		{
			*ClingScriptMethod::FrameError = Error.IsEmpty() ? FString(TEXT("Invalid Script Blueprint frame.")) : Error;
			return;
		}
	}
#endif
	UE_LOG(LogTemp, Warning, TEXT("Script Blueprint %s: %s"), *GetNameSafe(Stack.Node),
		Error.IsEmpty() ? TEXT("Incompatible or unavailable method frame.") : *Error);
	P_NATIVE_END;
}

#undef CLING_SLOT_COUNT

int32 UClingBlueprintFunctionLibrary::InvokeClingMethod(UObject* Receiver, int32 Value)
{
	return InvokeClingNamedMethod(Receiver, TEXT("Evaluate"), Value);
}

int32 UClingBlueprintFunctionLibrary::InvokeClingNamedMethod(UObject* Receiver, FName MethodName, int32 Value)
{
#if WITH_EDITOR
	if (IsInGameThread() && IsValid(Receiver))
	{
		for (UClass* Class = Receiver->GetClass(); Class; Class = Class->GetSuperClass())
		{
			auto* Owner = Cast<UClingScriptBlueprint>(Class->ClassGeneratedBy);
			if (!Owner || !Owner->bNativeMethod) continue;
			int32 Result = 0;
			if (Owner->InvokeNamedMethod(Receiver, MethodName, Value, Result)) return Result;
		}
	}
#endif
	UE_LOG(LogTemp, Warning, TEXT("No compatible implementation for %s. Compile the Script Blueprint in the Editor."), *MethodName.ToString());
	return 0;
}
