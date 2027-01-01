#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/ClingFunctionMetadata.h"
#include "CppHighLight/ClingScriptKeywords.h"
#include "ClingScriptBlueprint.h"
#include "Asset/ClingScriptDocument.h"
#include "ClingBlueprintFunctionLibrary.h"
#include "EdGraphSchema_K2.h"
#include "Engine/MemberReference.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "K2Node_ClingMethodCall.h"
#include "K2Node_CallFunction.h"
#include "K2Node_CallParentFunction.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/Kismet2NameValidators.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "ScopedTransaction.h"
#include "UObject/UObjectIterator.h"

namespace ClingScriptMethodEditor
{
using K2 = UEdGraphSchema_K2;

bool MakePin(const FString& Type, FEdGraphPinType& Pin)
{
	if (Type == TEXT("int32")) Pin.PinCategory = K2::PC_Int;
	else if (Type == TEXT("bool")) Pin.PinCategory = K2::PC_Boolean;
	else if (Type == TEXT("FName")) Pin.PinCategory = K2::PC_Name;
	else if (Type == TEXT("FString")) Pin.PinCategory = K2::PC_String;
	else if (Type == TEXT("float") || Type == TEXT("double"))
	{
		Pin.PinCategory = K2::PC_Real;
		Pin.PinSubCategory = Type == TEXT("float") ? K2::PC_Float : K2::PC_Double;
	}
	else
	{
		UScriptStruct* Struct = nullptr;
		if (Type == TEXT("FVector")) Struct = TBaseStructure<FVector>::Get();
		if (Type == TEXT("FRotator")) Struct = TBaseStructure<FRotator>::Get();
		if (Type == TEXT("FLinearColor")) Struct = TBaseStructure<FLinearColor>::Get();
		if (!Struct || !K2::IsAllowableBlueprintVariableType(Struct)) return false;
		Pin.PinCategory = K2::PC_Struct;
		Pin.PinSubCategoryObject = Struct;
	}
	return true;
}

TArray<FString> LegacyFieldTypes()
{
	TArray<FString> Names;
	for (const TCHAR* Type : { TEXT("int32"), TEXT("float"), TEXT("double"), TEXT("bool"), TEXT("FName"),
		TEXT("FString"), TEXT("FVector"), TEXT("FRotator"), TEXT("FLinearColor") })
	{
		FEdGraphPinType Pin;
		if (MakePin(Type, Pin)) Names.Add(Type);
	}
	return Names;
}

TArray<FString> FieldPresets()
{
	TArray<FString> Types = LegacyFieldTypes();
	for (const TCHAR* Type : { TEXT("uint8"), TEXT("int64"), TEXT("FText"), TEXT("FVector2D"), TEXT("FColor"),
		TEXT("FTransform"), TEXT("TObjectPtr<UObject>"), TEXT("TObjectPtr<AActor>"),
		TEXT("TSubclassOf<AActor>"), TEXT("TSoftObjectPtr<AActor>"), TEXT("TSoftClassPtr<AActor>"), TEXT("TArray<TObjectPtr<AActor>>"),
		TEXT("TArray<FString>"), TEXT("TSet<FName>"), TEXT("TMap<FName, int32>") })
	{
		FEdGraphPinType Pin;
		FString Error;
		if (MakeFieldPin(Type, Pin, Error)) Types.Add(Type);
	}
	return Types;
}

bool MakeFieldPin(const FString& Type, FEdGraphPinType& Pin, FString& Reason, const TMap<FString, FString>* VisibleClasses)
{
	if (Type.Contains(TEXT("::")))
	{
		if (UDelegateFunction* Signature = FindNativeGetter(Type))
		{
			Pin = {};
			Pin.PinCategory = K2::PC_Delegate;
			FMemberReference::FillSimpleMemberReference<UFunction>(Signature, Pin.PinSubCategoryMemberReference);
			if (FMemberReference::ResolveSimpleMemberReference<UFunction>(Pin.PinSubCategoryMemberReference) == Signature) return true;
		}
		Reason = TEXT("Expected a native single-cast getter with no inputs and a return value: ") + Type;
		return false;
	}
	if (Type.StartsWith(TEXT("TObjectPtr<"), ESearchCase::CaseSensitive) && Type.EndsWith(TEXT(">")))
		return MakeMethodPin(Type.Mid(11, Type.Len() - 12) + TEXT("*"), Pin, Reason);
	if (Type.Contains(TEXT("*")))
	{
		Reason = TEXT("Use TObjectPtr<T> for reflected object fields. Raw pointers are not allowed in stored data.");
		return false;
	}
	return MakeMethodPin(Type, Pin, Reason, VisibleClasses);
}

bool IsMemberName(const FString& Name)
{
	bool bIdentifier = !Name.IsEmpty() && FChar::IsAlpha(Name[0]) && !Name.Contains(TEXT("__"));
	for (TCHAR C : Name)
	{
		if (C > 127 || (!FChar::IsAlnum(C) && C != '_')) bIdentifier = false;
	}
	return bIdentifier && Name.Len() < FKismetNameValidator::GetMaximumNameLength() &&
		!ClingScriptSyntax::IsKeyword(Name) &&
		!Name.Equals(TEXT("Self"), ESearchCase::IgnoreCase) && !Name.Equals(TEXT("StaticClass"), ESearchCase::IgnoreCase) &&
		!Name.Equals(TEXT("None"), ESearchCase::IgnoreCase) && !Name.Equals(TEXT("Super"), ESearchCase::IgnoreCase) &&
		!Name.StartsWith(TEXT("UECling")) && Name != TEXT("ClingTarget") &&
		Name != TEXT("UEClingCalls") && !Name.StartsWith(TEXT("UEClingBody_")) && !LegacyFieldTypes().Contains(Name);
}

bool AddField(UClingScriptBlueprint& Asset, const FString& Name, const FString& Type, FString& Error)
{
	FEdGraphPinType Pin;
	return MakeFieldPin(Type, Pin, Error) && AddField(Asset, Name, Pin, Error, nullptr);
}

bool AddField(UClingScriptBlueprint& Asset, const FString& Name, const FEdGraphPinType& Pin, FString& Error,
	const FClingPropertySpecifiers* Property)
{
	if (!Asset.bNativeMethod || Pin.PinCategory.IsNone())
	{
		Error = TEXT("Select a supported Blueprint property type.");
		return false;
	}
	const bool bLegacyConflict = Asset.MethodDocument.IsEmpty() && !Asset.bHasMethodDraft &&
		(Name.Equals(TEXT("Value"), ESearchCase::IgnoreCase) || Name.Equals(TEXT("Evaluate"), ESearchCase::IgnoreCase));
	if (!IsMemberName(Name) || bLegacyConflict || FKismetNameValidator(&Asset).IsValid(Name) != EValidatorResult::Ok)
	{
		Error = bLegacyConflict ? TEXT("Value and Evaluate belong to the legacy entry point.") :
			TEXT("Use a unique, non-reserved C++ member name.");
		return false;
	}
	FScopedTransaction Edit(INVTEXT("Add Script Blueprint property"));
	if (!FBlueprintEditorUtils::AddMemberVariable(&Asset, FName(*Name), Pin))
	{
		Edit.Cancel();
		Error = TEXT("Could not add this Blueprint variable.");
		return false;
	}
	// The document batches the structural refresh after all fields are ready.
	// Keep the original instance-editable default for programmatic callers.
	if (Property) Property->ApplyTo(Asset.NewVariables.Last(), nullptr);
	else FBlueprintEditorUtils::SetBlueprintOnlyEditableFlag(&Asset, FName(*Name), false);
	return true;
}

static UEdGraph* FindGraph(const UClingScriptBlueprint& Asset, FName Name)
{
	for (UEdGraph* Graph : Asset.FunctionGraphs)
		if (Graph && Graph->GetFName() == Name) return Graph;
	return nullptr;
}

static FString GraphSignature(const FClingMethodSignature& Method)
{
	FString Stamp = FString(Method.bOverride ? TEXT("Override ") : TEXT("")) +
		(Method.bPure ? TEXT("Pure ") : TEXT("Callable ")) + Method.Declaration(false, false);
	// Two different packages can export the same C++ name. A changed constraint
	// must rebuild the graph, even if the written declaration is identical.
	if (!Method.ScriptClassPaths.IsEmpty())
	{
		TArray<FString> Keys;
		Method.ScriptClassPaths.GetKeys(Keys);
		Keys.Sort();
		for (const FString& Type : Keys) Stamp += TEXT("\nclass ") + Type + TEXT("=") + Method.ScriptClassPaths[Type];
	}
	return Stamp + TEXT(" | ");
}

static FString GraphDeclaration(const FClingMethodSignature& Method)
{
	// Preserve the existing graph stamp for assets authored without extended metadata.
	FString Stamp = GraphSignature(Method) + Method.Category;
	if (!Method.Metadata.IsEmpty() || Method.bCallInEditor || Method.bExec || Method.bAuthorityOnly || Method.bCosmetic)
		Stamp += TEXT("\n") + Method.FunctionMacro();
	if (Method.Parameters.ContainsByPredicate([](const auto& P) { return !P.Metadata.IsEmpty(); }))
		Stamp += TEXT("\n") + Method.Declaration();
	return Stamp;
}

static void StoreDeclaration(UK2Node_ClingMethodCall& Call, const FClingMethodSignature& Method)
{
	Call.Declaration = GraphDeclaration(Method);
	Call.ParameterMetadata.Reset();
	auto Store = [&](FName Parameter, FName Key, const FString& Value)
	{
		auto& Item = Call.ParameterMetadata.AddDefaulted_GetRef();
		Item.Parameter = Parameter;
		Item.Key = Key;
		Item.Value = Value;
	};
	for (const auto& P : Method.Parameters)
		for (const auto& Item : P.Metadata)
			Store(FName(*P.Name), FName(*Item.Key), Item.bFlag ? FString(TEXT("true")) : Item.Value);
	// Kismet represents a named result as an output pin on some UE versions.
	if (const auto* Label = Method.FindMeta(TEXT("ReturnDisplayName")))
		Store(K2::PN_ReturnValue, TEXT("DisplayName"), Label->Value);
}

static UK2Node_ClingMethodCall* MetadataChange(UEdGraph& Graph, const FClingMethodSignature& Method)
{
	TArray<UK2Node_ClingMethodCall*> Calls;
	Graph.GetNodesOfClass(Calls);
	if (Calls.Num() != 1 || !Calls[0]->Declaration.StartsWith(GraphSignature(Method), ESearchCase::CaseSensitive)) return nullptr;
	TArray<UK2Node_FunctionEntry*> Entries;
	Graph.GetNodesOfClass(Entries);
	return Entries.Num() == 1 ? Calls[0] : nullptr;
}

static bool Matches(UEdGraph& Graph, const FClingMethodSignature& Method, bool& bOwned)
{
	bOwned = false;
	TArray<UK2Node_CallFunction*> Calls;
	Graph.GetNodesOfClass(Calls);
	if (Calls.Num() != 1 || Graph.Nodes.Num() != 3) return false;
	UK2Node_CallFunction* Call = Calls[0];
	UFunction* Target = Call->GetTargetFunction();
	if (!Target || Target->GetOuterUClass() != UClingBlueprintFunctionLibrary::StaticClass()) return false;
	if (auto* Typed = Cast<UK2Node_ClingMethodCall>(Call))
	{
		bOwned = Target->GetFName() == GET_FUNCTION_NAME_CHECKED(UClingBlueprintFunctionLibrary, InvokeClingFrame);
		return bOwned && Typed->Declaration.Equals(GraphDeclaration(Method), ESearchCase::CaseSensitive);
	}
	bOwned = Target->GetFName() == GET_FUNCTION_NAME_CHECKED(UClingBlueprintFunctionLibrary, InvokeClingMethod) ||
		Target->GetFName() == GET_FUNCTION_NAME_CHECKED(UClingBlueprintFunctionLibrary, InvokeClingNamedMethod);
	return bOwned && Method.IsLegacy() && Method.Parameters[0].Name == TEXT("Value") &&
		Method.Parameters[0].Default.IsEmpty() && Method.FunctionMacro() == TEXT("UFUNCTION(BlueprintCallable)") && !Method.bConst;
}

static bool CanChangeFunction(UClingScriptBlueprint& Asset, FName Name, bool bRemoving, FString& Error)
{
	// Recompiling a dependency must not silently disconnect a caller's pins.
	// Look for both in-memory dependencies and packages not loaded here.
	TArray<UBlueprint*> Dependents;
	FBlueprintEditorUtils::GetDependentBlueprints(&Asset, Dependents);
	TArray<FName> Users;
	auto& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>(TEXT("AssetRegistry")).Get();
	const FName Package = Asset.GetOutermost()->GetFName();
	const bool bPersistent = Asset.GetOutermost() != GetTransientPackage() && !Asset.HasAnyFlags(RF_Transient) && Asset.IsAsset();
	if (bPersistent)
	{
		Registry.GetReferencers(Package, Users);
		Users.Remove(Package);
	}
	// Newly wired, unsaved nodes need not be in CachedDependents yet.
	for (TObjectIterator<UK2Node_CallFunction> It; It; ++It)
	{
		if (It->IsTemplate() || It->FunctionReference.GetMemberName() != Name) continue;
		const UFunction* Target = It->GetTargetFunction();
		if (Target && Target->GetOuterUClass()->ClassGeneratedBy == &Asset)
		{
			Users.AddUnique(It->GetOutermost()->GetFName());
			break;
		}
	}
	if (!Dependents.IsEmpty() || !Users.IsEmpty() || (bPersistent && Registry.IsLoadingAssets() && Asset.GetOutermost()->GetFileSize() > 0))
	{
		const FString Reason = !Dependents.IsEmpty() ? GetNameSafe(Dependents[0]) :
			!Users.IsEmpty() ? Users[0].ToString() : TEXT("asset discovery is still in progress");
		Error = FString(bRemoving ? TEXT("Cannot safely delete published function ") : TEXT("Cannot safely change the published signature of ")) + Name.ToString() + TEXT(" (") +
			Reason + TEXT("). Keep the existing function and add a new one, or migrate callers first.");
		return false;
	}
	return true;
}

static bool Omitted(const UEdGraph* Graph, TConstArrayView<FClingMethodSignature> Methods)
{
	return Graph && Graph->GetFName() != K2::FN_UserConstructionScript &&
		!Methods.ContainsByPredicate([Graph](const auto& M) { return FName(*M.Name) == Graph->GetFName(); });
}

bool CheckGraphs(UClingScriptBlueprint& Asset, TConstArrayView<FClingMethodSignature> Methods, FString& Error, bool* ChangesGraphs)
{
	if (ChangesGraphs) *ChangesGraphs = false;
	for (const auto& Method : Methods)
	{
		const FName Name(*Method.Name);
		UEdGraph* Graph = FindGraph(Asset, Name);
		if (!Graph)
		{
			if (ChangesGraphs) *ChangesGraphs = true;
			if (Method.bOverride && Asset.ParentClass && Asset.ParentClass->FindFunctionByName(Name)) continue;
			if (FBlueprintEditorUtils::IsGraphNameUnique(&Asset, Name) &&
				(!Asset.ParentClass || !Asset.ParentClass->FindFunctionByName(Name))) continue;
			Error = TEXT("This function name is already in use: ") + Method.Name;
			return false;
		}
		bool bOwned = false;
		if (Matches(*Graph, Method, bOwned)) continue;
		if (ChangesGraphs) *ChangesGraphs = true;
		if (!bOwned)
		{
			Error = TEXT("Cannot replace a graph with custom nodes: ") + Method.Name;
			return false;
		}
		if (MetadataChange(*Graph, Method)) continue;
		if (!CanChangeFunction(Asset, Name, false, Error)) return false;
	}
	for (UEdGraph* Graph : Asset.FunctionGraphs)
	{
		if (!Omitted(Graph, Methods)) continue;
		if (ChangesGraphs) *ChangesGraphs = true;
		bool bOwned = false;
		Matches(*Graph, FClingMethodSignature::Legacy(Graph->GetName()), bOwned);
		TArray<UK2Node_FunctionEntry*> Entries;
		TArray<UK2Node_FunctionResult*> Results;
		Graph->GetNodesOfClass(Entries);
		Graph->GetNodesOfClass(Results);
		if (!Asset.bHasMethodDraft || !bOwned || Entries.Num() != 1 || Results.Num() != 1)
		{
			Error = TEXT("Cannot remove a custom or unedited graph: ") + Graph->GetName();
			return false;
		}
		if (!CanChangeFunction(Asset, Graph->GetFName(), true, Error)) return false;
	}
	return true;
}

bool MakeParameterPin(const FClingMethodParameter& Param, FEdGraphPinType& Pin, FString& Error,
	const TMap<FString, FString>* VisibleClasses)
{
	if (!Param.ScriptPath.IsEmpty())
	{
		const auto* Other = FindObject<UClingScriptBlueprint>(nullptr, *Param.ScriptPath);
		if (!Other || !Other->GeneratedClass)
		{
			Error = TEXT("Cannot resolve the Script Blueprint parameter ") + Param.Name;
			return false;
		}
		Pin.PinCategory = K2::PC_Object;
		Pin.PinSubCategoryObject = Other->GeneratedClass;
	}
	else if (!MakeMethodPin(Param.Type, Pin, Error, VisibleClasses)) return false;
	if (!Param.IsOutput())
	{
		Pin.bIsReference = Param.Mode != EClingParameterMode::Value || Pin.IsContainer();
		Pin.bIsConst = Pin.bIsReference && Param.Mode != EClingParameterMode::InOut;
	}
	return true;
}

static bool FillGraph(UEdGraph& Graph, UClingScriptBlueprint& Asset, const FClingMethodSignature& Method, FString& Error)
{
	UFunction* Bridge = UClingBlueprintFunctionLibrary::StaticClass()->FindFunctionByName(
		GET_FUNCTION_NAME_CHECKED(UClingBlueprintFunctionLibrary, InvokeClingFrame));
	if (!Bridge) return false;
	UClass* Base = nullptr;
	if (Method.bOverride)
	{
		UFunction* Parent = Asset.ParentClass->FindFunctionByName(Graph.GetFName());
		if (!Parent || !K2::CanKismetOverrideFunction(Parent)) return false;
		Base = Parent->GetOuterUClass();
	}
	FBlueprintEditorUtils::CreateFunctionGraph<UClass>(&Asset, &Graph, !Base, Base);
	if (Base)
	{
		// K2 inserts an automatic call to the parent in a new override graph.
		// The script decides whether and when to call Super.
		TArray<UK2Node_CallParentFunction*> Automatic;
		Graph.GetNodesOfClass(Automatic);
		for (auto* ParentCall : Automatic)
		{
			ParentCall->BreakAllNodeLinks();
			Graph.RemoveNode(ParentCall);
		}
	}
	TArray<UK2Node_FunctionEntry*> Entries;
	Graph.GetNodesOfClass(Entries);
	if (Entries.Num() != 1) return false;
	UK2Node_FunctionEntry* Entry = Entries[0];
	ClingFunctionMetadata::Apply(*Entry, Method);
	UK2Node_FunctionResult* Result = FBlueprintEditorUtils::FindOrCreateFunctionResultNode(Entry);
	if (!Result) return false;

	TArray<UEdGraphPin*> FunctionPins;
	TArray<FEdGraphPinType> TypesForCall;
	TArray<bool> Outputs;
	auto Add = [&](FName Name, const FString& Type, bool bOut, const FClingMethodParameter* Param)
	{
		FEdGraphPinType Pin;
		if (Param ? !MakeParameterPin(*Param, Pin, Error, &Method.ScriptClassPaths) :
			!MakeMethodPin(Type, Pin, Error, &Method.ScriptClassPaths)) return false;
		FEdGraphPinType BridgeType = Pin;
		BridgeType.bIsReference = BridgeType.bIsConst = false;
		TypesForCall.Add(MoveTemp(BridgeType));
		Outputs.Add(bOut);
		UEdGraphPin* Port = Base
			? (bOut ? Result->FindPin(Name, EGPD_Input) : Entry->FindPin(Name, EGPD_Output))
			: (bOut ? Result->CreateUserDefinedPin(Name, Pin, EGPD_Input, false)
				: Entry->CreateUserDefinedPin(Name, Pin, EGPD_Output, false));
		if (!Port || Port->PinName != Name) return false;
		if (!Base && Param && !Param->Default.IsEmpty())
		{
			GetDefault<K2>()->SetPinAutogeneratedDefaultValue(Port, Param->PinDefault);
			Entry->UserDefinedPins.Last()->PinDefaultValue = Param->PinDefault;
		}
		FunctionPins.Add(Port);
		return true;
	};
	for (const FClingMethodParameter& Param : Method.Parameters)
		if (!Add(FName(*Param.Name), Param.Type, Param.IsOutput(), &Param)) return false;
	if (Method.HasReturn() && !Add(K2::PN_ReturnValue, Method.Type, true, nullptr)) return false;

	FGraphNodeCreator<UK2Node_ClingMethodCall> Creator(Graph);
	UK2Node_ClingMethodCall* Call = Creator.CreateNode();
	Call->SetFromFunction(Bridge);
	StoreDeclaration(*Call, Method);
	Call->ArgumentTypes = MoveTemp(TypesForCall);
	Call->OutputFlags = MoveTemp(Outputs);
	Call->NodePosX = Entry->NodePosX + 350;
	Result->NodePosX = Call->NodePosX + 450;
	Creator.Finalize();

	UEdGraphPin* Start = Entry->FindPin(K2::PN_Then);
	UEdGraphPin* Finish = Result->FindPin(K2::PN_Execute);
	UEdGraphPin* Exec = Call->FindPin(K2::PN_Execute);
	UEdGraphPin* Then = Call->FindPin(K2::PN_Then);
	if (!Start || !Finish || !Exec || !Then) return false;
	Start->BreakLinkTo(Finish);
	Start->MakeLinkTo(Exec);
	Then->MakeLinkTo(Finish);
	for (int32 I = 0; I < FunctionPins.Num(); ++I)
	{
		UEdGraphPin* Arg = Call->FindPin(UK2Node_ClingMethodCall::ArgumentName(I));
		if (!Arg) return false;
		FunctionPins[I]->MakeLinkTo(Arg);
	}
	return true;
}

void FGraphEdits::Restore(UClingScriptBlueprint& Asset)
{
	for (auto& Undo : RevertMetadata) Undo();
	for (auto& Pair : Replaced) Pair.Key->Nodes = MoveTemp(Pair.Value);
	if (!Added.IsEmpty()) FBlueprintEditorUtils::RemoveGraphs(&Asset, Added);
	for (int32 I = Removed.Num() - 1; I >= 0; --I)
		Asset.FunctionGraphs.Insert(Removed[I].Value.Get(), Removed[I].Key);
	if (!Replaced.IsEmpty() || !RevertMetadata.IsEmpty() || !Removed.IsEmpty())
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&Asset);
}

