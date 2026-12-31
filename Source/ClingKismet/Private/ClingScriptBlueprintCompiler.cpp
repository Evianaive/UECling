#include "ClingScriptBlueprintCompiler.h"
#include "ClingScriptBlueprint.h"
#include "ClingScriptBlueprintGeneratedClass.h"
#include "Kismet2/Kismet2NameValidators.h"
#include "Kismet2/KismetReinstanceUtilities.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_ClingMethodCall.h"
#include "UObject/UnrealType.h"
#include "K2Node_VariableGet.h"
#include "K2Node_CallFunction.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_Self.h"
#include "EdGraphSchema_K2.h"
#include "ClingBlueprintFunctionLibrary.h"
#include "Kismet2/KismetEditorUtilities.h"

FClingScriptBlueprintCompiler::FClingScriptBlueprintCompiler(UClingScriptBlueprint* SourceSketch, FCompilerResultsLog& InMessageLog, const FKismetCompilerOptions& InCompilerOptions)
	: Super(SourceSketch, InMessageLog, InCompilerOptions)
	, NewClingScriptBlueprintClass(nullptr)
{
}

FClingScriptBlueprintCompiler::~FClingScriptBlueprintCompiler()
{
}

void FClingScriptBlueprintCompiler::CleanAndSanitizeClass(UBlueprintGeneratedClass* ClassToClean, UObject*& InOldCDO)
{
	Super::CleanAndSanitizeClass(ClassToClean, InOldCDO);
	// The old CDO and any REINST instances keep the previous version's vtable.
	// Skeletons remain metadata only.
	if (auto* Target = Cast<UClingScriptBlueprintGeneratedClass>(ClassToClean);
		Target && !Target->HasAnyClassFlags(CLASS_NewerVersionExists) &&
		!Target->GetName().StartsWith(TEXT("SKEL_")) && !Target->GetName().StartsWith(TEXT("REINST_")))
	{
		Target->StageLayout(ClingScriptBlueprint()->CompilationLayout());
	}
}

void FClingScriptBlueprintCompiler::CreateClassVariablesFromBlueprint()
{
	Super::CreateClassVariablesFromBlueprint();
}

void FClingScriptBlueprintCompiler::CreateFunctionList()
{
	Super::CreateFunctionList();
}

void FClingScriptBlueprintCompiler::FinishCompilingClass(UClass* Class)
{
	UClingScriptBlueprint* ScriptBP = ClingScriptBlueprint();
	// A skeleton from an older editor can still be a plain generated class.
	if (auto* ScriptClass = Cast<UClingScriptBlueprintGeneratedClass>(Class))
		ScriptClass->SourceCode = ScriptBP->SourceCode;

	Super::FinishCompilingClass(Class);

	if (ScriptBP->bNativeMethod && ScriptBP->NativeScriptHeader.IsEmpty())
	{
		// Kismet already implements bGenerateAbstractClass and BlueprintType.
		// Apply explicit overrides after it has propagated inheritable flags.
		if (ScriptBP->bScriptBlueprintable)
			Class->SetMetaData(FBlueprintMetadata::MD_IsBlueprintBase, TEXT("true"));
		else
			Class->RemoveMetaData(FBlueprintMetadata::MD_IsBlueprintBase);
		if (ScriptBP->ScriptPlacement == TEXT("NotPlaceable"))
			Class->ClassFlags |= CLASS_NotPlaceable;
		else if (ScriptBP->ScriptPlacement == TEXT("Placeable"))
			Class->ClassFlags &= ~CLASS_NotPlaceable;
	}

	// Both normal compilation and FastGenerateSkeletonClass finish here, after
	// Kismet has created the real parameter properties. Never write a parent.
	for (const UEdGraph* Graph : ScriptBP->FunctionGraphs)
	{
		if (!Graph) continue;
		TArray<UK2Node_ClingMethodCall*> Calls;
		Graph->GetNodesOfClass(Calls);
		if (Calls.Num() != 1 || Calls[0]->ParameterMetadata.IsEmpty()) continue;
		UFunction* Function = Class->FindFunctionByName(Graph->GetFName(), EIncludeSuperFlag::ExcludeSuper);
		if (!Function) continue;
		for (const auto& Item : Calls[0]->ParameterMetadata)
		{
			FProperty* Param = FindFProperty<FProperty>(Function, Item.Parameter, EFieldIterationFlags::None);
			if (Param && Param->HasAnyPropertyFlags(CPF_Parm))
				Param->SetMetaData(Item.Key, *Item.Value);
		}
	}
}

UClingScriptBlueprint* FClingScriptBlueprintCompiler::ClingScriptBlueprint() const
{
	return CastChecked<UClingScriptBlueprint>(Blueprint);
}

void FClingScriptBlueprintCompiler::EnsureProperGeneratedClass(UClass*& TargetUClass)
{
	if (TargetUClass && !TargetUClass->UObjectBaseUtility::IsA<UClingScriptBlueprintGeneratedClass>())
	{
		FKismetCompilerUtilities::ConsignToOblivion(TargetUClass, Blueprint->bIsRegeneratingOnLoad);
		TargetUClass = nullptr;
	}
}

void FClingScriptBlueprintCompiler::SpawnNewClass(const FString& NewClassName)
{
	NewClingScriptBlueprintClass = FindObject<UClingScriptBlueprintGeneratedClass>(Blueprint->GetOutermost(), *NewClassName);

	if (NewClingScriptBlueprintClass == nullptr)
	{
		NewClingScriptBlueprintClass = NewObject<UClingScriptBlueprintGeneratedClass>(Blueprint->GetOutermost(), FName(*NewClassName), RF_Public | RF_Transactional);
	}
	else
	{
		NewClingScriptBlueprintClass->ClassGeneratedBy = Blueprint;
		FBlueprintCompileReinstancer::Create(NewClingScriptBlueprintClass);
	}
	NewClass = NewClingScriptBlueprintClass;
}

void FClingScriptBlueprintCompiler::OnNewClassSet(UBlueprintGeneratedClass* ClassToUse)
{
	NewClingScriptBlueprintClass = Cast<UClingScriptBlueprintGeneratedClass>(ClassToUse);
}
