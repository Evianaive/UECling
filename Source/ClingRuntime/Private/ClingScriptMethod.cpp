#include "ClingScriptBlueprint.h"
#include "ClingCompileTrace.h"
#include "Algo/AllOf.h"
#include "ClingMethodBuild.h"
#include "ClingBlueprintFunctionLibrary.h"
#include "ClingInterpreterSession.h"
#include "HAL/IConsoleManager.h"
#include "UObject/UnrealType.h"
#include "UObject/StructOnScope.h"

#if WITH_EDITOR
namespace ClingScriptMethod
{
// Both the bindings and live Blueprint properties are game-thread only. This
// includes re-entrant editor operations from a callback into script code.
static int32 DispatchDepth = 0;
// ProcessEvent cannot return a bridge failure. Scope it to the synchronous call.
static FString* FrameError = nullptr;

// Kept in sync with the generated Win64 bridge, including its layout check.
// No pointer to this record survives the synchronous call.
struct FPeer
{
	UObject* Object;
	void** Fields;
	void* Context;
	void (*Dispatch)(void*, uint32, void**, void*);
};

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

static FString TypeOf(const FProperty* P, const FClingMethodBinding* Binding, bool bStored = false)
{
	if (!P || P->ArrayDim != 1) return {};
	FString Type;
	if (CastField<FIntProperty>(P)) Type = TEXT("int32");
	else if (CastField<FInt64Property>(P)) Type = TEXT("int64");
	else if (CastField<FFloatProperty>(P)) Type = TEXT("float");
	else if (CastField<FDoubleProperty>(P)) Type = TEXT("double");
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
		Type = TEXT("TSubclassOf<") + ClassName(Class->MetaClass) + TEXT(">");
	else if (const auto* SoftClass = CastField<FSoftClassProperty>(P))
		Type = TEXT("TSoftClassPtr<") + ClassName(SoftClass->MetaClass) + TEXT(">");
	else if (const auto* SoftObject = CastField<FSoftObjectProperty>(P))
		Type = TEXT("TSoftObjectPtr<") + ClassName(SoftObject->PropertyClass) + TEXT(">");
	else if (const auto* Object = CastField<FObjectProperty>(P))
		Type = bStored ? TEXT("TObjectPtr<") + ClassName(Object->PropertyClass) + TEXT(">") : ClassName(Object->PropertyClass) + TEXT("*");
	else if (const auto* Array = CastField<FArrayProperty>(P))
		Type = TEXT("TArray<") + TypeOf(Array->Inner, Binding, true) + TEXT(">");
	else if (const auto* Set = CastField<FSetProperty>(P))
		Type = TEXT("TSet<") + TypeOf(Set->ElementProp, Binding, true) + TEXT(">");
	else if (const auto* Map = CastField<FMapProperty>(P))
		Type = TEXT("TMap<") + TypeOf(Map->KeyProp, Binding, true) + TEXT(", ") + TypeOf(Map->ValueProp, Binding, true) + TEXT(">");

	if (!Binding) return Type;
	const FIntPoint* Layout = Binding->Layouts.Find(Type);
	if (!Layout || Layout->X != P->GetSize() || Layout->Y != P->GetMinAlignment()) return {};
	return Type;
}

static FString NativeField(const FProperty* P, const FClingMethodBinding* Binding = nullptr)
{
	if (!P || !P->HasAnyPropertyFlags(CPF_BlueprintVisible) || P->HasAnyPropertyFlags(CPF_BlueprintReadOnly)) return {};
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
			TypeOf(P, &Binding) != Type)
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

static bool GetFields(const UClingScriptBlueprint& Asset, const FClingMethodBinding& Active, UObject* Instance, FAddresses& Addresses)
{
	if (Active.Fields.Num() != Asset.NewVariables.Num()) return false;
	for (int32 Index = 0; Index < Active.Fields.Num(); ++Index)
	{
		const auto& Field = Active.Fields[Index];
		if (Field.Key != Asset.NewVariables[Index].VarName) return false;
		FProperty* Property = FindFProperty<FProperty>(Instance->GetClass(), Field.Key);
		if (!Property || Property->GetOwnerClass() != Asset.GeneratedClass || NativeField(Property, &Active) != Field.Value)
			return false;
		Addresses.Add(Property->ContainerPtrToValuePtr<void>(Instance));
	}
	return true;
}
}

bool UClingScriptBlueprint::CanCompileMethods(FString& Error)
{
	if (IsInGameThread() && ClingScriptMethod::DispatchDepth == 0) return true;
	Error = TEXT("Compile on the game thread after all Script Blueprint calls have returned.");
	return false;
}

