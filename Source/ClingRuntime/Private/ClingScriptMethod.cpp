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
	if (!bNativeMethod || !GeneratedClass || Status == BS_Error || SourceCode.TrimStartAndEnd().IsEmpty())
	{
		Error = TEXT("Compile the Blueprint and supply an Evaluate body first.");
		return false;
	}
	TArray<TPair<FName, FString>> Candidate;
	FString Members, Init;
	for (const FBPVariableDescription& Var : NewVariables)
	{
		FProperty* Field = FindFProperty<FProperty>(GeneratedClass, Var.VarName);
		const TCHAR* Type = ClingScriptMethod::NativeType(Field);
		if (!Type || Field->GetOwnerClass() != GeneratedClass)
		{
			Error = FString::Printf(TEXT("Unsupported or missing Blueprint property: %s"), *Var.VarName.ToString());
			return false;
		}
		Members += FString::Printf(TEXT("    %s& %s;\n"), Type, *Var.VarName.ToString());
		Init += FString::Printf(TEXT(", *static_cast<%s*>(Fields[%d])"), Type, Candidate.Num());
		Candidate.Emplace(Var.VarName, Type);
	}

	// The aggregate is just a view of this instance for the current call.
	// A method can use ordinary C++ expressions, templates, control flow and UE types.
	const FString Code = FString::Printf(TEXT(
		"#pragma clang diagnostic error \"-Wreturn-type\"\n"
		"struct FClingMethodView {\n    UObject* Self;\n%s"
		"    int32 Evaluate(int32 Value) {\n#line 1 \"%s.Evaluate.cpp\"\n%s\n    }\n};\n"
		"extern \"C\" __declspec(dllexport) int32 UEClingEvaluate(UObject* Object, int32 Input, void** Fields) {\n"
		"    FClingMethodView View{Object%s};\n    return View.Evaluate(Input);\n}\n"),
		*Members, *GetName(), *SourceCode, *Init);
	const auto Session = FClingInterpreterSession::Create(EClingInterpreterBackend::ExternalWorker, TEXT("Default"), Error, false);
	if (!Session.IsValid()) return false;
	const auto Compiled = Session.Process(Code);
	if (!Compiled.bSuccess)
	{
		Error = Compiled.Diagnostics.IsEmpty() ? TEXT("C++ compilation failed.") : Compiled.Diagnostics;
		return false;
	}
	// As for CompileCppNode, the external session keeps published DLLs mapped
	// for the lifetime of the Editor. Only replace the old entry after success.
	const auto Next = reinterpret_cast<FEntry>(Session.GetArtifactExport(TEXT("UEClingEvaluate")));
	if (!Next)
	{
		Error = TEXT("Compiled module did not export UEClingEvaluate.");
		return false;
	}
	BoundFields = MoveTemp(Candidate);
	EntryPoint = Next;
	return true;
}

bool UClingScriptBlueprint::InvokeMethod(UObject* Instance, int32 Value, int32& Result) const
{
	if (!IsInGameThread() || !EntryPoint || !bNativeMethod || !GeneratedClass || !IsValid(Instance) ||
		!Instance->IsA(GeneratedClass) || BoundFields.Num() != NewVariables.Num()) return false;
	TArray<void*, TInlineAllocator<16>> Addresses;
	for (int32 Index = 0; Index < BoundFields.Num(); ++Index)
	{
		const auto& Binding = BoundFields[Index];
		if (Binding.Key != NewVariables[Index].VarName) return false;
		FProperty* Property = FindFProperty<FProperty>(Instance->GetClass(), Binding.Key);
		const TCHAR* Actual = ClingScriptMethod::NativeType(Property);
		if (!Actual || Binding.Value != Actual || Property->GetOwnerClass() != GeneratedClass) return false;
		Addresses.Add(Property->ContainerPtrToValuePtr<void>(Instance));
	}
	Result = EntryPoint(Instance, Value, Addresses.GetData());
	return true;
}
#endif

int32 UClingBlueprintFunctionLibrary::InvokeClingMethod(UObject* Receiver, int32 Value)
{
#if WITH_EDITOR
	if (IsInGameThread() && IsValid(Receiver))
	{
		for (UClass* Class = Receiver->GetClass(); Class; Class = Class->GetSuperClass())
		{
			auto* Owner = Cast<UClingScriptBlueprint>(Class->ClassGeneratedBy);
			if (!Owner || !Owner->bNativeMethod) continue;
			int32 Result = 0;
			if (Owner->InvokeMethod(Receiver, Value, Result)) return Result;
			break;
		}
	}
#endif
	UE_LOG(LogTemp, Warning, TEXT("No compatible Cling implementation. Open the Script Blueprint and compile Evaluate in the Editor."));
	return 0;
}
