#include "ClingScriptBlueprint.h"
#include "ClingBlueprintFunctionLibrary.h"
#include "ClingInterpreterSession.h"
#include "UObject/UnrealType.h"

#if WITH_EDITOR
namespace ClingScriptMethod
{
// Match actual reflected layout, even when an inherited class or a Blueprint
// recompile replaced the original FProperty objects.
static const TCHAR* NativeType(FProperty* Property)
{
	if (!Property || Property->ArrayDim != 1 || !Property->HasAnyPropertyFlags(CPF_BlueprintVisible) ||
		Property->HasAnyPropertyFlags(CPF_BlueprintReadOnly)) return nullptr;
	if (CastField<FIntProperty>(Property)) return TEXT("int32");
	if (CastField<FFloatProperty>(Property)) return TEXT("float");
	if (CastField<FDoubleProperty>(Property)) return TEXT("double");
	if (CastField<FStrProperty>(Property)) return TEXT("FString");
	if (CastField<FNameProperty>(Property)) return TEXT("FName");
	if (auto* Bool = CastField<FBoolProperty>(Property)) return Bool->IsNativeBool() ? TEXT("bool") : nullptr;
	if (auto* Struct = CastField<FStructProperty>(Property))
	{
		if (Struct->Struct == TBaseStructure<FVector>::Get()) return TEXT("FVector");
		if (Struct->Struct == TBaseStructure<FRotator>::Get()) return TEXT("FRotator");
		if (Struct->Struct == TBaseStructure<FLinearColor>::Get()) return TEXT("FLinearColor");
	}
	return nullptr;
}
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
		const TCHAR* Type = ClingScriptMethod::NativeType(Field);
		if (!Type || Field->GetOwnerClass() != GeneratedClass)
		{
			Error = FString::Printf(TEXT("Unsupported or missing Blueprint property: %s"), *Var.VarName.ToString());
			return false;
		}
		Program.Fields.Emplace(Var.VarName.ToString(), Type);
	}
	Program.Methods.Add({TEXT("Evaluate"), SourceCode, 1});
	FClingMethodBinding Candidate;
	return PrepareMethods(Program, Candidate, Error) && PublishMethods(MoveTemp(Candidate), Error);
}

bool UClingScriptBlueprint::PrepareMethods(const FClingMethodProgram& Program, FClingMethodBinding& Candidate, FString& Error) const
{
	check(IsInGameThread());
	Error.Reset();
	Candidate = {};
	if (!bNativeMethod || Program.Methods.IsEmpty())
	{
		Error = TEXT("Supply at least one C++ method.");
		return false;
	}
	FString Members, Init;
	for (const auto& Field : Program.Fields)
	{
		Members += FString::Printf(TEXT("    %s& %s;\n"), *Field.Value, *Field.Key);
		Init += FString::Printf(TEXT(", *static_cast<%s*>(Fields[%d])"), *Field.Value, Candidate.Fields.Num());
		Candidate.Fields.Emplace(FName(*Field.Key), Field.Value);
	}

	// One ordinary C++ type per asset. A call to another method on the same
	// instance is native C++ and does not round-trip through ProcessEvent.
	FString Code = Program.Includes + TEXT("\n#pragma clang diagnostic error \"-Wreturn-type\"\nstruct FClingMethodView {\n    UObject* Self;\n") + Members;
	FString Exports;
	for (const auto& Method : Program.Methods)
	{
		Code += FString::Printf(TEXT("    int32 %s(int32 Value) {\n#line %d \"%s.%s.cpp\"\n%s\n    }\n"),
			*Method.Name, Method.Line, *GetName(), *Method.Name, *Method.Body);
		Exports += FString::Printf(TEXT(
			"extern \"C\" __declspec(dllexport) int32 UECling%s(UObject* Object, int32 Input, void** Fields) {\n"
			"    FClingMethodView View{Object%s};\n    return View.%s(Input);\n}\n"),
			*Method.Name, *Init, *Method.Name);
	}
	Code += TEXT("};\n") + Exports;
	const auto Session = FClingInterpreterSession::Create(EClingInterpreterBackend::ExternalWorker, TEXT("Default"), Error, false);
	if (!Session.IsValid()) return false;
	const auto Compiled = Session.Process(Code);
	if (!Compiled.bSuccess)
	{
		Error = Compiled.Diagnostics.IsEmpty() ? TEXT("C++ compilation failed.") : Compiled.Diagnostics;
		return false;
	}
	// The external session keeps published DLLs mapped for the Editor lifetime.
	for (const auto& Method : Program.Methods)
	{
		const FString Symbol = TEXT("UECling") + Method.Name;
		const auto Entry = reinterpret_cast<FClingMethodBinding::FEntry>(Session.GetArtifactExport(*Symbol));
		if (!Entry)
		{
			Error = TEXT("Compiled module did not export ") + Symbol;
			return false;
		}
		Candidate.Entries.Add(FName(*Method.Name), Entry);
	}
	return true;
}