bool UClingScriptBlueprint::CompileMethod(FString& Error)
{
	check(IsInGameThread());
	Error.Reset();
	if (!MethodDocument.IsEmpty() || bHasMethodDraft)
	{
		Error = TEXT("Use the document compiler for a multi-method Script Blueprint.");
		return false;
	}
	if (!bNativeMethod || !GeneratedClass || Status == BS_Error || SourceCode.TrimStartAndEnd().IsEmpty())
	{
		Error = TEXT("Compile the Blueprint and supply an Evaluate body first.");
		return false;
	}
	FClingMethodProgram Program;
	for (const FBPVariableDescription& Var : NewVariables)
	{
		FProperty* Field = FindFProperty<FProperty>(GeneratedClass, Var.VarName);
		const FString Type = ClingScriptMethod::NativeField(Field);
		if (Type.IsEmpty() || Field->GetOwnerClass() != GeneratedClass)
		{
			Error = FString::Printf(TEXT("Unsupported or missing Blueprint property: %s"), *Var.VarName.ToString());
			return false;
		}
		Program.Fields.Emplace(Var.VarName.ToString(), Type);
	}
	Program.Methods.Emplace(FClingMethodSignature::Legacy(TEXT("Evaluate")), SourceCode, 1);
	FClingMethodBinding Candidate;
	if (!PrepareMethods(Program, Candidate, Error)) return false;
	Candidate.Revision = MethodRevision;
	return PublishMethods(MoveTemp(Candidate), Error);
}

