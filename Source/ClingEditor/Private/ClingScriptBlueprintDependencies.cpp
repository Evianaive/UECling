#include "ClingScriptBlueprintDependencies.h"

#include "CoreGlobals.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "EdGraph/EdGraphPin.h"
#include "Engine/Blueprint.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/MemberReference.h"
#include "Kismet2/CompilerResultsLog.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Logging/LogMacros.h"
#include "UObject/Class.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

namespace
{
DEFINE_LOG_CATEGORY_STATIC(LogClingBlueprintDependencies, Log, All);

bool HasClassInChain(const UClass* Class, const TSet<const UClass*>& Targets)
{
	for (; Class; Class = Class->GetSuperClass())
	{
		if (Targets.Contains(Class))
		{
			return true;
		}
	}
	return false;
}

bool IsLoadedBlueprint(const UBlueprint& Blueprint)
{
	if (!IsValid(&Blueprint) || Blueprint.HasAnyFlags(RF_Transient | RF_ClassDefaultObject | RF_ArchetypeObject
		| RF_NeedLoad | RF_NeedPostLoad) || Blueprint.GetPackage() == GetTransientPackage()
		|| Blueprint.GetPackage()->HasAnyPackageFlags(PKG_PlayInEditor | PKG_Cooked | PKG_CompiledIn))
	{
		return false;
	}
	const UBlueprintGeneratedClass* Class = Cast<UBlueprintGeneratedClass>(Blueprint.GeneratedClass);
	return IsValid(Class) && Class->ClassGeneratedBy == &Blueprint
		&& !Class->HasAnyFlags(RF_Transient | RF_NeedLoad | RF_NeedPostLoad)
		&& !Class->HasAnyClassFlags(CLASS_NewerVersionExists);
}

struct FDependencySearch
{
	const TSet<const UClass*>& Targets;
	TSet<const UStruct*> VisitedStructs;

	bool MatchesClass(const UClass* Class) const
	{
		return HasClassInChain(Class, Targets);
	}

	bool MatchesObject(const UObject* Object)
	{
		if (!Object)
		{
			return false;
		}
		if (const UClass* Class = Cast<UClass>(Object))
		{
			return MatchesClass(Class);
		}
		if (const UFunction* Function = Cast<UFunction>(Object))
		{
			return MatchesClass(Function->GetOuterUClass()) || MatchesFields(Function);
		}
		if (const UScriptStruct* Struct = Cast<UScriptStruct>(Object))
		{
			return MatchesFields(Struct);
		}
		return MatchesClass(Object->GetClass());
	}

	bool MatchesProperty(FProperty& Property)
	{
		if (const FObjectPropertyBase* Object = CastField<FObjectPropertyBase>(&Property))
		{
			if (MatchesClass(Object->PropertyClass))
			{
				return true;
			}
		}
		if (const FClassProperty* Class = CastField<FClassProperty>(&Property))
		{
			return MatchesClass(Class->MetaClass);
		}
		if (const FSoftClassProperty* Class = CastField<FSoftClassProperty>(&Property))
		{
			return MatchesClass(Class->MetaClass);
		}
		if (const FInterfaceProperty* Interface = CastField<FInterfaceProperty>(&Property))
		{
			return MatchesClass(Interface->InterfaceClass);
		}
		if (const FStructProperty* Struct = CastField<FStructProperty>(&Property))
		{
			return MatchesFields(Struct->Struct);
		}

		TArray<FField*> Inner;
		Property.GetInnerFields(Inner);
		for (FField* Field : Inner)
		{
			if (FProperty* Child = CastField<FProperty>(Field); Child && MatchesProperty(*Child))
			{
				return true;
			}
		}
		return false;
	}

	bool MatchesFields(const UStruct* Struct)
	{
		if (!Struct || VisitedStructs.Contains(Struct))
		{
			return false;
		}
		VisitedStructs.Add(Struct);
		for (FProperty* Property : TFieldRange<FProperty>(Struct, EFieldIteratorFlags::IncludeSuper))
		{
			if (MatchesProperty(*Property))
			{
				return true;
			}
		}
		return false;
	}

	bool MatchesPinType(const FEdGraphPinType& Pin)
	{
		return MatchesObject(Pin.PinSubCategoryObject.Get())
			|| MatchesObject(Pin.PinValueType.TerminalSubCategoryObject.Get())
			|| MatchesObject(Pin.PinSubCategoryMemberReference.MemberParent);
	}

