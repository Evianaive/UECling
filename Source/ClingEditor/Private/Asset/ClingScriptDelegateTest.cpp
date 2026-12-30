#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "ClingScriptBlueprint.h"
#include "BlueprintActionDatabase.h"
#include "BlueprintDelegateNodeSpawner.h"
#include "Editor.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "K2Node_AddDelegate.h"
#include "K2Node_AssignDelegate.h"
#include "K2Node_CallDelegate.h"
#include "K2Node_RemoveDelegate.h"
#include "K2Node_CreateDelegate.h"
#include "K2Node_FunctionEntry.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "UObject/SavePackage.h"
#include "UObject/UnrealType.h"

namespace ClingScriptDelegateTest
{
// Exercise the same Bind Event and Create Event nodes a Blueprint author uses.
// Nothing in this graph writes to the delegate's invocation list directly.
static UBlueprint* MakeListener(UClingScriptBlueprint& Script, UPackage* Package, FName Name)
{
	using K2 = UEdGraphSchema_K2;
	auto* BP = FKismetEditorUtilities::CreateBlueprint(Script.GeneratedClass, Package, Name,
		BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), TEXT("ClingDispatcherTest"));
	if (!BP) return nullptr;
	auto* Field = FindFProperty<FMulticastDelegateProperty>(Script.GeneratedClass, TEXT("OnChanged"));
	if (!Field) return nullptr;
	auto* Graph = FBlueprintEditorUtils::CreateNewGraph(BP, TEXT("Subscribe"), UEdGraph::StaticClass(), K2::StaticClass());
	FBlueprintEditorUtils::CreateFunctionGraph<UClass>(BP, Graph, true, nullptr);
	TArray<UK2Node_FunctionEntry*> Entries;
	Graph->GetNodesOfClass(Entries);
	if (Entries.Num() != 1) return nullptr;
	FGraphNodeCreator<UK2Node_AddDelegate> BindCreator(*Graph);
	auto* Bind = BindCreator.CreateNode();
	Bind->SetFromProperty(Field, true, BP->SkeletonGeneratedClass);
	BindCreator.Finalize();
	FGraphNodeCreator<UK2Node_CreateDelegate> Create(*Graph);
	auto* Event = Create.CreateNode();
	Create.Finalize();
	const auto* Schema = GetDefault<K2>();
	if (!Schema->TryCreateConnection(Entries[0]->FindPin(K2::PN_Then), Bind->FindPin(K2::PN_Execute)) ||
		!Schema->TryCreateConnection(Event->GetDelegateOutPin(), Bind->GetDelegatePin())) return nullptr;
	Event->SetFunction(TEXT("Receive"));
	BP->FunctionGraphs.Add(Graph);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
	FKismetEditorUtilities::CompileBlueprint(BP, EBlueprintCompileOptions::SkipSave);
	return BP->Status == BS_Error ? nullptr : BP;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptDelegateTest, "UECling.ScriptBlueprint.Assignable",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptDelegateTest::RunTest(const FString&)
{
	// Only the opt-in, two-Editor test creates files. Normal runs stay transient.
	FString Fixture;
	const bool bSave = FParse::Value(FCommandLine::Get(), TEXT("ClingDispatcherSave="), Fixture);
	const bool bLoad = FParse::Value(FCommandLine::Get(), TEXT("ClingDispatcherLoad="), Fixture);
	const bool bPersistent = bSave || bLoad;
	if (bPersistent && (bSave == bLoad || !Fixture.StartsWith(TEXT("/Game/ClingDispatcher_")) ||
		!FPackageName::IsValidLongPackageName(Fixture))) return false;
	const FString Id = bPersistent ? FString() : FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FName Name(*(TEXT("BP_Signals") + Id)), ListenerName(*(TEXT("BP_Listener") + Id));
	const FString Package = Fixture / Name.ToString(), ListenerPackage = Fixture / ListenerName.ToString();
	if (bSave && (FPackageName::DoesPackageExist(Package) || FPackageName::DoesPackageExist(ListenerPackage))) return false;
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	TStrongObjectPtr<UClingScriptBlueprint> BP(bLoad
		? LoadObject<UClingScriptBlueprint>(nullptr, *(Package + TEXT(".") + Name.ToString()))
		: Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			bSave ? CreatePackage(*Package) : GetTransientPackage(), Name,
			(bSave ? RF_Public | RF_Standalone : RF_Transient) | RF_Transactional, nullptr, GWarn)));
	if (!TestNotNull(TEXT("Script Blueprint"), BP.Get())) return false;
	const FString Source = FClingScriptDocument::EmptyClass(*BP).Replace(TEXT("UCLASS()"),
		TEXT("DECLARE_DYNAMIC_MULTICAST_DELEGATE(FClingSignal);\n")
		TEXT("DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FClingScoreChanged, int32, Score);\n")
		TEXT("DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FClingReport, int32, Count, const FString&, Label);\n")
		TEXT("UCLASS(Blueprintable)")).Replace(TEXT("};"), TEXT("")) +
		TEXT("UPROPERTY(BlueprintAssignable, Category=\"Score|Events\") FClingScoreChanged OnChanged;\n")
		TEXT("UPROPERTY(BlueprintAssignable, BlueprintCallable) FClingScoreChanged OnOther;\n")
		TEXT("UPROPERTY(BlueprintAssignable) FClingSignal OnReady;\n")
		TEXT("UPROPERTY(BlueprintAssignable) FClingReport OnReport;\n")
		TEXT("UPROPERTY() int32 Last;\n")
		TEXT("UFUNCTION(BlueprintCallable) void Receive(int32 Score) { Last = Score; }\n")
		TEXT("UFUNCTION(BlueprintCallable) void Report(int32 Count, const FString& Label) { Last = Count + Label.Len(); }\n")
		TEXT("UFUNCTION(BlueprintCallable) void Send(int32 Score) { OnChanged.Broadcast(Score); }\n")
		TEXT("UFUNCTION(BlueprintCallable) void SendReport() { OnReport.Broadcast(20, FString(TEXT(\"Hi\"))); }\n};\n");
	FClingScriptDocument Doc;
	FString Error;
	auto Reject = [&](const FString& Text, const TCHAR* Reason)
	{
		TestFalse(Reason, FClingScriptDocument::Parse(*BP, Text, Doc, Error));
		TestTrue(TEXT("Actionable diagnostic"), !Error.IsEmpty());
	};
	Reject(Source.Replace(TEXT("FClingScoreChanged OnChanged"), TEXT("int32 OnChanged")), TEXT("Not a multicast delegate"));
	Reject(Source.Replace(TEXT("DECLARE_DYNAMIC_MULTICAST_DELEGATE("), TEXT("DECLARE_MULTICAST_DELEGATE(")),
		TEXT("Non-dynamic delegate"));
	Reject(Source.Replace(TEXT("_OneParam("), TEXT("_TwoParams(")), TEXT("Bad arity"));
	Reject(Source.Replace(TEXT("int32, Score"), TEXT("int32&, Score")), TEXT("Mutable reference"));
	Reject(Source.Replace(TEXT("FString&, Label"), TEXT("FString&, Count")), TEXT("Duplicate input"));
	Reject(Source.Replace(TEXT("UPROPERTY()"), TEXT("UPROPERTY(meta=(UEClingDelegateType=\"FSpoof\"))")), TEXT("Reserved metadata"));
	if (!FClingScriptDocument::Parse(*BP, Source, Doc, Error)) { AddError(Error); return false; }
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest to run the Worker and the Blueprint listener."));
		return true;
	}
	auto Compile = [&](const FString& Text)
	{
		FClingScriptDocument::SetDraft(*BP, Text);
		if (FClingScriptDocument::Compile(*BP, Error)) return true;
		AddError(Error);
		return false;
	};
	if (bLoad)
	{
		if (!TestEqual(TEXT("Saved source"), BP->MethodDocument, Source)) return false;
		if (!FClingScriptDocument::RestoreAccepted(*BP, Error)) { AddError(Error); return false; }
	}
	else if (!Compile(Source)) return false;
	TestEqual(TEXT("One signature graph per property"), BP->DelegateSignatureGraphs.Num(), 4);
	for (UClass* Class : { BP->GeneratedClass.Get(), BP->SkeletonGeneratedClass.Get() })
	{
		auto* Changed = FindFProperty<FMulticastInlineDelegateProperty>(Class, TEXT("OnChanged"));
		auto* Other = FindFProperty<FMulticastInlineDelegateProperty>(Class, TEXT("OnOther"));
		auto* Ready = FindFProperty<FMulticastInlineDelegateProperty>(Class, TEXT("OnReady"));
		if (!TestTrue(TEXT("Generated dispatchers"), Changed && Other && Ready && Changed->SignatureFunction &&
			Other->SignatureFunction && Ready->SignatureFunction)) return false;
		TestTrue(TEXT("Bindable without Blueprint broadcast"), Changed->HasAnyPropertyFlags(CPF_BlueprintAssignable) &&
			!Changed->HasAnyPropertyFlags(CPF_BlueprintCallable));
		TestTrue(TEXT("Explicit broadcast"), Other->HasAllPropertyFlags(CPF_BlueprintAssignable | CPF_BlueprintCallable));
		TestEqual(TEXT("Category"), Changed->GetMetaData(TEXT("Category")), FString(TEXT("Score|Events")));
		TestTrue(TEXT("Distinct events sharing an input type"), Changed->SignatureFunction != Other->SignatureFunction &&
			Changed->SignatureFunction->IsSignatureCompatibleWith(Other->SignatureFunction));
		TestTrue(TEXT("No parameters"), Ready->SignatureFunction->NumParms == 0);
	}
	// Ask the editor's real action database as well. Constructing a node
	// manually would otherwise pass even if nobody could find it in a menu.
	if (bPersistent)
	{
		auto& Database = FBlueprintActionDatabase::Get();
		Database.RefreshAssetActions(BP.Get());
		const auto* Actions = Database.GetAllActions().Find(FObjectKey(BP.Get()));
		if (!TestNotNull(TEXT("Actions for saved SBP"), Actions)) return false;
		auto HasNode = [&](FName Field, UClass* Node)
		{
			for (const UBlueprintNodeSpawner* Action : *Actions)
			{
				const auto* Spawner = Cast<UBlueprintDelegateNodeSpawner>(Action);
				if (Spawner && Spawner->NodeClass == Node && Spawner->GetDelegateProperty() &&
					Spawner->GetDelegateProperty()->GetFName() == Field) return true;
			}
			return false;
		};
		TestTrue(TEXT("Bind Event in action menu"), HasNode(TEXT("OnChanged"), UK2Node_AddDelegate::StaticClass()));
		TestTrue(TEXT("Unbind Event in action menu"), HasNode(TEXT("OnChanged"), UK2Node_RemoveDelegate::StaticClass()));
		TestTrue(TEXT("Assign in action menu"), HasNode(TEXT("OnChanged"), UK2Node_AssignDelegate::StaticClass()));
		TestFalse(TEXT("No Call for assignable alone"), HasNode(TEXT("OnChanged"), UK2Node_CallDelegate::StaticClass()));
		TestTrue(TEXT("Call for callable"), HasNode(TEXT("OnOther"), UK2Node_CallDelegate::StaticClass()));
	}
	TStrongObjectPtr<UBlueprint> Child(bLoad
		? LoadObject<UBlueprint>(nullptr, *(ListenerPackage + TEXT(".") + ListenerName.ToString()))
		: ClingScriptDelegateTest::MakeListener(*BP, bSave ? CreatePackage(*ListenerPackage) : GetTransientPackage(), ListenerName));
	if (!TestNotNull(TEXT("Regular Blueprint Bind Event compiled"), Child.Get())) return false;
	if (bSave)
	{
		auto Save = [](UBlueprint& Asset)
		{
			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Public | RF_Standalone;
			const FString File = FPackageName::LongPackageNameToFilename(Asset.GetOutermost()->GetName(), FPackageName::GetAssetPackageExtension());
			return !FPaths::FileExists(File) && UPackage::SavePackage(Asset.GetOutermost(), &Asset, *File, Args);
		};
		if (!TestTrue(TEXT("Save event source and listener"), Save(*BP) && Save(*Child))) return false;
	}
	FActorSpawnParameters Params;
	Params.ObjectFlags = RF_Transient;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	TStrongObjectPtr<AActor> Obj(GEditor->GetEditorWorldContext().World()->SpawnActor<AActor>(Child->GeneratedClass, Params));
	if (!TestNotNull(TEXT("Listener in the editor world"), Obj.Get())) return false;
	ON_SCOPE_EXIT { if (Obj.IsValid()) Obj->Destroy(); };
	FEditorScriptExecutionGuard Guard;
	auto Invoke = [&](FName Function, void* Args = nullptr)
	{
		auto* Method = Obj->FindFunction(Function);
		if (!TestNotNull(*Function.ToString(), Method)) return;
		Obj->ProcessEvent(Method, Args);
	};
	auto* Last = FindFProperty<FIntProperty>(Obj->GetClass(), TEXT("Last"));
	if (!TestNotNull(TEXT("Listener state"), Last)) return false;
	auto Value = [&]() { return Last->GetPropertyValue_InContainer(Obj.Get()); };
	int32 Amount = 37;
	Invoke(TEXT("Send"), &Amount);
	TestEqual(TEXT("No bindings yet"), Value(), 0);
	Invoke(TEXT("Subscribe"));
	auto* Event = FindFProperty<FMulticastInlineDelegateProperty>(Obj->GetClass(), TEXT("OnChanged"));
	if (!TestNotNull(TEXT("Inherited event"), Event)) return false;
	TestTrue(TEXT("K2 installed the binding"),
		Event->GetMulticastDelegate(Event->ContainerPtrToValuePtr<void>(Obj.Get()))->IsBound());
	Invoke(TEXT("Send"), &Amount);
	TestEqual(TEXT("Blueprint-bound callback after Broadcast"), Value(), 37);
	FScriptDelegate Handler;
	Handler.BindUFunction(Obj.Get(), TEXT("Report"));
	auto* Report = FindFProperty<FMulticastInlineDelegateProperty>(Obj->GetClass(), TEXT("OnReport"));
	if (!TestNotNull(TEXT("Report event"), Report)) return false;
	Report->AddDelegate(Handler, Obj.Get());
	Invoke(TEXT("SendReport"));
	TestEqual(TEXT("Multiple arguments including const FString&"), Value(), 22);
	Report->RemoveDelegate(Handler, Obj.Get());
	const FGuid Guid = BP->NewVariables[0].VarGuid;
	const auto* Graph = BP->DelegateSignatureGraphs[0].Get();
	const FString Edited = Source.Replace(TEXT("Broadcast(Score)"), TEXT("Broadcast(Score + 5)"));
	if (!Compile(Edited)) return false;
	TestTrue(TEXT("Body edit preserves the dispatcher's identity"),
		BP->DelegateSignatureGraphs.Num() == 4 && BP->DelegateSignatureGraphs[0] == Graph && BP->NewVariables[0].VarGuid == Guid);
	Invoke(TEXT("Send"), &Amount);
	TestEqual(TEXT("Original binding receives new code"), Value(), 42);
	FClingScriptDocument::SetDraft(*BP, Edited.Replace(TEXT("int32, Score"), TEXT("float, Score")));
	TestFalse(TEXT("Refuse signature drift"), FClingScriptDocument::Compile(*BP, Error));
	TestTrue(TEXT("Signature diagnosis"), Error.Contains(TEXT("signature")));
	Amount = 100;
	Invoke(TEXT("Send"), &Amount);
	TestEqual(TEXT("Bad draft preserves published callback"), Value(), 105);
	Invoke(TEXT("SendReport"));
	TestEqual(TEXT("Unbound callback is silent"), Value(), 105);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNativeDelegateTest, "UECling.ScriptBlueprint.NativeDispatcher",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNativeDelegateTest::RunTest(const FString&)
{
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = UObject::StaticClass();
	const FName Name(*(TEXT("BP_AudioEvents_") + FGuid::NewGuid().ToString(EGuidFormats::Digits)));
	TStrongObjectPtr<UClingScriptBlueprint> BP(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), GetTransientPackage(), Name, RF_Transient | RF_Transactional, nullptr, GWarn)));
	if (!TestNotNull(TEXT("UObject event source"), BP.Get())) return false;
	const FString Source = FClingScriptDocument::EmptyClass(*BP).Replace(TEXT("UCLASS()"),
		TEXT("#include \"Components/AudioComponent.h\"\nUCLASS()")).Replace(TEXT("};"), TEXT("")) +
		TEXT("UPROPERTY(BlueprintAssignable, BlueprintAuthorityOnly) FOnAudioVirtualizationChanged OnVirtualized;\n")
		TEXT("UPROPERTY(BlueprintAssignable) FOnAudioFinished OnComplete;\n")
		TEXT("UPROPERTY() int32 Counter;\n")
		TEXT("UFUNCTION(BlueprintCallable) void Changed(bool bIsVirtualized) { if (bIsVirtualized) ++Counter; }\n")
		TEXT("UFUNCTION(BlueprintCallable) void Finish() { Counter += 10; }\n")
		TEXT("UFUNCTION(BlueprintCallable) void Run() {\n")
		TEXT("  OnVirtualized.AddUniqueDynamic(this, &ThisClass::Changed);\n")
		TEXT("  OnComplete.AddUniqueDynamic(this, &ThisClass::Finish);\n")
		TEXT("  OnVirtualized.Broadcast(true); OnComplete.Broadcast();\n")
		TEXT("  OnComplete.RemoveDynamic(this, &ThisClass::Finish); OnComplete.Broadcast();\n")
		TEXT("}\n};\n");
	const FString Text = Source.Replace(TEXT("ThisClass::"), *(TEXT("U") + Name.ToString() + TEXT("::")));
	FClingScriptDocument Doc;
	FString Error;
	if (!FClingScriptDocument::Parse(*BP, Text, Doc, Error)) { AddError(Error); return false; }
	TestEqual(TEXT("Native delegate types"), Doc.Delegates.Num(), 2);
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	FClingScriptDocument::SetDraft(*BP, Text);
	if (!FClingScriptDocument::Compile(*BP, Error)) { AddError(Error); return false; }
	auto* Field = FindFProperty<FMulticastInlineDelegateProperty>(BP->GeneratedClass, TEXT("OnVirtualized"));
	if (!TestTrue(TEXT("Native signature"), Field && Field->SignatureFunction && Field->SignatureFunction->NumParms == 1)) return false;
	TestTrue(TEXT("Delegate flags"), Field->HasAllPropertyFlags(CPF_BlueprintAssignable | CPF_BlueprintAuthorityOnly) &&
		!Field->HasAnyPropertyFlags(CPF_BlueprintCallable));
	FEditorScriptExecutionGuard Guard;
	TStrongObjectPtr<UObject> Object(NewObject<UObject>(GetTransientPackage(), BP->GeneratedClass));
	auto* Entry = Object->FindFunction(TEXT("Run"));
	auto* Counter = FindFProperty<FIntProperty>(BP->GeneratedClass, TEXT("Counter"));
	if (!TestTrue(TEXT("Event fixture"), Entry && Counter)) return false;
	Object->ProcessEvent(Entry, nullptr);
	TestEqual(TEXT("Native signatures and C++ binding"), Counter->GetPropertyValue_InContainer(Object.Get()), 11);
	return true;
}

#endif