bool UClingScriptBlueprint::GenerateMethodSource(const FClingMethodProgram& Program, FClingMethodSource& Output, FString& Error) const
{
	check(IsInGameThread());
	Error.Reset();
	Output = {};
	if (!bNativeMethod)
	{
		Error = TEXT("This asset does not use Script Blueprint methods.");
		return false;
	}
	// C++ const on a reference member alone doesn't protect its referent.
	// Compile read-only bodies on a base view exposing only const references.
	// The mutable view supplies writable fields over the same UE storage.
	FString Members, ReadMembers, Init;
	int32 FieldIndex = 0;
	for (const auto& Field : Program.Fields)
	{
		ReadMembers += FString::Printf(TEXT("    const %s& %s;\n"), *Field.Value, *Field.Key);
		Members += FString::Printf(TEXT("    %s& %s;\n"), *Field.Value, *Field.Key);
		Init += FString::Printf(TEXT(", *static_cast<%s*>(Fields[%d])"), *Field.Value, FieldIndex++);
	}

	// Parameter names and types are already checked by the document reader.
	// Reflected methods have separate public and exact (frame) entry points.
	auto& Types = Output.Types;
	auto& NativeTypes = Output.NativeTypes;
	const auto Collect = [&](const FClingMethodSignature& Signature)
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
		// Borrowed script parameters cross this boundary as UObjects. The local
		// view may be an alias for FClingMethodView when a caller passes this.
		for (const auto& P : Signature.Parameters)
			if (!Signature.IsCppOnly() || P.ScriptPath.IsEmpty()) Add(P.Type);
	};
	FString Interfaces, Conversions;
	// Only native peer results use this ABI. A Blueprint frame already supplies
	// a live value. V3 adds the self-dispatch slot to every exported call.
	const bool bHasParent = !Program.Parent.AssetPath.IsEmpty();
	const bool bHasPeers = bHasParent || !Program.Interfaces.IsEmpty();
	if (bHasPeers || Program.Methods.ContainsByPredicate([](const auto& M)
		{ return M.IsCppOnly() && M.HasCallFrame() && M.HasReturn(); }))
	{
		Interfaces += TEXT("\nstruct FClingPeerSlot { void* Storage; void* Value; };\n");
	}
	if (bHasPeers)
	{
		// The dispatch callback has already recorded a failure if a value is
		// missing. Unwind inside this cell, never through the host or another DLL.
		Interfaces += TEXT("struct FClingMissingResult final {};\n")
			TEXT("template<class T> struct TClingPeerResult final {\n")
			TEXT("    alignas(T) unsigned char Storage[sizeof(T)];\n")
			TEXT("    FClingPeerSlot Slot{Storage, nullptr};\n")
			TEXT("    TClingPeerResult() = default;\n")
			TEXT("    TClingPeerResult(const TClingPeerResult&) = delete;\n")
			TEXT("    TClingPeerResult& operator=(const TClingPeerResult&) = delete;\n")
			TEXT("    ~TClingPeerResult() { if (Slot.Value) static_cast<T*>(Slot.Value)->~T(); }\n")
			TEXT("    T Take() {\n")
			TEXT("#if defined(__cpp_exceptions) || defined(_CPPUNWIND)\n")
			TEXT("        if (!Slot.Value) throw FClingMissingResult{};\n")
			TEXT("        return static_cast<T&&>(*static_cast<T*>(Slot.Value));\n")
			TEXT("#else\n")
			TEXT("        static_assert(sizeof(T) == 0, \"Cross-script native value returns require exception support in this cell. Use an output parameter.\");\n")
			TEXT("#endif\n")
			TEXT("    }\n")
			TEXT("};\n");
	}
	FString Bases, ReadBase, WriteBase, ReadInit, WriteInit, ReadUsing, WriteUsing;
	Interfaces += TEXT("\nstruct FClingPeer { UObject* Object; void** Fields; void* Context; void (*Dispatch)(void*, unsigned, void**, void*); };\n");
	Types.Add(TEXT("FClingPeer"));
	// A cached DLL can be shared by multiple assets. Resolve the lexical class
	// through the synchronous call frame, never through a DLL-global UObject.
	const bool bClassLookup = Program.Methods.ContainsByPredicate([](const auto& Method)
	{
		return Method.Body.Contains(TEXT("StaticClass"), ESearchCase::CaseSensitive) ||
			Method.CppSignature.Contains(TEXT("StaticClass"), ESearchCase::CaseSensitive);
	});
	Output.bClassLookup = bClassLookup;
	const FString Prefix = ParentClass ? FString(ParentClass->GetPrefixCPP()) : FString(TEXT("U"));
	const FString Own = Prefix + GetName();
	const FString Local = Prefix + TEXT("Script");
	if (bClassLookup)
	{
		if (Program.Interfaces.Contains(Local + TEXT("*")))
		{
			Error = TEXT("A Script Blueprint import conflicts with the local class name: ") + Local;
			return false;
		}
		Interfaces += TEXT(
			"static thread_local const FClingPeer* UEClingClassContext = nullptr;\n"
			"struct FClingClassScope final {\n"
			"    const FClingPeer* Previous;\n"
			"    explicit FClingClassScope(const FClingPeer* Current) : Previous(UEClingClassContext) { UEClingClassContext = Current; }\n"
			"    ~FClingClassScope() { UEClingClassContext = Previous; }\n"
			"};\n"
			"static UClass* UEClingResolveClass(unsigned Slot, const TCHAR* Key = nullptr) {\n"
			"    UClass* Result = nullptr;\n"
			"    void* Arg = &Key;\n"
			"    if (UEClingClassContext) UEClingClassContext->Dispatch(UEClingClassContext->Context, Slot, &Arg, &Result);\n"
			"    return Result;\n"
			"}\n"
			"struct FClingMethodView;\nusing ") + Local + TEXT(" = FClingMethodView;\n");
		// In a const body the writable view is still incomplete. Look up
		// class-qualified calls in the current view, including in lambdas.
		auto NameView = [&](const FString& Alias)
		{
			ReadMembers += TEXT("    using ") + Alias + TEXT(" = FClingReadView;\n");
			Members += TEXT("    using ") + Alias + TEXT(" = FClingMethodView;\n");
		};
		NameView(Local);
		if (Local != Own && Algo::AllOf(Own, [](TCHAR C) { return FChar::IsAlnum(C) || C == '_'; }))
		{
			Interfaces += TEXT("using ") + Own + TEXT(" = FClingMethodView;\n");
			NameView(Own);
		}
		if (!bHasParent)
			Interfaces += TEXT("struct FClingSuper { static UClass* StaticClass() { return ::UEClingResolveClass(~3u); } };\n");
	}
	if (bHasPeers)
	{
		TSet<FString> Forward;
		for (const auto& Pair : Program.Interfaces) Forward.Add(Pair.Value.Type);
		for (const auto& Type : Forward) Interfaces += TEXT("class ") + Type + TEXT(";\n");
		// Use an alias only for the private method view in this translation
		// unit. A reciprocal declaration can then take 'this' without a cast.
		if (Program.Interfaces.Contains(Own + TEXT("*")))
		{
			Error = TEXT("A Script Blueprint import shares the name of the receiver: ") + Own;
			return false;
		}
		auto ForwardReceiver = [&](const FClingMethodInterface& API)
		{
			for (const auto& Method : API.Methods)
			{
				if (Method.Parameters.ContainsByPredicate([&](const auto& P) { return P.ScriptPath == GetPathName(); }))
					Forward.Add(Own);
			}
		};
		for (const auto& Pair : Program.Interfaces) ForwardReceiver(Pair.Value);
		if (bHasParent) ForwardReceiver(Program.Parent);
		if (!bClassLookup && Forward.Contains(Own))
			Interfaces += TEXT("struct FClingMethodView;\nusing ") + Own + TEXT(" = FClingMethodView;\n");
		for (const auto& Type : Forward)
		{
			const FString Head = TEXT("[[maybe_unused]] static UObject* ClingPeerObject(") + Type + TEXT("* Peer)");
			Interfaces += Head + TEXT(";\n");
			Conversions += Head + TEXT(" { return Peer ? Peer->Self : nullptr; }\n");
		}
		for (const auto& Pair : Program.Interfaces)
		{
			Interfaces += Pair.Value.Header(false, FClingMethodInterface::EView::Peer, bClassLookup);
			for (const auto& Field : Pair.Value.Fields) ClingScriptMethod::CollectType(Field.Value, Types);
			for (const auto& Exposed : Pair.Value.Methods) Collect(Exposed);
		}
		if (bHasParent)
		{
			// Both base views borrow the same UObject. The read-only view
			// has no route to mutable fields or non-const parent methods.
			using EView = FClingMethodInterface::EView;
			Bases = Program.Parent.Header(false, EView::ReadBase, bClassLookup) +
				Program.Parent.Header(false, EView::WriteBase, bClassLookup);
			ReadBase = TEXT(" : FClingSuperRead");
			WriteBase = TEXT(", FClingSuper");
			ReadUsing = TEXT("    using Super = FClingSuperRead;\n");
			WriteUsing = TEXT("    using Super = FClingSuper;\n");
			ReadInit = WriteInit = TEXT("{ClingBase}, ");
			for (const auto& Field : Program.Parent.Fields)
			{
				ClingScriptMethod::CollectType(Field.Value, Types);
				WriteUsing += TEXT("    using FClingSuper::") + Field.Key + TEXT(";\n");
			}
			for (const auto& Method : Program.Parent.Methods)
			{
				Collect(Method);
				if (Method.IsCppOnly()) WriteUsing += TEXT("    using FClingSuper::") + Method.Name + TEXT(";\n");
			}
		}
	}
	if (bClassLookup)
	{
		if (!bHasParent) ReadUsing += TEXT("    using Super = FClingSuper;\n");
		ReadUsing += TEXT("    static UClass* StaticClass() { return ::UEClingResolveClass(~2u); }\n");
		if (bHasParent) WriteUsing += TEXT("    using FClingReadView::StaticClass;\n");
	}
	FString& Code = Output.Code;
	// The generated interface itself uses UObject and Core types. A bound PCM
	// only makes a module available; the translation unit still has to import it.
	Code = TEXT("#include \"CoreMinimal.h\"\n#include \"UObject/Object.h\"\n");
	const bool bAssetAccess = Program.Methods.ContainsByPredicate([](const auto& Method)
	{
		return Method.Body.Contains(TEXT("ScriptAsset"), ESearchCase::CaseSensitive) ||
			Method.Body.Contains(TEXT("ScriptClass"), ESearchCase::CaseSensitive);
	});
	if (bAssetAccess && !Program.Includes.Contains(TEXT("UObject/SoftObjectPtr.h")))
		Code += TEXT("#include \"UObject/SoftObjectPtr.h\"\n");
	Code += Program.Includes +
		Interfaces + Bases + TEXT("\n#pragma clang diagnostic error \"-Wreturn-type\"\nstruct FClingReadView") +
		ReadBase + TEXT(" {\n    const UObject* const Self;\n    const FClingPeer* UEClingCalls;\n") + ReadUsing + ReadMembers;
	// The reserved high slot numbers cannot denote a method (TArray indices
	// are signed). Keep the V3 call frame and existing source/cache keys for
	// scripts that don't use asset bindings. No asset path or value is baked in.
	if (bAssetAccess)
	{
		Types.AddUnique(TEXT("FSoftObjectPath"));
		Code += TEXT(
			"    FSoftObjectPath UEClingAssetPath(const TCHAR* Key, unsigned Slot) const {\n"
			"        void* Arg = &Key;\n"
			"        FSoftObjectPath Path;\n"
			"        UEClingCalls->Dispatch(UEClingCalls->Context, Slot, &Arg, &Path);\n"
			"        return Path;\n"
			"    }\n"
			"    template<class T> TSoftObjectPtr<T> ScriptAsset(const TCHAR* Key) const {\n"
			"        return TSoftObjectPtr<T>(UEClingAssetPath(Key, ~0u));\n"
			"    }\n"
			"    template<class T> TSoftClassPtr<T> ScriptClass(const TCHAR* Key) const {\n"
			"        return TSoftClassPtr<T>(UEClingAssetPath(Key, ~1u));\n"
			"    }\n");
	}
	FString Writable = TEXT("};\nstruct FClingMethodView final : FClingReadView") + WriteBase +
		TEXT(" {\n    UObject* const Self;\n") + WriteUsing + Members;
	FString Exports;
	auto PublicMethod = [&](const FClingMethodSignature& M)
	{
		const bool bRead = M.bConst || M.bPure;
		FString& View = bRead ? Code : Writable;
		View += TEXT("    ") + M.Declaration(true);
		if (M.bPure && !M.bConst) View += TEXT(" const");
		View += M.ForwardingBody(Output.DispatchNames.Add(FName(*M.Name)), TEXT("UEClingCalls"));
		// Pick the dynamic wrapper over the homonymous writable Super base.
		if (bRead && bHasParent) Writable += TEXT("    using FClingReadView::") + M.Name + TEXT(";\n");
	};
	for (const auto& Inherited : Program.Parent.Methods)
	{
		if (!Inherited.IsCppOnly() && !Program.Methods.ContainsByPredicate(
			[&](const auto& M) { return M.Name == Inherited.Name; })) PublicMethod(Inherited);
	}
	for (const auto& Field : Program.Fields) ClingScriptMethod::CollectType(Field.Value, Types);
	for (const auto& Method : Program.Methods)
	{
		const bool bReadOnly = Method.bConst || Method.bPure;
		FString& View = bReadOnly ? Code : Writable;
		if (Method.IsCppOnly())
		{
			const int32 SignatureLine = Method.DeclarationLine;
			View += FString::Printf(TEXT("\n#line %d \"%s.%s.cpp\"\n%s {\n#line %d \"%s.%s.cpp\"\n"),
				FMath::Max(1, SignatureLine), *GetName(), *Method.Name, *Method.CppSignature,
				Method.Line, *GetName(), *Method.Name);
		}
		else
		{
			PublicMethod(Method);
			FClingMethodSignature Body = Method;
			Body.Name = TEXT("UEClingBody_") + Method.Name;
			for (auto& Param : Body.Parameters) Param.Default.Reset();
			const FString Declaration = Body.Declaration(true) + (Method.bPure && !Method.bConst ? TEXT(" const") : TEXT(""));
			View += FString::Printf(TEXT("    %s {\n#line %d \"%s.%s.cpp\"\n"),
				*Declaration, Method.Line, *GetName(), *Method.Name);
		}
		Output.BodyOffsets.Add(Method.Name, View.Len());
		View += Method.Body;
		View += TEXT("\n    }\n");
		if (!Method.HasCallFrame()) continue;
		Collect(Method);
		const FString Symbol = TEXT("UEClingMethod_") + Method.Name;
		Exports += FString::Printf(TEXT(
			"extern \"C\" __declspec(dllexport) void %s(UObject* Object, void** Fields, void** Args, void* Result) {\n"
			"%s%s    FClingMethodView View{{%sObject, static_cast<const FClingPeer*>(Args[%d])%s}, %sObject%s};\n    "), *Symbol,
			bHasPeers ? TEXT("#if defined(__cpp_exceptions) || defined(_CPPUNWIND)\n    try {\n#endif\n") : TEXT(""),
			bHasParent ? *FString::Printf(TEXT("    auto* ClingBase = static_cast<FClingPeer*>(Args[%d]);\n"), Method.Parameters.Num()) : TEXT(""),
			*ReadInit, Method.Parameters.Num() + int32(bHasParent), *Init, *WriteInit, *Init);
		if (bClassLookup) Exports += TEXT("FClingClassScope ClassScope(View.UEClingCalls);\n    ");
		for (int32 I = 0; I < Method.Parameters.Num(); ++I)
		{
			const auto& Param = Method.Parameters[I];
			if (Param.ScriptPath.IsEmpty()) continue;
			const FString Type = Param.Type.LeftChop(1);
			Exports += FString::Printf(TEXT("auto* Peer%d = static_cast<FClingPeer*>(Args[%d]);\n")
				TEXT("    TOptional<%s> View%d;\n    if (Peer%d) View%d.Emplace(Peer%d);\n    "),
				I, I, *Type, I, I, I, I);
		}
		const bool bNativeResult = Method.IsCppOnly() && Method.HasReturn();
		if (bNativeResult)
		{
			Exports += TEXT("using ClingReturnType = ") + Method.Type + TEXT(";\n")
				TEXT("    auto* Slot = static_cast<FClingPeerSlot*>(Result);\n")
				TEXT("    Slot->Value = ::new (Slot->Storage) ClingReturnType(");
		}
		else if (Method.HasReturn()) Exports += TEXT("*static_cast<") + Method.Type + TEXT("*>(Result) = ");
		Exports += FString(Method.IsCppOnly() ? TEXT("View.") : TEXT("View.UEClingBody_")) + Method.Name + TEXT("(");
		for (int32 I = 0; I < Method.Parameters.Num(); ++I)
		{
			const auto& Param = Method.Parameters[I];
			if (I) Exports += TEXT(", ");
			if (!Param.ScriptPath.IsEmpty())
				Exports += FString::Printf(TEXT("(Peer%d ? &View%d.GetValue() : nullptr)"), I, I);
			else if (Method.IsCppOnly() && Param.Mode == EClingParameterMode::Value)
				Exports += FString::Printf(TEXT("MoveTempIfPossible(*static_cast<%s*>(Args[%d]))"), *Param.Type, I);
			else Exports += FString::Printf(TEXT("*static_cast<%s*>(Args[%d])"), *Param.Type, I);
		}
		Exports += bNativeResult ? TEXT("));\n") : TEXT(");\n");
		if (bHasPeers)
			Exports += TEXT("#if defined(__cpp_exceptions) || defined(_CPPUNWIND)\n    } catch (const FClingMissingResult&) { return; }\n#endif\n");
		Exports += TEXT("}\n");
	}
	for (const auto& Method : Program.Methods)
		if (!Method.bConst && !Method.bPure) Output.BodyOffsets.FindChecked(Method.Name) += Code.Len();
	Code += Writable + TEXT("};\n") + Conversions + Exports;
	Code += TEXT("extern \"C\" __declspec(dllexport) void UEClingMethodLayout_V3(unsigned* P) {\n");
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
	if (Source.bClassLookup)
	{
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
	}
	Candidate.Parent = Program.Parent;
	Candidate.DispatchNames = MoveTemp(Source.DispatchNames);
	const auto& Types = Source.Types;
	const auto& NativeTypes = Source.NativeTypes;
	// Data-only classes don't need a worker or a DLL.
	if (Program.Methods.IsEmpty() && !Prepared)
	{
		Candidate.CompilerLabel = TEXT("Data only");
		Candidate.CompilerDetail = TEXT("No methods to compile. No external Worker, PCM or PCH needed.");
		Candidate.bReady = true;
		Trace->Step(TEXT("Data only (Worker skipped)"));
		if (Local) Local->Finish(TEXT("prepared"));
		return true;
	}
	FClingInterpreterSession Session;
	if (Prepared)
	{
		if (!Prepared->Take(Source.Code, Session, Error)) return false;
	}
	else
	{
		Trace->Step(TEXT("Prepare interpreter and Worker"));
		Session = FClingInterpreterSession::Create(EClingInterpreterBackend::ExternalWorker, TEXT("Default"), Error, false, TEXT("Script Blueprint"), Trace);
		if (!Session.IsValid()) return false;
		const auto Compiled = Session.ProcessTraced(Source.Code, *Trace);
		if (!Compiled.bSuccess)
		{
			Error = Compiled.Diagnostics.IsEmpty() ? TEXT("C++ compilation failed.") : Compiled.Diagnostics;
			return false;
		}
	}
	Candidate.CompilerLabel = Session.GetCompilerLabel();
	Candidate.CompilerDetail = Session.GetCompilerDetail();
	Trace->Step(TEXT("Check layouts and exports"));
	// The external session keeps published DLLs mapped for the Editor lifetime.
	using FQueryLayout = void (*)(uint32*);
	const auto Query = reinterpret_cast<FQueryLayout>(Session.GetArtifactExport(TEXT("UEClingMethodLayout_V3")));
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
	if (Candidate.Layouts.FindRef(TEXT("FClingPeer")) !=
		FIntPoint(sizeof(ClingScriptMethod::FPeer), alignof(ClingScriptMethod::FPeer)))
	{
		Error = TEXT("The Worker and Editor disagree on the Script Blueprint call frame layout.");
		return false;
	}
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
		FClingMethodBinding::FEntry Entry{Method, Invoke};
		Candidate.Entries.Add(FName(*Method.Name), MoveTemp(Entry));
	}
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
	for (int32 Index = 0; Index < Candidate.Fields.Num(); ++Index)
	{
		const auto& Field = Candidate.Fields[Index];
		FProperty* Property = FindFProperty<FProperty>(GeneratedClass, Field.Key);
		const FString Actual = ClingScriptMethod::NativeField(Property, Candidate.Entries.IsEmpty() ? nullptr : &Candidate);
		if (Actual.IsEmpty() || Field.Value != Actual || Field.Key != NewVariables[Index].VarName || Property->GetOwnerClass() != GeneratedClass)
		{
			Error = TEXT("Incompatible Blueprint property: ") + Field.Key.ToString();
			return false;
		}
	}
	for (const auto& Pair : Candidate.Entries)
	{
		UFunction* Function = GeneratedClass->FindFunctionByName(Pair.Key);
		if (Pair.Value.Signature.IsCppOnly())
		{
			if (Pair.Value.Invoke && !Function) continue;
			Error = TEXT("C++ helper conflicts with a reflected function: ") + Pair.Key.ToString();
			return false;
		}
		if (!Function || Function->GetOuterUClass() != GeneratedClass || !Pair.Value.Invoke ||
			!ClingScriptMethod::CheckFunction(Candidate, Pair.Value.Signature, Function, Error))
		{
			if (Error.IsEmpty()) Error = TEXT("Missing Blueprint function: ") + Pair.Key.ToString();
			return false;
		}
	}
	// UE can restore serialized source through undo without recompiling. Keep
	// the preceding entry set for one step, and reject any older revision.
	if (Binding.Revision == MethodRevision && Candidate.Revision != MethodRevision)
		PreviousBinding = MoveTemp(Binding);
	Binding = MoveTemp(Candidate);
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
	const auto* Entry = Active->Entries.Find(Name);
	if (!Entry || !Entry->Signature.IsLegacy()) return false;
	ClingScriptMethod::FAddresses Addresses;
	if (!ClingScriptMethod::GetFields(*this, *Active, Instance, Addresses)) return false;
	void* Args[] = { &Value };
	FString Error;
	// The original Evaluate bridge may already be executing its own graph.
	if (Instance->FindFunction(Name) != GeneratedClass->FindFunctionByName(Name))
		return ClingScriptMethod::CallPublic(Instance, *this, *Active, Entry->Signature, Args, &Result, Error);
	return InvokeNative(Instance, *Active, *Entry, Addresses.GetData(), Args, &Result, Error);
}