	bool MatchesNode(const UEdGraphNode& Node)
	{
		TArray<UStruct*> Dependencies;
		Node.HasExternalDependencies(&Dependencies);
		for (const UStruct* Dependency : Dependencies)
		{
			if (MatchesObject(Dependency))
			{
				return true;
			}
		}

		// Call, variable and event nodes store a reflected FMemberReference.
		// Read the authored owner as well as the node's resolved dependency,
		// which can already resolve to the newly published class.
		static const FName MemberReferenceName(TEXT("MemberReference"));
		static const FName EnginePackageName(TEXT("/Script/Engine"));
		for (const FStructProperty* Field : TFieldRange<FStructProperty>(Node.GetClass()))
		{
			if (Field->Struct && Field->Struct->GetFName() == MemberReferenceName
				&& Field->Struct->GetOutermost()->GetFName() == EnginePackageName)
			{
				for (int32 Index = 0; Index < Field->ArrayDim; ++Index)
				{
					const FMemberReference* Reference = Field->ContainerPtrToValuePtr<FMemberReference>(&Node, Index);
					if (MatchesClass(Reference->GetMemberParentClass()))
					{
						return true;
					}
				}
			}
		}

		for (const UEdGraphPin* Pin : Node.Pins)
		{
			if (Pin && (MatchesPinType(Pin->PinType) || MatchesObject(Pin->DefaultObject)))
			{
				return true;
			}
		}
		return false;
	}

	bool MatchesBlueprint(const UBlueprint& Blueprint)
	{
		const UClass* Generated = Blueprint.GeneratedClass;
		if (MatchesClass(Generated) || MatchesClass(Blueprint.ParentClass)
			|| MatchesClass(Blueprint.SkeletonGeneratedClass))
		{
			return true;
		}

		for (const FBPVariableDescription& Variable : Blueprint.NewVariables)
		{
			if (MatchesPinType(Variable.VarType))
			{
				return true;
			}
		}
		for (const FBPInterfaceDescription& Interface : Blueprint.ImplementedInterfaces)
		{
			if (MatchesClass(Interface.Interface))
			{
				return true;
			}
		}
		if (Generated)
		{
			if (MatchesFields(Generated))
			{
				return true;
			}
			for (const UFunction* Function : TFieldRange<UFunction>(Generated, EFieldIteratorFlags::ExcludeSuper))
			{
				if (MatchesFields(Function))
				{
					return true;
				}
			}
		}

		TArray<UEdGraph*> Graphs;
		Blueprint.GetAllGraphs(Graphs);
		for (const UEdGraph* Graph : Graphs)
		{
			if (!IsValid(Graph))
			{
				continue;
			}
			for (const UEdGraphNode* Node : Graph->Nodes)
			{
				if (IsValid(Node) && MatchesNode(*Node))
				{
					return true;
				}
			}
		}
		return false;
	}
};

int32 GetClassDepth(const UClass* Class)
{
	int32 Depth = 0;
	for (; Class; Class = Class->GetSuperClass())
	{
		++Depth;
	}
	return Depth;
}

bool HasCurrentClass(const UBlueprint& Blueprint)
{
	return IsLoadedBlueprint(Blueprint)
		&& Blueprint.GeneratedClass->GetSuperClass() == Blueprint.ParentClass.Get();
}

bool IsLoadedDependentBlueprint(const UBlueprint& Blueprint, const TSet<const UClass*>& Classes)
{
	FDependencySearch Search{Classes, {}};
	return IsLoadedBlueprint(Blueprint) && Search.MatchesBlueprint(Blueprint);
}
}