void FGraphEdits::CommitRemovals(UClingScriptBlueprint& Asset)
{
	for (const auto& Item : Removed)
		FBlueprintEditorUtils::RemoveGraph(&Asset, Item.Value.Get(), EGraphRemoveFlags::None);
}

bool EnsureGraphs(UClingScriptBlueprint& Asset, TConstArrayView<FClingMethodSignature> Methods, FGraphEdits& Edits, FString& Error)
{
	// Detach only. The original graph, pins and outer must survive a failed compile.
	for (int32 I = Asset.FunctionGraphs.Num() - 1; I >= 0; --I)
	{
		UEdGraph* Graph = Asset.FunctionGraphs[I];
		if (!Omitted(Graph, Methods)) continue;
		Asset.Modify();
		Edits.Removed.Emplace(I, TStrongObjectPtr<UEdGraph>(Graph));
		Asset.FunctionGraphs.RemoveAt(I);
	}
	for (const auto& Method : Methods)
	{
		const FName Name(*Method.Name);
		UEdGraph* Graph = FindGraph(Asset, Name);
		bool bOwned = false;
		if (Graph && Matches(*Graph, Method, bOwned)) continue;
		Asset.Modify();
		if (Graph)
		{
			if (!bOwned) return false;
			if (UK2Node_ClingMethodCall* Call = MetadataChange(*Graph, Method))
			{
				// Editing a label or tooltip must not replace nodes, pins or graph GUIDs.
				TArray<UK2Node_FunctionEntry*> Entries;
				Graph->GetNodesOfClass(Entries);
				auto* Entry = Entries[0];
				Edits.RevertMetadata.Add([Entry, Call, Data = Entry->MetaData, Flags = Entry->GetExtraFlags(),
					Stamp = Call->Declaration, PinMetadata = Call->ParameterMetadata]
				{
					Entry->MetaData = Data;
					Entry->SetExtraFlags(Flags);
					Call->Declaration = Stamp;
					Call->ParameterMetadata = PinMetadata;
				});
				Entry->Modify();
				Call->Modify();
				ClingFunctionMetadata::Apply(*Entry, Method);
				StoreDeclaration(*Call, Method);
				continue;
			}
			Graph->Modify();
			Edits.Replaced.Add(Graph, MoveTemp(Graph->Nodes));
		}
		else
		{
			Graph = FBlueprintEditorUtils::CreateNewGraph(&Asset, Name, UEdGraph::StaticClass(), K2::StaticClass());
			if (!Graph) return false;
			Edits.Added.Add(Graph);
			Asset.FunctionGraphs.Add(Graph);
		}
		if (!FillGraph(*Graph, Asset, Method, Error))
		{
			if (Error.IsEmpty()) Error = TEXT("Could not create the Blueprint function graph for ") + Method.Name;
			return false;
		}
	}
	if (Edits.Changed())
		FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&Asset);
	if (Asset.Status != BS_UpToDate && Asset.Status != BS_UpToDateWithWarnings)
		FKismetEditorUtilities::CompileBlueprint(&Asset);
	if (!Asset.GeneratedClass || Asset.Status == BS_Error)
	{
		Error = TEXT("Blueprint compilation failed. See the Blueprint compiler log.");
		return false;
	}
	for (const auto& Item : Edits.Removed)
	{
		if (Asset.GeneratedClass->FindFunctionByName(Item.Value->GetFName(), EIncludeSuperFlag::ExcludeSuper))
		{
			Error = TEXT("Blueprint still contains the deleted function ") + Item.Value->GetName();
			return false;
		}
	}
	for (const auto& Signature : Methods)
	{
		const FName Name(*Signature.Name);
		UFunction* Method = Asset.GeneratedClass->FindFunctionByName(Name, EIncludeSuperFlag::ExcludeSuper);
		if (!Method || !Method->HasAnyFunctionFlags(FUNC_BlueprintCallable) ||
			(Signature.bOverride && Method->GetSuperFunction() != Asset.ParentClass->FindFunctionByName(Name)))
		{
			Error = TEXT("Missing Blueprint function ") + Signature.Name;
			return false;
		}
	}
	return true;
}

bool Build(UClingScriptBlueprint& Asset, FString& Error)
{
	// All authoring surfaces share a single C++ class pipeline.
	return FClingScriptDocument::Compile(Asset, Error);
}
}