bool UClingScriptBlueprint::ResolveInterface(UObject* Instance, const FClingMethodInterface& Expected,
	const FClingMethodBinding& Caller, TArray<void*>& Fields, TArray<FResolvedMethod>& Functions, FString& Error) const
{
	// A newly created, empty intermediate class can project inherited members
	// without a DLL. Every field and method still requires its owner's live binding.
	if ((!ActiveBinding() && Expected.InheritedOwners.IsEmpty()) || !IsValid(Instance) || !GeneratedClass ||
		!Instance->IsA(GeneratedClass) || GetPathName() != Expected.AssetPath)
	{
		Error = TEXT("Missing live Script Blueprint target. Compile ") + Expected.AssetPath;
		return false;
	}
	// The caller compiled the *specific* types it projects. Compare those
	// layouts with the live properties (including container element types).
	// A data-only class deliberately owns no native DLL or layout table.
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
	Fields.Reserve(Expected.Fields.Num());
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
		Fields.Add(Property->ContainerPtrToValuePtr<void>(Instance));
	}
	Functions.Reserve(Expected.Methods.Num());
	for (const auto& Method : Expected.Methods)
	{
		const FName Name(*Method.Name);
		const auto* Owner = DeclaringAsset(Name);
		const auto* Active = Owner ? Owner->ActiveBinding() : nullptr;
		const auto* Target = Active ? Active->Entries.Find(Name) : nullptr;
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
				Functions.Add({Owner, Target});
				continue;
			}
		}
		if (!Target || !Target->Invoke || Method.IsCppOnly() || Target->Signature.IsCppOnly() ||
			!Method.Declaration(false, false).Equals(Target->Signature.Declaration(false, false), ESearchCase::CaseSensitive) ||
			!Function || Function->GetOuterUClass() != Owner->GeneratedClass || Method.bPure != Target->Signature.bPure ||
			!ClingScriptMethod::CheckFunction(Caller, Method, Function, Error))
		{
			Error = TEXT("Changed Script Blueprint method. Recompile the caller of ") + Expected.Type + TEXT("::") + Method.Name;
			return false;
		}
		Functions.Add({Owner, Target});
	}
	return true;
}