bool FClingScriptBlueprintDependencies::CheckPropertyUsers(UClass* ScriptClass, const TArray<FName>& Added,
	const TArray<FName>& RemovedOrRetyped, FString& Reason)
{
	check(IsInGameThread());
	if (Added.IsEmpty() && RemovedOrRetyped.IsEmpty())
	{
		return true;
	}
	// K2 variable nodes serialize a reflected FMemberReference. Check the
	// actual owner, including self-context, without loading any assets.
	static const FName VariableReference(TEXT("VariableReference"));
	static const FName MemberReferenceName(TEXT("MemberReference"));
	static const FName EnginePackageName(TEXT("/Script/Engine"));
	TMap<UClass*, const FStructProperty*> ReferenceFields;
	TArray<UEdGraph*> Graphs;
	for (TObjectIterator<UBlueprint> It; It; ++It)
	{
		UBlueprint* Blueprint = *It;
		if (!IsLoadedBlueprint(*Blueprint))
		{
			continue;
		}
		UClass* Scope = Blueprint->GeneratedClass;
		if (Blueprint->ParentClass && Blueprint->ParentClass->IsChildOf(ScriptClass))
		{
			// Protect both compiled variables and uncompiled drafts.
			for (const FName Name : Added)
			{
				if (Blueprint->NewVariables.ContainsByPredicate([Name](const FBPVariableDescription& Var) { return Var.VarName == Name; }) ||
					Scope->FindPropertyByName(Name) || Scope->FindFunctionByName(Name))
				{
					Reason = FString::Printf(TEXT("%s already defines %s. Choose a different name or migrate the Blueprint member first. The current script remains active."),
						*Blueprint->GetPathName(), *Name.ToString());
					return false;
				}
			}
		}
		if (RemovedOrRetyped.IsEmpty())
		{
			continue;
		}
		Graphs.Reset();
		Blueprint->GetAllGraphs(Graphs);
		for (const UEdGraph* Graph : Graphs)
		{
			if (!IsValid(Graph))
			{
				continue;
			}
			for (const UEdGraphNode* Node : Graph->Nodes)
			{
				if (!IsValid(Node))
				{
					continue;
				}
				UClass* NodeClass = Node->GetClass();
				const FStructProperty* const* Cached = ReferenceFields.Find(NodeClass);
				if (!Cached)
				{
					const FStructProperty* Field = FindFProperty<FStructProperty>(NodeClass, VariableReference);
					const bool bMember = Field && Field->Struct && Field->Struct->GetFName() == MemberReferenceName &&
						Field->Struct->GetOutermost()->GetFName() == EnginePackageName;
					Cached = &ReferenceFields.Add(NodeClass, bMember ? Field : nullptr);
				}
				if (!*Cached)
				{
					continue;
				}
				const FMemberReference* Reference = (*Cached)->ContainerPtrToValuePtr<FMemberReference>(Node);
				if (Reference->IsLocalScope() || !RemovedOrRetyped.Contains(Reference->GetMemberName()))
				{
					continue;
				}
				const UClass* Owner = Reference->GetMemberParentClass(Scope);
				if (Owner && Owner->IsChildOf(ScriptClass))
				{
					Reason = FString::Printf(TEXT("%s still uses %s at %s. Update the Blueprint node before removing or retyping the property. The current script remains active."),
						*Blueprint->GetPathName(), *Reference->GetMemberName().ToString(), *Node->GetPathName(Blueprint));
					return false;
				}
			}
		}
	}
	return true;
}

TArray<FString> FClingScriptBlueprintDependencies::ListLoadedAssetPaths(const UClass& ScriptClass)
{
	check(IsInGameThread());
	TSet<const UClass*> Classes;
	Classes.Add(&ScriptClass);
	TArray<FString> Paths;
	for (TObjectIterator<UBlueprint> It; It; ++It)
	{
		if (IsLoadedDependentBlueprint(**It, Classes))
		{
			Paths.Add(It->GetPathName());
		}
	}
	Paths.Sort();
	return Paths;
}

FClingScriptBlueprintDependencies::FClingScriptBlueprintDependencies(const TSet<const UClass*>& Batch)
	: RetiredClasses(Batch)
{
	Capture(RetiredClasses);
}

FClingScriptBlueprintDependencies::FClingScriptBlueprintDependencies(const TMap<UClass*, UClass*>& OldToNewClasses)
{
	check(IsInGameThread());
	TSet<const UClass*> AffectedClasses;
	for (const TPair<UClass*, UClass*>& Pair : OldToNewClasses)
	{
		if (Pair.Key && Pair.Value && Pair.Key != Pair.Value)
		{
			RetiredClasses.Add(Pair.Key);
			AffectedClasses.Add(Pair.Key);
			AffectedClasses.Add(Pair.Value);
		}
	}
	Capture(AffectedClasses);
}

FClingScriptBlueprintDependencies::FClingScriptBlueprintDependencies(const UClass& RetiredClass)
{
	RetiredClasses.Add(&RetiredClass);
	Capture(RetiredClasses);
}