bool UClingScriptBlueprint::PublishMethods(FClingMethodBinding&& Candidate, FString& Error)
{
	check(IsInGameThread());
	if (!GeneratedClass || Candidate.Fields.Num() != NewVariables.Num() || !Candidate.Entries.Contains(TEXT("Evaluate")))
	{
		Error = TEXT("The compiled method set does not match this Blueprint.");
		return false;
	}
	for (int32 Index = 0; Index < Candidate.Fields.Num(); ++Index)
	{
		const auto& Field = Candidate.Fields[Index];
		FProperty* Property = FindFProperty<FProperty>(GeneratedClass, Field.Key);
		const TCHAR* Actual = ClingScriptMethod::NativeType(Property);
		if (!Actual || Field.Value != Actual || Field.Key != NewVariables[Index].VarName || Property->GetOwnerClass() != GeneratedClass)
		{
			Error = TEXT("Incompatible Blueprint property: ") + Field.Key.ToString();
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

const FClingMethodBinding* UClingScriptBlueprint::ActiveBinding() const
{
	if (Binding.Revision == MethodRevision && !Binding.Entries.IsEmpty()) return &Binding;
	if (PreviousBinding.Revision == MethodRevision && !PreviousBinding.Entries.IsEmpty()) return &PreviousBinding;
	return nullptr;
}

bool UClingScriptBlueprint::InvokeMethod(UObject* Instance, int32 Value, int32& Result) const
{
	return InvokeNamedMethod(Instance, TEXT("Evaluate"), Value, Result);
}

bool UClingScriptBlueprint::InvokeNamedMethod(UObject* Instance, FName Name, int32 Value, int32& Result) const
{
	if (!IsInGameThread() || !bNativeMethod || !GeneratedClass || !IsValid(Instance) || !Instance->IsA(GeneratedClass)) return false;
	const auto* Active = ActiveBinding();
	if (!Active || Active->Fields.Num() != NewVariables.Num()) return false;
	const auto* Entry = Active->Entries.Find(Name);
	if (!Entry) return false;
	TArray<void*, TInlineAllocator<16>> Addresses;
	for (int32 Index = 0; Index < Active->Fields.Num(); ++Index)
	{
		const auto& Field = Active->Fields[Index];
		if (Field.Key != NewVariables[Index].VarName) return false;
		FProperty* Property = FindFProperty<FProperty>(Instance->GetClass(), Field.Key);
		const TCHAR* Actual = ClingScriptMethod::NativeType(Property);
		if (!Actual || Field.Value != Actual || Property->GetOwnerClass() != GeneratedClass) return false;
		Addresses.Add(Property->ContainerPtrToValuePtr<void>(Instance));
	}
	Result = (*Entry)(Instance, Value, Addresses.GetData());
	return true;
}
#endif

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