// Both a Blueprint frame and a native caller pass pointers to initialized
// values. The single exception is a borrowed script parameter: it is the
// actual UObject, never a pointer to some other DLL's C++ adapter.
bool UClingScriptBlueprint::InvokeNative(UObject* Instance, const FClingMethodBinding& Active,
	const FClingMethodBinding::FEntry& Entry, void** Fields, void** Inputs, void* Result, FString& Error) const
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
	TGuardValue<int32> InCall(ClingScriptMethod::DispatchDepth, ClingScriptMethod::DispatchDepth + 1);
	const auto& Params = Entry.Signature.Parameters;
	const bool bParent = !Active.Parent.AssetPath.IsEmpty();
	struct FResolved
	{
		ClingScriptMethod::FPeer View;
		TArray<void*> Fields;
		TArray<FResolvedMethod> Methods;
		FString* Error;
		bool bSuper;
	};
	TArray<FResolved, TInlineAllocator<2>> Resolved;
	ClingScriptMethod::FAddresses Args;
	// Addresses of resolved views are borrowed until this invocation ends.
	Resolved.Reserve(Params.Num() + int32(bParent));
	auto Bind = [&](UObject* Object, const FString& Path, const FClingMethodInterface* API, const FString& Label)
	{
		const UClingScriptBlueprint* Owner = nullptr;
		for (UClass* Class = IsValid(Object) ? Object->GetClass() : nullptr; Class; Class = Class->GetSuperClass())
		{
			auto* Script = Cast<UClingScriptBlueprint>(Class->ClassGeneratedBy);
			if (Script && Script->GeneratedClass == Class && Script->GetPathName() == Path) { Owner = Script; break; }
		}
		if (!Owner || !API || API->AssetPath != Path)
		{
			Error = TEXT("Cannot bind the script parameter ") + Entry.Signature.Name + TEXT(".") + Label;
			return false;
		}
		FResolved& Peer = Resolved.AddDefaulted_GetRef();
		if (!Owner->ResolveInterface(Object, *API, Active, Peer.Fields, Peer.Methods, Error)) return false;
		Peer.Error = &Error;
		Peer.bSuper = API == &Active.Parent;
		Peer.View = { Object, Peer.Fields.GetData(), &Peer, [](void* Context, uint32 Index, void** Arguments, void* Out)
		{
			auto& Target = *static_cast<FResolved*>(Context);
			if (!Target.Error->IsEmpty()) return;
			if (Index >= uint32(Target.Methods.Num()) || !IsValid(Target.View.Object))
			{
				*Target.Error = TEXT("Invalidated Script Blueprint call target.");
				return;
			}
			// A projected view can contain fields from multiple classes, and
			// the owner may have added a field since the caller was compiled.
			// Always assemble the callee's full current field list in its order.
			const auto& Callee = Target.Methods[Index];
			const auto* Current = Callee.Owner->ActiveBinding();
			if (Current && !Target.bSuper && !Callee.Entry->Signature.IsCppOnly())
			{
				ClingScriptMethod::CallPublic(Target.View.Object, *Callee.Owner, *Current,
					Callee.Entry->Signature, Arguments, Out, *Target.Error);
				return;
			}
			ClingScriptMethod::FAddresses Storage;
			if (!Current || !ClingScriptMethod::GetFields(*Callee.Owner, *Current, Target.View.Object, Storage))
			{
				*Target.Error = TEXT("Incompatible Script Blueprint method storage.");
				return;
			}
			Callee.Owner->InvokeNative(Target.View.Object, *Current, *Callee.Entry, Storage.GetData(), Arguments, Out, *Target.Error);
		} };
		Args.Add(&Peer.View);
		return true;
	};
	for (int32 I = 0; I < Params.Num(); ++I)
	{
		const auto& Param = Params[I];
		if (Param.ScriptPath.IsEmpty() || !Inputs[I]) { Args.Add(Inputs[I]); continue; }
		if (!Bind(static_cast<UObject*>(Inputs[I]), Param.ScriptPath, Active.Interfaces.Find(Param.Type), Param.Name)) return false;
	}
	// The extra slot is internal to this Worker call. K2's signature and
	// indices of explicit parameters stay unchanged.
	if (bParent && !Bind(Instance, Active.Parent.AssetPath, &Active.Parent, TEXT("Super"))) return false;
	struct FSelfCall
	{
		UObject* Object;
		const UClingScriptBlueprint& Owner;
		const FClingMethodBinding& Binding;
		FString& Error;
	} SelfCall{Instance, *this, Active, Error};
	ClingScriptMethod::FPeer SelfView{Instance, Fields, &SelfCall, [](void* Context, uint32 Index, void** Arguments, void* Out)
	{
		auto& Self = *static_cast<FSelfCall*>(Context);
		if (!Self.Error.IsEmpty()) return;
		if (Index == ~0u || Index == ~1u)
		{
			// Resolve on the declaring script, even for an inherited method.
			// A cleared picker is an empty soft pointer, never an implicit load.
			const TCHAR* Key = *static_cast<const TCHAR* const*>(Arguments[0]);
			const auto* Reference = Key ? Self.Owner.ScriptAssets.Find(FName(Key, FNAME_Find)) : nullptr;
			if (Reference && Reference->bGeneratedClass == (Index == ~1u))
				*static_cast<FSoftObjectPath*>(Out) = Reference->Target;
			return;
		}
		if (Index == ~2u || Index == ~3u)
		{
			const TCHAR* Key = *static_cast<const TCHAR* const*>(Arguments[0]);
			const auto* Import = Key ? Self.Binding.ClassImports.Find(Key) : nullptr;
			const UClingScriptBlueprint* Owner = !Key ? &Self.Owner : (Import ? Import->Get() : nullptr);
			UClass* Class = IsValid(Owner) ? (Index == ~3u ? Owner->ParentClass.Get() : Owner->GeneratedClass.Get()) : nullptr;
			if (!IsValid(Class) || Class->HasAnyClassFlags(CLASS_NewerVersionExists) ||
				(Index != ~3u && Class->ClassGeneratedBy != Owner))
			{
				Self.Error = TEXT("Invalidated Script Blueprint StaticClass target.");
				return;
			}
			*static_cast<UClass**>(Out) = Class;
			return;
		}
		if (Index >= uint32(Self.Binding.DispatchNames.Num()))
		{
			Self.Error = TEXT("Invalid Script Blueprint method slot.");
			return;
		}
		const FName Name = Self.Binding.DispatchNames[Index];
		const auto* Local = Self.Binding.Entries.Find(Name);
		const auto* Method = Local ? &Local->Signature : Self.Binding.Parent.Methods.FindByPredicate(
			[&](const auto& M) { return FName(*M.Name) == Name; });
		if (!Method || Method->IsCppOnly()) { Self.Error = TEXT("Missing reflected method ") + Name.ToString(); return; }
		ClingScriptMethod::CallPublic(Self.Object, Self.Owner, Self.Binding, *Method, Arguments, Out, Self.Error);
	}};
	Args.Add(&SelfView);
	Entry.Invoke(Instance, Fields, Args.GetData(), Result);
	return Error.IsEmpty();
}

bool UClingScriptBlueprint::InvokeMethodFrame(UObject* Instance, UFunction* Function, TConstArrayView<FProperty*> Properties,
	TArrayView<void*> Values, FString& Error) const
{
	if (!IsInGameThread() || !bNativeMethod || !GeneratedClass || !IsValid(Instance) || !Instance->IsA(GeneratedClass) ||
		!Function || Function->GetOuterUClass() != GeneratedClass ||
		GeneratedClass->FindFunctionByName(Function->GetFName()) != Function) return false;
	const auto* Active = ActiveBinding();
	const auto* Entry = Active ? Active->Entries.Find(Function->GetFName()) : nullptr;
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
	ClingScriptMethod::FAddresses Fields;
	if (!ClingScriptMethod::GetFields(*this, *Active, Instance, Fields)) return false;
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
	if (!InvokeNative(Instance, *Active, *Entry, Fields.GetData(), Args.GetData(), Result, Error)) return false;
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