void FClingScriptBlueprintDependencies::Capture(const TSet<const UClass*>& AffectedClasses)
{
	check(IsInGameThread());
	if (AffectedClasses.IsEmpty())
	{
		return;
	}
	for (TObjectIterator<UBlueprint> It; It; ++It)
	{
		UBlueprint* Blueprint = *It;
		if (!IsLoadedDependentBlueprint(*Blueprint, AffectedClasses))
		{
			continue;
		}

		FEntry& Entry = Entries.AddDefaulted_GetRef();
		Entry.Blueprint.Reset(Blueprint);
		Entry.CompiledHandle = Blueprint->OnCompiled().AddRaw(this, &FClingScriptBlueprintDependencies::OnBlueprintCompiled);
		Entry.ClassDepth = GetClassDepth(Blueprint->GeneratedClass);
		Entry.bInheritsReplacedClass = HasClassInChain(Blueprint->GeneratedClass, AffectedClasses)
			|| HasClassInChain(Blueprint->ParentClass, AffectedClasses);
		Entry.bPackageWasDirty = Blueprint->GetPackage()->IsDirty();
	}

	// FReload already handles descendants. Check external consumers first, and
	// then use parent-to-child order for any descendants that still need work.
	Entries.Sort([](const FEntry& Left, const FEntry& Right)
	{
		if (Left.bInheritsReplacedClass != Right.bInheritsReplacedClass)
		{
			return !Left.bInheritsReplacedClass;
		}
		if (Left.ClassDepth != Right.ClassDepth)
		{
			return Left.ClassDepth < Right.ClassDepth;
		}
		return Left.Blueprint->GetPathName() < Right.Blueprint->GetPathName();
	});
}

FClingScriptBlueprintDependencies::~FClingScriptBlueprintDependencies()
{
	TSet<UPackage*> RestoreDirty;
	for (const FEntry& Entry : Entries)
	{
		UBlueprint* Blueprint = Entry.Blueprint.Get();
		Blueprint->OnCompiled().Remove(Entry.CompiledHandle);
		if (Entry.bPackageWasDirty)
		{
			RestoreDirty.Add(Blueprint->GetPackage());
		}
	}
	for (UPackage* Package : RestoreDirty)
	{
		if (!Package->IsDirty())
		{
			Package->SetDirtyFlag(true);
		}
	}
}

void FClingScriptBlueprintDependencies::OnBlueprintCompiled(UBlueprint* Blueprint)
{
	CompiledSinceCapture.Add(Blueprint);
}

bool FClingScriptBlueprintDependencies::Recompile()
{
	check(IsInGameThread());
	bool bPassed = true;
	int32 Recompiled = 0;
	int32 EngineCompiled = 0;
	for (const FEntry& Entry : Entries)
	{
		UBlueprint* Blueprint = Entry.Blueprint.Get();
		FDependencySearch Before{RetiredClasses, {}};
		if (CompiledSinceCapture.Contains(Blueprint) && Blueprint->IsUpToDate()
			&& HasCurrentClass(*Blueprint) && !Before.MatchesBlueprint(*Blueprint))
		{
			++EngineCompiled;
			continue;
		}

		if (!IsLoadedBlueprint(*Blueprint) || Blueprint->bBeingCompiled || Blueprint->bIsRegeneratingOnLoad)
		{
			UE_LOG(LogClingBlueprintDependencies, Error,
				TEXT("script_cache blueprint_recompile=failed reason=blueprint_not_ready asset=%s"), *Blueprint->GetPathName());
			bPassed = false;
			continue;
		}
		FCompilerResultsLog Results;
		FKismetEditorUtilities::CompileBlueprint(Blueprint,
			EBlueprintCompileOptions::SkipSave | EBlueprintCompileOptions::SkipGarbageCollection, &Results);
		++Recompiled;
		if (Results.NumErrors != 0 || !Blueprint->IsUpToDate())
		{
			UE_LOG(LogClingBlueprintDependencies, Error,
				TEXT("script_cache blueprint_recompile=failed reason=compile_error asset=%s errors=%d"),
				*Blueprint->GetPathName(), Results.NumErrors);
			bPassed = false;
		}
	}
	for (const FEntry& Entry : Entries)
	{
		const UBlueprint& Blueprint = *Entry.Blueprint;
		FDependencySearch Final{RetiredClasses, {}};
		if (!HasCurrentClass(Blueprint) || !Blueprint.IsUpToDate() || Final.MatchesBlueprint(Blueprint))
		{
			UE_LOG(LogClingBlueprintDependencies, Error,
				TEXT("script_cache blueprint_recompile=failed reason=invalid_or_stale_dependency asset=%s"), *Blueprint.GetPathName());
			bPassed = false;
		}
	}
	UE_LOG(LogClingBlueprintDependencies, Display,
		TEXT("script_cache blueprint_recompile=%s captured=%d editor_compiled=%d engine_compiled=%d"),
		bPassed ? TEXT("complete") : TEXT("failed"), Entries.Num(), Recompiled, EngineCompiled);
	return bPassed;
}
