#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingViewTestUtils.h"
#include "Asset/SClingDispatcherForm.h"
#include "Asset/SClingScriptViews.h"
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
#include "SGraphActionMenu.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SEditableTextBox.h"

namespace ClingScriptDelegateTest
{
// Exercise the same Bind Event and Create Event nodes a Blueprint author uses.
// Nothing in this graph writes to the delegate's invocation list directly.
static UBlueprint* MakeListener(UClingScriptBlueprint& Script, UPackage* Package, FName Name, FName Signal = TEXT("OnChanged"))
{
	using K2 = UEdGraphSchema_K2;
	auto* BP = FKismetEditorUtilities::CreateBlueprint(Script.GeneratedClass, Package, Name,
		BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), TEXT("ClingDispatcherTest"));
	if (!BP) return nullptr;
	auto* Field = FindFProperty<FMulticastDelegateProperty>(Script.GeneratedClass, Signal);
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

static bool Save(UBlueprint& Asset)
{
	FSavePackageArgs Args;
	Args.TopLevelFlags = RF_Public | RF_Standalone;
	const FString File = FPackageName::LongPackageNameToFilename(Asset.GetOutermost()->GetName(), FPackageName::GetAssetPackageExtension());
	return !FPaths::FileExists(File) && UPackage::SavePackage(Asset.GetOutermost(), &Asset, *File, Args);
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
		using ClingScriptDelegateTest::Save;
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
	FClingDispatcherEdit Edit;
	TestTrue(TEXT("Native dispatcher loads read-only input types"), Edit.Load(*BP, Doc, TEXT("OnVirtualized")) &&
		Edit.bNative && !Edit.CanEditInputs() && Edit.Inputs.Num() == 1);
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

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingDispatcherViewTest, "UECling.ScriptBlueprint.DispatcherEditor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingDispatcherViewTest::RunTest(const FString&)
{
	using EView = SClingScriptViews::EView;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest to exercise the dispatcher editor and a regular Blueprint listener."));
		return true;
	}
	FString Fixture, Folder;
	const bool bSave = FParse::Value(FCommandLine::Get(), TEXT("ClingDispatcherSave="), Fixture);
	const bool bLoad = FParse::Value(FCommandLine::Get(), TEXT("ClingDispatcherLoad="), Fixture);
	if ((bSave || bLoad) && (bSave == bLoad || !Fixture.StartsWith(TEXT("/Game/ClingDispatcher_")) ||
		!FPackageName::IsValidLongPackageName(Fixture))) return false;
	const FString Id = bSave || bLoad ? FString() : FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FName Name(*(TEXT("BP_ScoreEmitter") + Id)), ListenerName(*(TEXT("BP_ScoreListener") + Id));
	const FString TypeName = TEXT("F") + Name.ToString() + TEXT("_OnScoreChanged");
	const FString PropertyText = TypeName + TEXT(" OnScoreChanged;");
	const FString Package = Fixture / Name.ToString(), ListenerPackage = Fixture / ListenerName.ToString();
	if (bSave && (FPackageName::DoesPackageExist(Package) || FPackageName::DoesPackageExist(ListenerPackage))) return false;
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	TStrongObjectPtr<UClingScriptBlueprint> BP(bLoad
		? LoadObject<UClingScriptBlueprint>(nullptr, *(Package + TEXT(".") + Name.ToString()))
		: Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			bSave ? CreatePackage(*Package) : GetTransientPackage(), Name,
			(bSave ? RF_Public | RF_Standalone : RF_Transient) | RF_Transactional, nullptr, GWarn)));
	if (!TestNotNull(TEXT("Script Blueprint"), BP.Get())) return false;
	if (!bLoad) FClingScriptDocument::SetDraft(*BP, FClingScriptDocument::EmptyClass(*BP));
	const auto View = SNew(SClingScriptViews, BP.Get());
	const bool bScreenshot = FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), Folder);
	TSharedPtr<SWindow> Window;
	if (bScreenshot)
	{
		Window = SNew(SWindow).ClientSize(FVector2D(1200, 740))[View];
		FSlateApplication::Get().AddWindow(Window.ToSharedRef());
	}
	ON_SCOPE_EXIT { if (Window) Window->RequestDestroyWindow(); };
	auto Capture = [&](const TCHAR* File)
	{
		if (bScreenshot) TestTrue(File, ClingViewTest::Capture(View, Folder, File));
	};
	auto Check = [&](const TCHAR* Label, bool bOk)
	{
		if (TestTrue(Label, bOk)) return true;
		AddError(View->Status.ToString());
		return false;
	};
	auto Select = [&](const TCHAR* Member)
	{
		return Check(Member, View->Tree && (View->Selected == Member ||
			(View->Tree->SelectItemByName(FName(Member), ESelectInfo::OnMouseClick) && View->Selected == Member)));
	};
	auto CheckRemove = [&](bool bDraft)
	{
		const auto Button = ClingViewTest::Find(View, TEXT("SButton"), TEXT("UECling.Dispatcher.Delete"));
		// Unattached NullRHI views get no Slate frame to evaluate bound visibility.
		if (Button && !Window) Button->UpdateAllAttributes();
		return Check(bDraft ? TEXT("Draft dispatcher can be deleted") : TEXT("Publishing hides Delete without reselection"),
			Button && Button->GetVisibility().IsVisible() == bDraft);
	};
	if (!bLoad)
	{
		// Code-first. The class is still a draft, and even the broadcast target
		// is intentionally missing until we author it in the dispatcher form.
		const FString Code = FClingScriptDocument::EmptyClass(*BP).Replace(TEXT("UCLASS()"), TEXT(
			"DECLARE_DYNAMIC_MULTICAST_DELEGATE_TwoParams(FRoundEnded, int32, Round, const FString&, Label);\n\n"
			"UCLASS(Blueprintable)")).Replace(TEXT("};"), TEXT(
			"\tUPROPERTY(BlueprintAssignable, Category=\"Rounds\")\n\tFRoundEnded OnRoundEnded;\n\n"
			"\tUPROPERTY() int32 Last;\n\n"
			"\tUFUNCTION(BlueprintCallable) void Receive(int32 Score) { Last = Score; }\n"
			"\tUFUNCTION(BlueprintCallable) void Send(int32 Score) { OnScoreChanged.Broadcast(Score); }\n};"));
		View->SwitchTo(EView::Text);
		if (!Check(TEXT("Source editor"), View->Code.IsValid())) return false;
		View->Code->SetText(FText::FromString(Code));
		View->SwitchTo(EView::Members);
		if (!Select(TEXT("OnRoundEnded"))) return false;
		View->EditDispatcher(false, false);
		auto Form = View->DispatcherForm;
		if (!Check(TEXT("Code inputs in the form"), Form && Form->Edit.Inputs.Num() == 2)) return false;
		TestTrue(TEXT("Name, access and category loaded"), Form->Edit.Name == TEXT("OnRoundEnded") &&
			Form->Edit.Flags == CPF_BlueprintAssignable && Form->Edit.Category == TEXT("Rounds") && Form->Edit.Inputs[1].bConstReference);
		Capture(TEXT("code-to-dispatcher.png"));
		Form->MoveInput(1, -1);
		Form->AddInput();
		Form->MoveInput(2, 0);
		View->CancelSignature();
		TestEqual(TEXT("Cancel leaves source intact"), BP->MethodDraft, Code);
		View->EditDispatcher(false, false);
		Form = View->DispatcherForm;
		if (!Form) return false;
		Form->MoveInput(1, -1);
		Form->Edit.Inputs[1].Name = TEXT("RoundIndex");
		View->AddMember();
		if (!Check(TEXT("Panel reorders macro inputs"), !View->DispatcherForm && BP->MethodDraft.Contains(
			TEXT("FRoundEnded, const FString&, Label, int32, RoundIndex)")))) return false;
		TestEqual(TEXT("Still unpublished"), BP->DelegateSignatureGraphs.Num(), 0);

		if (bScreenshot)
		{
			// OpenDocument rebuilt the list. Let Slate lay out its virtualized rows before finding the header.
			Capture(TEXT("dispatcher-section.png"));
			const auto NewButton = StaticCastSharedPtr<SButton>(ClingViewTest::Find(View->Tree.ToSharedRef(), TEXT("SButton"), TEXT("UECling.Dispatcher.New")));
			if (!Check(TEXT("Section add button exists"), NewButton.IsValid()) ||
				!Check(TEXT("Section add button enabled"), NewButton->IsEnabled())) return false;
			NewButton->SimulateClick();
		}
		else View->BeginAdd(SClingScriptViews::Dispatchers);
		Form = View->DispatcherForm;
		if (!Check(TEXT("Event Dispatchers plus button"), Form.IsValid())) return false;
		Form->UseDeclaration(TEXT("FRoundEnded"));
		TestTrue(TEXT("Reuse a declared signature"), !Form->Edit.CanEditInputs() && Form->Edit.Inputs.Num() == 2);
		Form->NameBox->SetText(INVTEXT("OnRoundEcho"));
		View->AddMember();
		if (!Check(TEXT("Shared dispatcher removable from menu"), !View->DispatcherForm && View->CanRemoveSelection() &&
			View->OpenMemberMenu().IsValid() && BP->MethodDraft.Contains(TEXT("FRoundEnded OnRoundEcho;")))) return false;
		View->DeleteMember(false);
		if (!Check(TEXT("Deleting a draft leaves original field and signature"), !View->Doc.Find(TEXT("OnRoundEcho")) &&
			View->Doc.Find(TEXT("OnRoundEnded")) && View->Doc.FindDelegate(TEXT("FRoundEnded")))) return false;
		View->BeginAdd(SClingScriptViews::Dispatchers);
		Form = View->DispatcherForm;
		if (!Form) return false;
		Form->UseDeclaration(TEXT("FRoundEnded"));
		Form->UseDeclaration({});
		Form->MoveInput(1, 0);
		Form->MoveInput(0, 0);
		const auto AddPin = StaticCastSharedPtr<SButton>(ClingViewTest::Find(Form.ToSharedRef(), TEXT("SButton"), TEXT("UECling.Dispatcher.AddInput")));
		const auto Apply = StaticCastSharedPtr<SButton>(ClingViewTest::Find(Form.ToSharedRef(), TEXT("SButton"), TEXT("UECling.Dispatcher.Apply")));
		if (!Check(TEXT("Dispatcher controls"), AddPin && Apply && AddPin->IsEnabled())) return false;
		AddPin->SimulateClick();
		Form->NameBox->SetText(INVTEXT("OnScoreChanged"));
		const auto Category = StaticCastSharedPtr<SEditableTextBox>(ClingViewTest::Find(Form.ToSharedRef(), TEXT("SEditableTextBox"), TEXT("UECling.Dispatcher.Category")));
		const auto InputName = StaticCastSharedPtr<SEditableTextBox>(ClingViewTest::Find(Form.ToSharedRef(), TEXT("SEditableTextBox"), TEXT("UECling.Dispatcher.InputName")));
		const auto Callable = StaticCastSharedPtr<SCheckBox>(ClingViewTest::Find(Form.ToSharedRef(), TEXT("SCheckBox"), TEXT("UECling.Dispatcher.BlueprintCallable")));
		if (!Check(TEXT("Name, category and access widgets"), Category && InputName && Callable)) return false;
		Category->SetText(INVTEXT("Score|Events"));
		InputName->SetText(INVTEXT("Score"));
		Callable->ToggleCheckedState();
		TestEqual(TEXT("Binding only"), Form->Edit.Flags, uint64(CPF_BlueprintAssignable));
		FEdGraphPinType Pin;
		Pin.PinCategory = UEdGraphSchema_K2::PC_String;
		Form->ChangeType(Pin, 0);
		TestEqual(TEXT("Pin picker to C++"), Form->Edit.Inputs[0].Type, FString(TEXT("FString")));
		Pin.PinCategory = UEdGraphSchema_K2::PC_Int;
		Form->ChangeType(Pin, 0);
		TestTrue(TEXT("Preview shows C++ flags and typed pin"), Form->Preview().ToString().Contains(TEXT("UPROPERTY(BlueprintAssignable,")) &&
			Form->Preview().ToString().Contains(TypeName + TEXT(", int32, Score")));
		Capture(TEXT("new-dispatcher.png"));
		TestFalse(TEXT("Cannot compile through a pending form"), View->CompileDocument());
		TestFalse(TEXT("External edit blocked"), SClingScriptViews::CanApplyExternalEdit(*BP));
		Apply->SimulateClick();
		if (!Check(TEXT("Apply adds a real declaration and property"), !View->DispatcherForm && BP->MethodDraft.Contains(
			TEXT("DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(") + TypeName + TEXT(", int32, Score);")) &&
			BP->MethodDraft.Contains(PropertyText) && View->Selected == TEXT("OnScoreChanged"))) return false;
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingViewTestUndo")) && FApp::IsUnattended())
		{
			if (!Check(TEXT("Single undo removes both declarations"), GEditor->UndoTransaction() &&
				!BP->MethodDraft.Contains(TypeName) && BP->MethodDraft.Contains(TEXT("OnRoundEnded")))) return false;
			if (!Check(TEXT("Single redo restores both"), GEditor->RedoTransaction() && BP->MethodDraft.Contains(PropertyText))) return false;
		}
		if (!Select(TEXT("OnScoreChanged"))) return false;
		View->SwitchTo(EView::Text);
		if (!Check(TEXT("C++ view uses the edited draft"), View->Code && View->Code->GetText().ToString() == BP->MethodDraft)) return false;
		Capture(TEXT("dispatcher-to-code.png"));
		View->SwitchTo(EView::Members);
		if (!Select(TEXT("OnScoreChanged")) || !CheckRemove(true)) return false;
		if (!Check(TEXT("Publish both dispatchers"), View->CompileDocument())) return false;
	}
	if (!Check(TEXT("One K2 graph for each dispatcher"), BP->DelegateSignatureGraphs.Num() == 2 &&
		BP->MethodDocument.Contains(PropertyText))) return false;
	FGraphActionListBuilderBase Actions;
	View->Collect(Actions);
	int32 Count = 0;
	for (int32 I = 0; I < Actions.GetNumActions(); ++I)
		if (Actions.GetSchemaAction(I)->GetSectionID() == SClingScriptViews::Dispatchers) ++Count;
	TestEqual(TEXT("Both in Event Dispatchers"), Count, 2);
	if (!Select(TEXT("OnScoreChanged"))) return false;
	Capture(TEXT("event-dispatchers.png"));
	if (!CheckRemove(false)) return false;
	auto Guid = [&]()
	{
		const auto* V = BP->NewVariables.FindByPredicate([](const auto& Var) { return Var.VarName == TEXT("OnScoreChanged"); });
		return V ? V->VarGuid : FGuid();
	};
	const FGuid Before = Guid();
	if (!TestTrue(TEXT("Published dispatcher GUID"), Before.IsValid())) return false;
	View->DeleteMember(false);
	if (!Check(TEXT("Delete cannot remove a published dispatcher"), View->Doc.Find(TEXT("OnScoreChanged")) && !BP->bHasMethodDraft)) return false;
	View->EditDispatcher(false, false);
	if (!Check(TEXT("Published inputs protected"), View->DispatcherForm && View->DispatcherForm->Edit.bPublished &&
		!View->DispatcherForm->Edit.CanEditInputs() && View->DispatcherForm->Edit.Inputs.Num() == 1)) return false;
	View->DispatcherForm->AddInput();
	TestEqual(TEXT("Published signature unchanged"), View->DispatcherForm->Edit.Inputs.Num(), 1);
	if (!bLoad)
	{
		View->DispatcherForm->Edit.Flags |= CPF_BlueprintCallable;
		View->DispatcherForm->Edit.Category = TEXT("Gameplay|Score");
		View->ApplyDispatcher();
		if (!Check(TEXT("Recompile edited Blueprint access"), !View->DispatcherForm && View->CompileDocument())) return false;
	}
	else View->CancelSignature();
	TestEqual(TEXT("Same identity after access edit"), Guid(), Before);
	const auto* Event = FindFProperty<FMulticastInlineDelegateProperty>(BP->GeneratedClass, TEXT("OnScoreChanged"));
	if (!Check(TEXT("Compiled property matches the form"), Event && Event->HasAllPropertyFlags(CPF_BlueprintAssignable | CPF_BlueprintCallable)
		&& Event->GetMetaData(TEXT("Category")) == TEXT("Gameplay|Score") && Event->SignatureFunction &&
		Event->SignatureFunction->NumParms == 1)) return false;
	if (!Select(TEXT("OnScoreChanged"))) return false;
	View->EditDispatcher(true, true);
	if (!Check(TEXT("Duplicate makes an independent editable signature"), View->DispatcherForm &&
		View->DispatcherForm->Edit.CanEditInputs() && View->DispatcherForm->Edit.Inputs.Num() == 1)) return false;
	View->CancelSignature();
	TStrongObjectPtr<UBlueprint> Child(bLoad
		? LoadObject<UBlueprint>(nullptr, *(ListenerPackage + TEXT(".") + ListenerName.ToString()))
		: ClingScriptDelegateTest::MakeListener(*BP, bSave ? CreatePackage(*ListenerPackage) : GetTransientPackage(), ListenerName,
			TEXT("OnScoreChanged")));
	if (!TestNotNull(TEXT("Regular Blueprint listener"), Child.Get())) return false;
	if (bSave && !TestTrue(TEXT("Save both assets"), ClingScriptDelegateTest::Save(*BP) && ClingScriptDelegateTest::Save(*Child))) return false;
	FActorSpawnParameters Params;
	Params.ObjectFlags = RF_Transient;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	TStrongObjectPtr<AActor> Obj(GEditor->GetEditorWorldContext().World()->SpawnActor<AActor>(Child->GeneratedClass, Params));
	if (!TestNotNull(TEXT("Listener actor"), Obj.Get())) return false;
	ON_SCOPE_EXIT { if (Obj.IsValid()) Obj->Destroy(); };
	auto* Last = FindFProperty<FIntProperty>(Obj->GetClass(), TEXT("Last"));
	auto* Subscribe = Obj->FindFunction(TEXT("Subscribe"));
	auto* Send = Obj->FindFunction(TEXT("Send"));
	if (!TestTrue(TEXT("Blueprint entry points"), Last && Subscribe && Send)) return false;
	FEditorScriptExecutionGuard Guard;
	int32 Amount = 37;
	Obj->ProcessEvent(Subscribe, nullptr);
	Obj->ProcessEvent(Send, &Amount);
	TestEqual(TEXT("K2 Bind Event receives panel-created broadcast"), Last->GetPropertyValue_InContainer(Obj.Get()), 37);
	View->SwitchTo(EView::Text);
	if (!View->Code) return false;
	View->Code->SetText(FText::FromString(BP->MethodDocument.Replace(TEXT(".Broadcast(Score)"), TEXT(".Broadcast(Score + 5)"))));
	if (!Check(TEXT("Publish changed broadcast"), View->CompileDocument())) return false;
	Obj->ProcessEvent(Send, &Amount);
	TestEqual(TEXT("Existing binding receives changed implementation"), Last->GetPropertyValue_InContainer(Obj.Get()), 42);
	TestEqual(TEXT("No extra graphs"), BP->DelegateSignatureGraphs.Num(), 2);
	if (bSave || bLoad)
	{
		// The two same-named fields have different signatures, and both delegate
		// declarations must coexist when the relay imports the emitter.
		const FName PeerName = MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), TEXT("BP_ScoreRelay"));
		auto* PeerFactory = NewObject<UClingScriptBlueprintFactory>();
		TStrongObjectPtr<UClingScriptBlueprint> Peer(Cast<UClingScriptBlueprint>(PeerFactory->FactoryCreateNew(
			UClingScriptBlueprint::StaticClass(), GetTransientPackage(), PeerName, RF_Transient | RF_Transactional, nullptr, GWarn)));
		if (!TestNotNull(TEXT("Relay script"), Peer.Get())) return false;
		const FString PeerText = TEXT("#include \"ScriptBlueprint") + Package + TEXT(".h\"\n") +
			FClingScriptDocument::EmptyClass(*Peer).Replace(TEXT("};"), TEXT(
				"\tUFUNCTION(BlueprintCallable) void Relay(ABP_ScoreEmitter* Target)\n"
				"\t{\n\t\tOnScoreChanged.Broadcast();\n\t\tif (Target) Target->OnScoreChanged.Broadcast(91);\n\t}\n};"));
		FClingScriptDocument::SetDraft(*Peer, PeerText);
		FClingScriptDocument PeerDoc;
		FClingDispatcherEdit PeerEdit;
		PeerEdit.Name = TEXT("OnScoreChanged");
		FString PeerSource, Error;
		if (!FClingScriptDocument::Parse(*Peer, PeerText, PeerDoc, Error) || !PeerEdit.Write(*Peer, PeerDoc, PeerSource, Error))
		{
			AddError(Error);
			return false;
		}
		TestNotEqual(TEXT("Delegate types qualified by declaring script"), PeerEdit.TypeName(PeerDoc), TypeName);
		FClingScriptDocument::SetDraft(*Peer, PeerSource);
		if (!FClingScriptDocument::Compile(*Peer, Error)) { AddError(Error); return false; }
		TStrongObjectPtr<AActor> Relay(GEditor->GetEditorWorldContext().World()->SpawnActor<AActor>(Peer->GeneratedClass, Params));
		if (!TestNotNull(TEXT("Relay actor"), Relay.Get())) return false;
		ON_SCOPE_EXIT { if (Relay.IsValid()) Relay->Destroy(); };
		auto* Function = Relay->FindFunction(TEXT("Relay"));
		if (!TestNotNull(TEXT("Cross-script entry"), Function)) return false;
		AActor* Target = Obj.Get();
		Relay->ProcessEvent(Function, &Target);
		TestEqual(TEXT("Cross-script broadcast reaches the original binding"), Last->GetPropertyValue_InContainer(Obj.Get()), 91);
		AddInfo(FString::Printf(TEXT("DispatcherEditor %s and %s on the same translation unit, listener received %d"),
			*TypeName, *PeerEdit.TypeName(PeerDoc), Last->GetPropertyValue_InContainer(Obj.Get())));
	}
	return true;
}

#endif
