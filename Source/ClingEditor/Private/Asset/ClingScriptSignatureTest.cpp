#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptCatalog.h"
#include "Asset/ClingActorScriptEditor.h"
#include "Asset/ClingCppEditorHost.h"
#include "Asset/ClingViewTestUtils.h"
#include "Layout/Children.h"
#include "Widgets/Text/STextBlock.h"
#include "Asset/SClingScriptViews.h"
#include "Asset/SClingMethodForm.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Blueprint/BlueprintSupport.h"
#include "ContentBrowserMenuContexts.h"
#include "ToolMenu.h"
#include "ToolMenuSection.h"
#include "ToolMenus.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Input/HittestGrid.h"
#include "Widgets/Input/SSearchBox.h"
#include "SGraphActionMenu.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Asset/ClingSignatureGraph.h"
#include "ClingScriptBlueprint.h"
#include "Editor.h"
#include "Components/ActorComponent.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_CallFunction.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_VariableGet.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Engine/World.h"
#include "GameFramework/Actor.h"
#include "HAL/IConsoleManager.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"

namespace ClingSignatureTest
{
static UClingScriptBlueprint* Create(bool bSave = false)
{
	const FString Name = TEXT("BP_CombatStats_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(14);
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	return Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		bSave ? CreatePackage(*(TEXT("/Game/") + Name)) : GetTransientPackage(), FName(*Name),
		bSave ? RF_Public | RF_Standalone | RF_Transactional : RF_Transient | RF_Transactional, nullptr, GWarn));
}

static const TCHAR* Document = TEXT(
	"#include \"CoreMinimal.h\"\n"
	"#include \"GameFramework/Actor.h\"\n\n"
	"UCLASS()\nclass AScript : public AActor\n{\n\tGENERATED_BODY()\npublic:\n"
	"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n"
	"\tint32 Score = 8;\n\n"
	"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tTObjectPtr<AActor> LastTarget;\n"
	"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tTArray<FString> History;\n"
	"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tTMap<FName, int32> LastPrices;\n"
	"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tTSet<FName> Choices;\n"
	"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tFTransform StartTransform;\n"
	"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tESpawnActorScaleMethod ScaleMode;\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tvoid ResetScore() { Score = 5; }\n\n"
	"\tUFUNCTION(BlueprintPure, Category=\"Combat|Score\")\n"
	"\tdouble Scale(double Base, float Multiplier = 1.5f) const\n"
	"\t{\n\t\treturn (Base - Score) * Multiplier;\n\t}\n\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tbool BuildLabel(const FString& Prefix, FString& Label, int64 Hits, uint8 ChaosLevel, FName& Key)\n"
	"\t{\n"
	"\t\tLabel = Prefix + FString::FromInt(Score);\n"
	"\t\tKey = FName(TEXT(\"Critical\"));\n"
	"\t\treturn Hits > 5000000000LL && ChaosLevel == 7;\n\t}\n\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tFString FormatName(FName Name, bool Upper)\n"
	"\t{\n\t\treturn Upper ? Name.ToString().ToUpper() : Name.ToString();\n\t}\n\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tFText EchoText(const FText& Message) { return Message; }\n\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tFVector MoveBy(const FVector& Origin, FVector Delta) const { return Origin + Delta * Scale(10.0); }\n\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tint64 Increment(UPARAM(ref) int64& Counter, int32 Amount) { Counter += Amount; return Counter; }\n\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tTArray<FString> CollectNames(const TArray<FString>& Names, const FString& Last)\n"
	"\t{\n\t\tHistory = Names;\n\t\tHistory.Add(Last);\n\t\treturn History;\n\t}\n\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tint32 Lookup(const TMap<FName, int32>& Prices, const TSet<FName>& Wanted)\n"
	"\t{\n\t\tLastPrices = Prices; Choices = Wanted;\n\t\tint32 Sum = 0;\n\t\tfor (FName K : Choices) Sum += LastPrices.FindRef(K);\n\t\treturn Sum;\n\t}\n\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tAActor* Pick(AActor* Target) { LastTarget = Target; return LastTarget.Get(); }\n\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tESpawnActorScaleMethod SetSpawnMode(ESpawnActorScaleMethod Mode = ESpawnActorScaleMethod::MultiplyWithRoot)\n"
	"\t{\n\t\tScaleMode = Mode;\n\t\treturn ScaleMode;\n\t}\n\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tFTransform CacheTransform(const FTransform& Transform) { StartTransform = Transform; return StartTransform; }\n\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tTSubclassOf<AActor> ActorType(TSubclassOf<AActor> Candidate) { return Candidate; }\n\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tTSoftObjectPtr<AActor> GetSoft(TSoftObjectPtr<AActor> Candidate) { return Candidate; }\n\n"
	"\tUFUNCTION(BlueprintCallable)\n"
	"\tfloat ReadWeight() const { return 0.25f; }\n"
	"};\n");

// Allocate each frame from the generated UFunction. Its actual offsets,
// destruction and output lifetimes are part of what this test exercises.
struct FCall
{
	UObject* Object;
	UFunction* Function;
	FStructOnScope Data;

	FCall(UObject* InObject, const TCHAR* Name)
		: Object(InObject), Function(InObject->FindFunction(FName(Name))), Data(Function) {}

	template <class T>
	T& Ref(const TCHAR* Name = TEXT("ReturnValue"))
	{
		FProperty* P = FindFProperty<FProperty>(Function, FName(Name));
		check(P && P->GetSize() == sizeof(T));
		return *P->ContainerPtrToValuePtr<T>(Data.GetStructMemory());
	}
	void Run()
	{
		FEditorScriptExecutionGuard Guard;
		Object->ProcessEvent(Function, Data.GetStructMemory());
	}
};


// A regular Blueprint, with no UECling compiler of its own. Exercise a
// designer's call node, including the disconnected default input pin.
static UBlueprint* CreateCaller(UClingScriptBlueprint& Script, FString& Error)
{
	using K2 = UEdGraphSchema_K2;
	const FName Name(*FString(TEXT("BP_DamageDisplay_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12)));
	auto* BP = FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), GetTransientPackage(), Name,
		BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), TEXT("UEClingSignatureTest"));
	UFunction* Method = Script.GeneratedClass->FindFunctionByName(TEXT("Scale"));
	if (!BP || !Method) return nullptr;
	UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(BP, TEXT("ShowScore"), UEdGraph::StaticClass(), K2::StaticClass());
	FBlueprintEditorUtils::CreateFunctionGraph<UClass>(BP, Graph, true, nullptr);
	TArray<UK2Node_FunctionEntry*> Entries;
	Graph->GetNodesOfClass(Entries);
	if (Entries.Num() != 1) return nullptr;
	auto* Entry = Entries[0];
	auto* Result = FBlueprintEditorUtils::FindOrCreateFunctionResultNode(Entry);
	if (!Result) return nullptr;
	FEdGraphPinType TargetType;
	TargetType.PinCategory = K2::PC_Object;
	TargetType.PinSubCategoryObject = Script.GeneratedClass;
	FEdGraphPinType Number;
	Number.PinCategory = K2::PC_Real;
	Number.PinSubCategory = K2::PC_Double;
	auto* Target = Entry->CreateUserDefinedPin(TEXT("TargetActor"), TargetType, EGPD_Output);
	auto* Base = Entry->CreateUserDefinedPin(TEXT("StartScore"), Number, EGPD_Output);
	auto* Output = Result->CreateUserDefinedPin(K2::PN_ReturnValue, Number, EGPD_Input);
	FGraphNodeCreator<UK2Node_CallFunction> Creator(*Graph);
	UK2Node_CallFunction* Call = Creator.CreateNode();
	Call->SetFromFunction(Method);
	Creator.Finalize();
	auto* Default = Call->FindPin(TEXT("Multiplier"));
	auto* Self = Call->FindPin(K2::PN_Self);
	auto* Input = Call->FindPin(TEXT("Base"));
	auto* Return = Call->GetReturnValuePin();
	if (const auto* P = FindFProperty<FProperty>(Method, TEXT("Base")); P && P->HasMetaData(TEXT("DisplayName")))
	{
		if (!Input || !Return || !Default ||
			Input->PinFriendlyName.ToString() != P->GetMetaData(TEXT("DisplayName")) ||
			Return->PinFriendlyName.ToString() != TEXT("Score total") ||
			Input->PinType.PinSubCategory != K2::PC_Double || Default->PinType.PinSubCategory != K2::PC_Float)
		{
			Error = TEXT("The public K2 node lost its parameter labels or numeric precision.");
			return nullptr;
		}
	}
	if (!Target || !Base || !Output || !Default || !Self || !Input || !Return ||
		!Call->IsNodePure() || !FMath::IsNearlyEqual(FCString::Atof(*Default->DefaultValue), 1.5f))
	{
		Error = TEXT("Incorrect pins on public Scale node. Multiplier default: ") +
			(Default ? Default->DefaultValue : FString(TEXT("missing")));
		return nullptr;
	}
	Target->MakeLinkTo(Self);
	Base->MakeLinkTo(Input);
	Return->MakeLinkTo(Output);
	auto* Then = Entry->FindPin(K2::PN_Then);
	auto* Execute = Result->FindPin(K2::PN_Execute);
	if (!Then || !Execute) return nullptr;
	if (Then->LinkedTo.IsEmpty()) Then->MakeLinkTo(Execute);
	BP->FunctionGraphs.Add(Graph);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
	if (BP->Status != BS_UpToDate) FKismetEditorUtilities::CompileBlueprint(BP);
	return BP->Status == BS_Error ? nullptr : BP;
}

static AActor* Spawn(UBlueprint& BP)
{
	FActorSpawnParameters Params;
	Params.ObjectFlags = RF_Transient;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	return GEditor->GetEditorWorldContext().World()->SpawnActor<AActor>(BP.GeneratedClass, Params);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingArrayPrecisionTest, "UECling.ScriptBlueprint.ArrayPrecision",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingArrayPrecisionTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	using K2 = UEdGraphSchema_K2;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	TStrongObjectPtr<UClingScriptBlueprint> Script(Create());
	if (!Script) return false;
	const FString Source = Script->MethodDocument.Replace(TEXT("};"), TEXT(
		"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tTArray<float> Singles;\n"
		"\tUFUNCTION(BlueprintPure)\n"
		"\tdouble ReadSamples(const TArray<float>& Values) const { return Values.Num() ? Values[0] : -1.0; }\n"
		"\tUFUNCTION(BlueprintCallable)\n"
		"\tdouble ChangeSamples(UPARAM(ref, meta=(DisplayName=\"Samples\")) TArray<float>& Values)\n"
		"\t{\n\t\tif (Values.IsEmpty()) return -1.0;\n\t\tValues[0] += 1.25f;\n\t\treturn Values[0];\n\t}\n"
		"};"));
	FString Error;
	FClingScriptDocument::SetDraft(*Script, Source);
	if (!ClingScriptMethodEditor::Build(*Script, Error)) { AddError(Error); return false; }
	UFunction* Read = Script->GeneratedClass->FindFunctionByName(TEXT("ReadSamples"));
	UFunction* Write = Script->GeneratedClass->FindFunctionByName(TEXT("ChangeSamples"));
	auto* Input = Read ? FindFProperty<FArrayProperty>(Read, TEXT("Values")) : nullptr;
	auto* InOut = Write ? FindFProperty<FArrayProperty>(Write, TEXT("Values")) : nullptr;
	if (!TestTrue(TEXT("Reflection retains the exact array inner and reference flags"), Input && InOut &&
		Input->Inner->IsA<FFloatProperty>() && InOut->Inner->IsA<FFloatProperty>() &&
		Input->HasAllPropertyFlags(CPF_ConstParm | CPF_ReferenceParm) &&
		InOut->HasAllPropertyFlags(CPF_ReferenceParm | CPF_OutParm) && !InOut->HasAnyPropertyFlags(CPF_ConstParm) &&
		InOut->GetMetaData(TEXT("DisplayName")) == TEXT("Samples"))) return false;

	// An ordinary child Blueprint stores its own double array and inherits a
	// single-precision array declared in Script Blueprint source.
	const FName Name(*(TEXT("BP_ClingPrecision_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12)));
	auto* BP = FKismetEditorUtilities::CreateBlueprint(Script->GeneratedClass, GetTransientPackage(), Name,
		BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), TEXT("ClingArrayPrecision"));
	FEdGraphPinType Number;
	Number.PinCategory = K2::PC_Real;
	Number.PinSubCategory = K2::PC_Double;
	FEdGraphPinType Array = Number;
	Array.ContainerType = EPinContainerType::Array;
	if (!TestTrue(TEXT("Double array authored by K2"), BP && FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("Doubles"), Array)))
		return false;
	auto MakeGraph = [&](FName GraphName, FName Member, UFunction* Method, FName Subtype)
	{
		auto* Graph = FBlueprintEditorUtils::CreateNewGraph(BP, GraphName, UEdGraph::StaticClass(), K2::StaticClass());
		FBlueprintEditorUtils::CreateFunctionGraph<UClass>(BP, Graph, true, nullptr);
		TArray<UK2Node_FunctionEntry*> Entries;
		Graph->GetNodesOfClass(Entries);
		if (Entries.Num() != 1) return false;
		auto* Entry = Entries[0];
		auto* Exit = FBlueprintEditorUtils::FindOrCreateFunctionResultNode(Entry);
		if (!Exit) return false;
		auto* Result = Exit->CreateUserDefinedPin(K2::PN_ReturnValue, Number, EGPD_Input);
		FGraphNodeCreator<UK2Node_VariableGet> Getter(*Graph);
		auto* Variable = Getter.CreateNode();
		Variable->VariableReference.SetSelfMember(Member);
		Getter.Finalize();
		FGraphNodeCreator<UK2Node_CallFunction> Creator(*Graph);
		auto* Node = Creator.CreateNode();
		Node->SetFromFunction(Method);
		Creator.Finalize();
		auto* From = Variable->FindPin(Member);
		auto* To = Node->FindPin(TEXT("Values"), EGPD_Input);
		if (!From || !To || From->PinType.PinSubCategory != Subtype || To->PinType.PinSubCategory != K2::PC_Float ||
			!From->PinType.IsArray() || !To->PinType.IsArray()) return false;
		if (Method == Write && To->PinFriendlyName.ToString() != TEXT("Samples")) return false;
		const auto* Schema = GetDefault<K2>();
		if (!Schema->TryCreateConnection(From, To) || !Schema->TryCreateConnection(Node->GetReturnValuePin(), Result)) return false;
		auto* Then = Entry->FindPin(K2::PN_Then);
		auto* Execute = Exit->FindPin(K2::PN_Execute);
		if (Method == Write)
		{
			Then->BreakAllPinLinks();
			if (!Schema->TryCreateConnection(Then, Node->GetExecPin()) || !Schema->TryCreateConnection(Node->GetThenPin(), Execute))
				return false;
		}
		else if (Then->LinkedTo.IsEmpty() && !Schema->TryCreateConnection(Then, Execute)) return false;
		BP->FunctionGraphs.Add(Graph);
		return true;
	};
	if (!TestTrue(TEXT("Ordinary K2 reads convertible input"), MakeGraph(TEXT("ReadConverted"), TEXT("Doubles"), Read, K2::PC_Double)) ||
		!TestTrue(TEXT("Ordinary K2 writes matching reference"), MakeGraph(TEXT("WriteExact"), TEXT("Singles"), Write, K2::PC_Float)) ||
		!TestTrue(TEXT("Ordinary K2 connects a double array to a float reference"),
			MakeGraph(TEXT("WriteConverted"), TEXT("Doubles"), Write, K2::PC_Double))) return false;
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
	if (BP->Status != BS_UpToDate) FKismetEditorUtilities::CompileBlueprint(BP);
	if (!TestTrue(TEXT("Ordinary K2 compiled all three call sites"), BP->Status != BS_Error)) return false;
	auto* Actor = Spawn(*BP);
	if (!TestNotNull(TEXT("Blueprint child instance"), Actor)) return false;
	ON_SCOPE_EXIT { if (IsValid(Actor)) Actor->Destroy(); };
	auto* FloatArray = FindFProperty<FArrayProperty>(Actor->GetClass(), TEXT("Singles"));
	auto* DoubleArray = FindFProperty<FArrayProperty>(Actor->GetClass(), TEXT("Doubles"));
	if (!TestTrue(TEXT("Inherited and local element types survive class compilation"), FloatArray && DoubleArray &&
		FloatArray->Inner->IsA<FFloatProperty>() && DoubleArray->Inner->IsA<FDoubleProperty>())) return false;
	auto& Singles = *FloatArray->ContainerPtrToValuePtr<TArray<float>>(Actor);
	auto& Doubles = *DoubleArray->ContainerPtrToValuePtr<TArray<double>>(Actor);
	Singles = {2.5f, 9.0f};
	Doubles = {16777217.0, 11.0};
	FCall ConstCall(Actor, TEXT("ReadConverted"));
	ConstCall.Run();
	if (!TestEqual(TEXT("Read-only conversion preserves the array size"), Doubles.Num(), 2)) return false;
	TestEqual(TEXT("The temporary narrows the first element"), ConstCall.Ref<double>(), 16777216.0);
	TestEqual(TEXT("Read-only conversion preserves the original"), Doubles[0], 16777217.0);
	FCall Exact(Actor, TEXT("WriteExact"));
	Exact.Run();
	if (!TestEqual(TEXT("Exact call preserves the array size"), Singles.Num(), 2)) return false;
	TestEqual(TEXT("Matching references write to the actual variable"), Singles[0], 3.75f);
	TestEqual(TEXT("Exact call result"), Exact.Ref<double>(), 3.75);
	Doubles = {2.5, 16777217.0};
	FCall Converted(Actor, TEXT("WriteConverted"));
	Converted.Run();
	if (!TestEqual(TEXT("Write-back preserves the array size"), Doubles.Num(), 2)) return false;
	AddInfo(FString::Printf(TEXT("ClingArrayPrecision const=%.10g exact=%.10g returned=%.10g source=%.10g tail=%.10g"),
		ConstCall.Ref<double>(), Singles[0], Converted.Ref<double>(), Doubles[0], Doubles[1]));
	TestEqual(TEXT("Converted call received valid single-precision data"), Converted.Ref<double>(), 3.75);
	TestEqual(TEXT("A converted mutable input writes back to the caller"), Doubles[0], 3.75);
	TestEqual(TEXT("The inverse array conversion also narrows untouched elements"), Doubles[1], 16777216.0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingPinRoundTripTest, "UECling.ScriptBlueprint.PinRoundTrip",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingPinRoundTripTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	using namespace ClingSignatureTest;
	TStrongObjectPtr<UClingScriptBlueprint> BP(Create());
	if (!BP) return false;
	const FString Source = FString(Document).Replace(TEXT("\n};\n"), TEXT(
		"\n\tUFUNCTION(BlueprintCallable, meta=(ToolTip=\"Data\", Keywords=\"item slot\", ExtraFlag))\n"
		"\tvoid Defaults(FVector2D UV = FVector2D(3, 7), FColor Tint = FColor(241, 2, 41, 190),\n"
		"\t\tFText Prompt = FText::FromString(TEXT(\"选择\")), FName Slot = FName(TEXT(\"Team\")),\n"
		"\t\tFString Label = TEXT(\"Hero\"), bool Active = true, FRotator Rot = FRotator(10, 20, 30),\n"
		"\t\tUObject* Target = nullptr) { }\n"
		"\tUFUNCTION(BlueprintCallable)\n"
		"\tdouble Precision(UPARAM(ref, DisplayName=\"Weights\", meta=(ToolTip=\"a,b\", Hint)) TArray<float>& Values,\n"
		"\t\tUPARAM(meta=(DisplayName=\"Output\")) double& Out, TMap<double, float> Data, float Step = 1.5f) { return 0; }\n"
		"\tUFUNCTION(BlueprintCallable)\n"
		"\tvoid ByValue(TMap<FName, TObjectPtr<AActor>> Friends, int32& Count, TArray<FString> Messages) { }\n};\n"));
	FClingScriptDocument Doc;
	FString Error;
	if (!FClingScriptDocument::Parse(*BP, Source, Doc, Error)) { AddError(Error); return false; }
	int32 Count = 0;
	TArray<TWeakObjectPtr<UBlueprint>> ScratchGraphs;
	for (const auto& Member : Doc.Members)
	{
		if (!Member.bMethod) continue;
		FClingSignatureGraph Graph;
		FClingMethodSignature Copy;
		if (!Graph.Initialize(Member, Error) || !Graph.Read(Copy, Error))
		{
			AddError(Member.Name + TEXT(": ") + Error);
			return false;
		}
		auto* Temp = Graph.Entry()->GetTypedOuter<UBlueprint>();
		if (!TestNotNull(TEXT("Kismet draft"), Temp)) return false;
		TestFalse(TEXT("Kismet draft is not a saved asset"), Temp->HasAnyFlags(RF_Standalone | RF_Public));
		ScratchGraphs.Add(Temp);
		for (const auto& Parameter : Member.Parameters)
		{
			if (Parameter.Default.IsEmpty()) continue;
			const auto* Pin = Graph.Entry()->FindPin(*Parameter.Name);
			TestTrue(*FString::Printf(TEXT("Default for %s.%s"), *Member.Name, *Parameter.Name),
				Pin && (Parameter.Default == TEXT("nullptr") ? Pin->IsDefaultAsStringEmpty() :
					Pin->GetDefaultAsString().Equals(Parameter.PinDefault, ESearchCase::CaseSensitive)));
		}
		TestTrue(*FString::Printf(TEXT("Kismet no-op for %s"), *Member.Name),
			Doc.WriteMethod(&Member, Copy).Equals(Source, ESearchCase::CaseSensitive));
		if (Member.Name == TEXT("Precision"))
		{
			using K2 = UEdGraphSchema_K2;
			auto& Inputs = Graph.Entry()->UserDefinedPins;
			auto& Outputs = Graph.Result()->UserDefinedPins;
			if (Inputs.Num() != 3 || Outputs.Num() != 2) return false;
			const auto Values = Inputs[0], Map = Inputs[1], Step = Inputs[2];
			if (!TestTrue(TEXT("Change real subtypes independently"), Graph.SetPrecision(Values, false, K2::PC_Double) &&
				Graph.SetPrecision(Map, false, K2::PC_Float) && Graph.SetPrecision(Map, true, K2::PC_Double) &&
				Graph.SetPrecision(Step, false, K2::PC_Double) && Graph.SetPrecision(Outputs[0], false, K2::PC_Float) &&
				Graph.SetPrecision(Outputs[1], false, K2::PC_Float) && !Graph.SetPrecision(Values, true, K2::PC_Float) &&
				!Graph.SetPrecision(Values, false, K2::PC_Int))) return false;
			Values->PinName = TEXT("Weights");
			Inputs.Swap(0, 1);
			if (!Graph.Read(Copy, Error)) { AddError(Error); return false; }
			const FString Native = Copy.Declaration(true);
			if (!TestTrue(TEXT("Renamed pins own their metadata and mode after reordering"),
				Native.StartsWith(TEXT("float Precision(TMap<float, double> Data, float& Out, TArray<double>& Weights, double Step = ")) &&
				!Native.Contains(TEXT("UPARAM")) && Copy.Parameters[0].Metadata.IsEmpty() &&
				Copy.Parameters[1].Metadata.Num() == 1 && Copy.Parameters[2].Metadata.Num() == 3 &&
				Copy.Parameters[2].Mode == EClingParameterMode::InOut && Copy.Parameters[3].PinDefault == TEXT("1.5"))) return false;
			FClingScriptDocument Again;
			if (!FClingScriptDocument::Parse(*BP, Doc.WriteMethod(&Member, Copy), Again, Error)) { AddError(Error); return false; }
			const auto* Reparsed = Again.Find(TEXT("Precision"));
			if (!TestNotNull(TEXT("Reparsed precision signature"), Reparsed) ||
				!TestEqual(TEXT("Precision and UPARAM survive text round trip"), Reparsed->Declaration(), Copy.Declaration())) return false;
		}
		++Count;
	}
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	int32 Remaining = 0;
	for (const auto& Ptr : ScratchGraphs) if (Ptr.IsValid()) ++Remaining;
	TestEqual(TEXT("Discarded Kismet drafts reclaimed"), Remaining, 0);
	UE_LOG(LogTemp, Display, TEXT("ClingPinRoundTrip %d signatures through native Kismet inspector, %d drafts retained"), Count, Remaining);
	return TestTrue(TEXT("Defaults and container cases included"), Doc.Find(TEXT("Defaults")) && Doc.Find(TEXT("ByValue")));
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingMethodKindsTest, "UECling.ScriptBlueprint.MethodKinds",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingMethodKindsTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	FString Error, Path;
	const bool bReload = FParse::Value(FCommandLine::Get(), TEXT("ClingKindsReload="), Path);
	const bool bSave = !bReload && FParse::Param(FCommandLine::Get(), TEXT("ClingKindsSave"));
	TStrongObjectPtr<UClingScriptBlueprint> BP(bReload ? LoadObject<UClingScriptBlueprint>(nullptr, *Path) : Create(bSave));
	if (!BP) return false;
	const FString Source = TEXT(
		"#include \"CoreMinimal.h\"\n"
		"UCLASS()\nclass AScript : public AActor\n{\n\tGENERATED_BODY()\npublic:\n"
		"\t// A helper with a non-K2 argument, an actual template and a nested default expression.\n"
		"\ttemplate<typename T>\n\tT Twice(const T& Input) const { return Input + Input; }\n"
		"\tdouble Factor(const TOptional<double>& N, int32 Extra = (1 + 2)) const noexcept\n"
		"\t{\n\t\treturn N.IsSet() ? Twice(N.GetValue()) + Extra : -1;\n\t}\n"
		"\tUFUNCTION(BlueprintPure, Category=\"Combat|Score\", meta=(DisplayName=\"Score, \\\"A\\\"\", "
		"ToolTip=\"说明\\nLine 2\", Keywords=\"score reward\", CompactNodeTitle=\"PTS\", "
		"AdvancedDisplay=\"Multiplier\", ClingFlag, MyValue=\"1,2=3\", Empty=\"\", ReturnDisplayName=\"Score total\"))\n"
		"\tdouble Scale(UPARAM(DisplayName=\"Base score\", meta=(ToolTip=\"Before, \\\"bonus\\\"\", PinOnly)) double Base,\n"
		"\t\tUPARAM(meta=(Units=\"s\")) float Multiplier = 1.5f) const\n"
		"\t{\n\t\treturn Factor(TOptional<double>(Base)) * Multiplier;\n\t}\n"
		"\tUFUNCTION(BlueprintCallable, CallInEditor, meta=(DeprecatedFunction, DeprecationMessage=\"Use Scale\"))\n"
		"\tvoid ResetScore() { }\n"
		"\tUFUNCTION(BlueprintCallable, BlueprintAuthorityOnly, BlueprintCosmetic)\n"
		"\tvoid SyncScore() { }\n"
		"};\n");
	auto Fail = [&]() { AddError(Error); return false; };
	FClingScriptDocument Doc;
	if (!FClingScriptDocument::Parse(*BP, Source, Doc, Error)) return Fail();
	const auto* Factor = Doc.Find(TEXT("Factor"));
	const auto* Scale = Doc.Find(TEXT("Scale"));
	if (!TestTrue(TEXT("Native declaration kept exactly"), Factor && Factor->IsCppOnly() && Factor->bConst &&
		Factor->Signature() == TEXT("double Factor(const TOptional<double>& N, int32 Extra = (1 + 2)) const noexcept") &&
		Scale && !Scale->IsCppOnly() && Scale->Metadata.Num() == 9)) return false;
	TestEqual(TEXT("No-op edits preserve full text and comments"), Doc.WriteMethod(Scale, *Scale), Source);
	for (const TCHAR* Bad : { TEXT("displayname=\"x\""), TEXT("ref"), TEXT("Latent"), TEXT("ToolTip=\"\""), TEXT("CPP_Default_Base") })
	{
		FClingScriptDocument Invalid;
		TestFalse(TEXT("Reject unsafe or duplicate parameter metadata"), FClingScriptDocument::Parse(*BP,
			Source.Replace(TEXT("PinOnly"), Bad), Invalid, Error));
	}
	for (const TCHAR* Bad : { TEXT("ToolTip=\"a\", tooltip=\"b\""), TEXT("BlueprintThreadSafe"), TEXT("Latent"),
		TEXT("WorldContext=\"Base\""), TEXT("AdvancedDisplay=\"Typo\""), TEXT("CPP_Default_Base=\"4\""), TEXT("multiplier=\"5\""),
		TEXT("DeprecationMessage=\"unpaired\""), TEXT("Missing="), TEXT("None"), TEXT("Flag,,Flag2") })
	{
		FClingScriptDocument Invalid;
		TestFalse(*FString::Printf(TEXT("Reject metadata %s"), Bad), FClingScriptDocument::Parse(*BP,
			Source.Replace(TEXT("ClingFlag"), Bad), Invalid, Error));
		TestTrue(TEXT("Line for invalid metadata"), Error.StartsWith(TEXT("Line ")));
	}
	for (const TCHAR* Reserved : { TEXT("BlueprintThreadSafe"), TEXT("Latent"), TEXT("CustomThunk"), TEXT("CallInEditor") })
	{
		FClingScriptDocument Invalid;
		TestFalse(TEXT("Pin default cannot enable restricted metadata"), FClingScriptDocument::Parse(*BP,
			Source.Replace(TEXT("void SyncScore()"), *(TEXT("void SyncScore(bool ") + FString(Reserved) + TEXT(" = true)"))), Invalid, Error));
		TestTrue(TEXT("Diagnostic names the colliding parameter"), Error.Contains(Reserved));
	}
	if (bReload)
	{
		if (!TestTrue(TEXT("Reload preserved both kinds"), BP->MethodDocument.Equals(Source, ESearchCase::CaseSensitive))) return false;
		if (!FClingScriptDocument::RestoreAccepted(*BP, Error)) return Fail();
	}
	else
	{
		FClingScriptDocument::SetDraft(*BP, Source);
		if (!FClingScriptDocument::Compile(*BP, Error)) return Fail();
	}
	auto* Reflected = BP->GeneratedClass->FindFunctionByName(TEXT("Scale"));
	auto* Reset = BP->GeneratedClass->FindFunctionByName(TEXT("ResetScore"));
	auto* Sync = BP->GeneratedClass->FindFunctionByName(TEXT("SyncScore"));
	if (!TestTrue(TEXT("Only explicit UFUNCTIONs become graphs"), Reflected && Reset && Sync &&
		!BP->GeneratedClass->FindFunctionByName(TEXT("Factor")) && !BP->GeneratedClass->FindFunctionByName(TEXT("Twice")) &&
		!BP->FunctionGraphs.ContainsByPredicate([](const UEdGraph* Graph){ return Graph && Graph->GetName() == TEXT("Factor"); })))
		return false;
	TestTrue(TEXT("Extended flags"), Sync->HasAllFunctionFlags(FUNC_BlueprintAuthorityOnly | FUNC_BlueprintCosmetic));
	TestTrue(TEXT("Inspector fields"), Reset->GetBoolMetaData(TEXT("CallInEditor")) && Reset->GetBoolMetaData(TEXT("DeprecatedFunction")) &&
		Reset->GetMetaData(TEXT("DeprecationMessage")) == TEXT("Use Scale"));
	for (const auto& Item : Scale->Metadata)
	{
		TestTrue(*FString::Printf(TEXT("UFunction metadata %s"), *Item.Key), Reflected->HasMetaData(*Item.Key) &&
			Reflected->GetMetaData(*Item.Key).Equals(Item.bFlag ? TEXT("true") : Item.Value, ESearchCase::CaseSensitive));
	}
	auto CheckParameters = [&](bool bUpdated)
	{
		for (UClass* Class : {BP->GeneratedClass.Get(), BP->SkeletonGeneratedClass.Get()})
		{
			const auto* Function = Class ? Class->FindFunctionByName(TEXT("Scale")) : nullptr;
			if (!Function) return false;
			const auto* Base = FindFProperty<FDoubleProperty>(Function, TEXT("Base"));
			const auto* Multiplier = FindFProperty<FFloatProperty>(Function, TEXT("Multiplier"));
			const auto* Result = FindFProperty<FDoubleProperty>(Function, TEXT("ReturnValue"));
			if (!Base || !Multiplier || !Result || Function->HasMetaData(TEXT("PinOnly")) ||
				Base->GetMetaData(TEXT("DisplayName")) != (bUpdated ? TEXT("Start") : TEXT("Base score")) ||
				Base->GetMetaData(TEXT("ToolTip")) != TEXT("Before, \"bonus\"") ||
				Base->HasMetaData(TEXT("PinOnly")) == bUpdated || Multiplier->GetMetaData(TEXT("Units")) != TEXT("s") ||
				Result->GetMetaData(TEXT("DisplayName")) != TEXT("Score total")) return false;
		}
		return true;
	};
	if (!TestTrue(TEXT("Parameter names, keys and precision in both reflected classes"), CheckParameters(false))) return false;
	if (bSave)
	{
		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Public | RF_Standalone;
		const FString File = FPackageName::LongPackageNameToFilename(BP->GetOutermost()->GetName(), FPackageName::GetAssetPackageExtension());
		if (!TestTrue(TEXT("Save method types and metadata"), UPackage::SavePackage(BP->GetOutermost(), BP.Get(), *File, Args))) return false;
		UE_LOG(LogTemp, Display, TEXT("ClingKindsFixture %s"), *BP->GetPathName());
	}
	TStrongObjectPtr<UBlueprint> Caller(CreateCaller(*BP, Error));
	if (!Caller) return Fail();
	auto Call = [&](double Expected)
	{
		AActor* A = Spawn(*BP);
		AActor* B = Spawn(*Caller);
		ON_SCOPE_EXIT { if (IsValid(A)) A->Destroy(); if (IsValid(B)) B->Destroy(); };
		if (!A || !B || !B->FindFunction(TEXT("ShowScore"))) return false;
		FCall Other(B, TEXT("ShowScore"));
		Other.Ref<TObjectPtr<AActor>>(TEXT("TargetActor")) = A;
		Other.Ref<double>(TEXT("StartScore")) = 4;
		Other.Run();
		return TestEqual(TEXT("Blueprint node -> UFunction -> optional and template helper"), Other.Ref<double>(), Expected);
	};
	if (!Call(16.5)) return false;
	if (bReload) return true;
	const auto* FoundGraph = BP->FunctionGraphs.FindByPredicate([](const UEdGraph* G){ return G && G->GetName() == TEXT("Scale"); });
	if (!FoundGraph) return false;
	UEdGraph* Graph = FoundGraph->Get();
	const auto Nodes = Graph->Nodes;
	const FGuid GraphId = Graph->GraphGuid;
	const FString Update = Source.Replace(TEXT("Combat|Score"), TEXT("Combat|Bonus")).Replace(TEXT("score reward"), TEXT("new points"))
		.Replace(TEXT("Base score"), TEXT("Start")).Replace(TEXT(", PinOnly"), TEXT(""))
		.Replace(TEXT("ClingFlag, "), TEXT("")).Replace(TEXT(" + Extra :"), TEXT(" + Extra + 2 :"));
	FClingScriptDocument::SetDraft(*BP, Update);
	if (!FClingScriptDocument::Compile(*BP, Error)) return Fail();
	auto* NewFunction = BP->GeneratedClass->FindFunctionByName(TEXT("Scale"));
	if (!TestTrue(TEXT("Metadata updates in place with a wired Blueprint caller"), Graph->Nodes == Nodes && Graph->GraphGuid == GraphId &&
		NewFunction && NewFunction->GetMetaData(TEXT("Category")) == TEXT("Combat|Bonus") &&
		!NewFunction->HasMetaData(TEXT("ClingFlag")) && NewFunction->GetMetaData(TEXT("Keywords")) == TEXT("new points"))) return false;
	if (!TestTrue(TEXT("Changed and removed UPARAM entries replaced on both classes"), CheckParameters(true)) || !Call(19.5)) return false;
	const FGuid Revision = BP->MethodRevision;
	FClingScriptDocument::SetDraft(*BP, Update.Replace(TEXT("return Input + Input;"), TEXT("return SyntaxError(;")));
	TestFalse(TEXT("Native compiler rejects a helper error"), FClingScriptDocument::Compile(*BP, Error));
	TestTrue(TEXT("Failed helper did not publish"), BP->MethodRevision == Revision && BP->bHasMethodDraft &&
		BP->MethodDocument == Update && BP->GeneratedClass->FindFunctionByName(TEXT("Scale")) == NewFunction);
	FClingScriptDocument::SetDraft(*BP, Update.Replace(TEXT("UFUNCTION(BlueprintCallable, BlueprintAuthorityOnly, BlueprintCosmetic)"), TEXT("")));
	TestFalse(TEXT("Retain published graphs on accidental annotation removal"), FClingScriptDocument::Compile(*BP, Error));
	FClingScriptDocument::DiscardDraft(*BP);
	return Call(19.5);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptSignatureTest, "UECling.ScriptBlueprint.Signatures",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptSignatureTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest to run the external Worker integration tests."));
		return true;
	}
	FString Reload, Error;
	const bool bReload = FParse::Value(FCommandLine::Get(), TEXT("ClingSignaturesReload="), Reload);
	const bool bSave = !bReload && FParse::Param(FCommandLine::Get(), TEXT("ClingSignaturesSave"));
	TStrongObjectPtr<UClingScriptBlueprint> BP(bReload ? LoadObject<UClingScriptBlueprint>(nullptr, *Reload) : Create(bSave));
	if (!TestNotNull(TEXT("Script Blueprint"), BP.Get())) return false;
	TestFalse(TEXT("No native address stored in package"), BP->HasCompiledMethod());
	if (bReload)
	{
		TestEqual(TEXT("Original text on disk"), BP->MethodDocument, FString(Document));
		FKismetEditorUtilities::CompileBlueprint(BP.Get());
		TestTrue(TEXT("An unfinished draft is still present"), BP->bHasMethodDraft && BP->MethodDraft.EndsWith(TEXT("/* unfinished")));
		const FString Draft = BP->MethodDraft;
		const bool bWasDirty = BP->GetOutermost()->IsDirty();
		FClingScriptDocument::BeforePlay(false);
		if (!TestTrue(TEXT("Automatically restored last accepted functions"), BP->HasCompiledMethod())) return false;
		TestTrue(TEXT("Automatic restore preserves the pending draft and package dirtiness"),
			BP->bHasMethodDraft && BP->MethodDraft == Draft && BP->GetOutermost()->IsDirty() == bWasDirty);
		FClingScriptDocument::DiscardDraft(*BP);
	}
	else FClingScriptDocument::SetDraft(*BP, Document);
	auto Compile = [&]()
	{
		if (ClingScriptMethodEditor::Build(*BP, Error)) return true;
		AddError(TEXT("Signature build failed: ") + Error);
		return false;
	};
	if (!bReload && !Compile()) return false;
	TestNull(TEXT("No synthetic Evaluate"), BP->GeneratedClass->FindFunctionByName(TEXT("Evaluate")));
	TestTrue(TEXT("Clear legacy source for typed class"), BP->SourceCode.IsEmpty());
	auto* Scale = BP->GeneratedClass->FindFunctionByName(TEXT("Scale"));
	if (!TestNotNull(TEXT("Function created"), Scale)) return false;
	TestTrue(TEXT("Pure const method"), Scale->HasAllFunctionFlags(FUNC_BlueprintPure | FUNC_Const));
	TestEqual(TEXT("Category"), Scale->GetMetaData(TEXT("Category")), FString(TEXT("Combat|Score")));
	TestEqual(TEXT("Default argument"), Scale->GetMetaData(TEXT("Multiplier")), FString(TEXT("1.5")));
	if (bSave)
	{
		FClingScriptDocument::SetDraft(*BP, BP->MethodDocument + TEXT("/* unfinished"));
		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Public | RF_Standalone;
		const FString File = FPackageName::LongPackageNameToFilename(BP->GetOutermost()->GetName(), FPackageName::GetAssetPackageExtension());
		if (!TestTrue(TEXT("Save new fixture"), UPackage::SavePackage(BP->GetOutermost(), BP.Get(), *File, Args))) return false;
		UE_LOG(LogTemp, Display, TEXT("ClingSignatureFixture %s"), *BP->GetPathName());
		FClingScriptDocument::DiscardDraft(*BP);
	}
	AActor* Actor = Spawn(*BP);
	if (!TestNotNull(TEXT("Instance"), Actor)) return false;
	ON_SCOPE_EXIT { if (IsValid(Actor)) Actor->Destroy(); };
	int32 Legacy = -1;
	TestFalse(TEXT("Wrong legacy ABI refused"), BP->InvokeNamedMethod(Actor, TEXT("Scale"), 7, Legacy));
	TestEqual(TEXT("Failure leaves output untouched"), Legacy, -1);
	FCall ScaleCall(Actor, TEXT("Scale"));
	ScaleCall.Ref<double>(TEXT("Base")) = 12.25;
	ScaleCall.Ref<float>(TEXT("Multiplier")) = 2.0f;
	ScaleCall.Run();
	TestEqual(TEXT("Ordered mixed numeric arguments"), ScaleCall.Ref<double>(), 8.5);
	FCall(Actor, TEXT("ResetScore")).Run();
	ScaleCall.Run();
	TestEqual(TEXT("Void method changed reflected instance field"), ScaleCall.Ref<double>(), 14.5);
	FCall Label(Actor, TEXT("BuildLabel"));
	Label.Ref<FString>(TEXT("Prefix")) = TEXT("分数 ");
	Label.Ref<int64>(TEXT("Hits")) = 5000000001LL;
	Label.Ref<uint8>(TEXT("ChaosLevel")) = 7;
	Label.Run();
	TestTrue(TEXT("Bool return and full-width integer input"), Label.Ref<bool>());
	TestEqual(TEXT("Out string"), Label.Ref<FString>(TEXT("Label")), FString(TEXT("分数 5")));
	TestEqual(TEXT("Second output"), Label.Ref<FName>(TEXT("Key")), FName(TEXT("Critical")));
	FCall Format(Actor, TEXT("FormatName"));
	Format.Ref<FName>(TEXT("Name")) = TEXT("PlayerOne");
	Format.Ref<bool>(TEXT("Upper")) = true;
	Format.Run();
	TestEqual(TEXT("FString return"), Format.Ref<FString>(), FString(TEXT("PLAYERONE")));
	FCall Message(Actor, TEXT("EchoText"));
	Message.Ref<FText>(TEXT("Message")) = FText::FromString(TEXT("测试文本"));
	Message.Run();
	TestEqual(TEXT("FText return"), Message.Ref<FText>().ToString(), FString(TEXT("测试文本")));
	FCall Move(Actor, TEXT("MoveBy"));
	Move.Ref<FVector>(TEXT("Origin")) = FVector(0, 1, 2);
	Move.Ref<FVector>(TEXT("Delta")) = FVector(1, 2, 3);
	Move.Run();
	TestEqual(TEXT("Struct and direct C++ call with a default"), Move.Ref<FVector>(), FVector(7.5, 16, 24.5));
	FCall Counter(Actor, TEXT("Increment"));
	Counter.Ref<int64>(TEXT("Counter")) = 8000000000LL;
	Counter.Ref<int32>(TEXT("Amount")) = 9;
	Counter.Run();
	TestEqual(TEXT("In-out reference updated"), Counter.Ref<int64>(TEXT("Counter")), 8000000009LL);
	TestEqual(TEXT("int64 return"), Counter.Ref<int64>(), 8000000009LL);
	FCall Names(Actor, TEXT("CollectNames"));
	Names.Ref<TArray<FString>>(TEXT("Names")) = {TEXT("One"), TEXT("Two")};
	for (int32 I = 0; I < 128; ++I)
	{
		const FString Last = FString::Printf(TEXT("玩家_%d"), I);
		Names.Ref<FString>(TEXT("Last")) = Last;
		Names.Run();
		const auto& List = Names.Ref<TArray<FString>>();
		if (!TestTrue(TEXT("Array copied and returned"), List.Num() == 3 && List[2] == Last)) return false;
	}
	TestEqual(TEXT("Const-ref array untouched"), Names.Ref<TArray<FString>>(TEXT("Names")).Num(), 2);
	FCall Lookup(Actor, TEXT("Lookup"));
	Lookup.Ref<TMap<FName, int32>>(TEXT("Prices")).Add(TEXT("One"), 13);
	Lookup.Ref<TSet<FName>>(TEXT("Wanted")).Add(TEXT("One"));
	Lookup.Run();
	TestEqual(TEXT("Map and set inputs"), Lookup.Ref<int32>(), 13);
	FCall Target(Actor, TEXT("Pick"));
	Target.Ref<TObjectPtr<AActor>>(TEXT("Target")) = Actor;
	Target.Run();
	TestTrue(TEXT("Object round trip"), Target.Ref<TObjectPtr<AActor>>() == Actor);
	Target.Ref<TObjectPtr<AActor>>(TEXT("Target")) = nullptr;
	Target.Run();
	TestNull(TEXT("Null return replaces old value"), Target.Ref<TObjectPtr<AActor>>().Get());
	FCall Mode(Actor, TEXT("SetSpawnMode"));
	Mode.Ref<ESpawnActorScaleMethod>(TEXT("Mode")) = ESpawnActorScaleMethod::MultiplyWithRoot;
	Mode.Run();
	TestTrue(TEXT("Native Blueprint enum"), Mode.Ref<ESpawnActorScaleMethod>() == ESpawnActorScaleMethod::MultiplyWithRoot);
	FCall Transform(Actor, TEXT("CacheTransform"));
	Transform.Ref<FTransform>(TEXT("Transform")) = FTransform(FVector(11, 12, 13));
	Transform.Run();
	TestEqual(TEXT("Aligned transform return"), Transform.Ref<FTransform>().GetLocation(), FVector(11, 12, 13));
	FCall Class(Actor, TEXT("ActorType"));
	Class.Ref<TSubclassOf<AActor>>(TEXT("Candidate")) = Actor->GetClass();
	Class.Run();
	TestTrue(TEXT("Class value"), Class.Ref<TSubclassOf<AActor>>().Get() == Actor->GetClass());
	FCall Soft(Actor, TEXT("GetSoft"));
	Soft.Ref<TSoftObjectPtr<AActor>>(TEXT("Candidate")) = Actor;
	Soft.Run();
	TestTrue(TEXT("Soft reference"), Soft.Ref<TSoftObjectPtr<AActor>>().Get() == Actor);
	FCall Weight(Actor, TEXT("ReadWeight"));
	Weight.Run();
	TestEqual(TEXT("No inputs"), Weight.Ref<float>(), 0.25f);

	TStrongObjectPtr<UBlueprint> CallerBP(CreateCaller(*BP, Error));
	if (!TestNotNull(TEXT("Call node in a separate Blueprint"), CallerBP.Get()))
	{
		AddError(Error);
		return false;
	}
	AActor* Caller = Spawn(*CallerBP);
	if (!TestNotNull(TEXT("Separate Blueprint actor"), Caller)) return false;
	ON_SCOPE_EXIT { if (IsValid(Caller)) Caller->Destroy(); };
	FCall Other(Caller, TEXT("ShowScore"));
	Other.Ref<TObjectPtr<AActor>>(TEXT("TargetActor")) = Actor;
	Other.Ref<double>(TEXT("StartScore")) = 15.0;
	Other.Run();
	TestEqual(TEXT("Blueprint to Script Blueprint with default"), Other.Ref<double>(), 15.0);
	const FString V2 = BP->MethodDocument.Replace(TEXT("(Base - Score) * Multiplier"), TEXT("(Base - Score) * Multiplier + 10.0"));
	FClingScriptDocument::SetDraft(*BP, V2);
	if (!Compile()) return false;
	if (!TestTrue(TEXT("Body edit keeps existing UFunction"), Actor->FindFunction(TEXT("Scale")) == Scale)) return false;
	ScaleCall.Run();
	TestEqual(TEXT("Original frame reaches v2"), ScaleCall.Ref<double>(), 24.5);
	Other.Run();
	TestEqual(TEXT("Original Blueprint node reaches v2"), Other.Ref<double>(), 25.0);
	FClingScriptDocument::SetDraft(*BP, V2.Replace(TEXT("double Base"), TEXT("float Base")));
	TestFalse(TEXT("Protect a saved signature with connected Blueprint callers"), ClingScriptMethodEditor::Build(*BP, Error));
	if (!TestTrue(TEXT("No caller pins were disconnected"), Error.Contains(TEXT("published signature")) &&
		Actor->FindFunction(TEXT("Scale")) == Scale)) return false;
	Other.Run();
	TestEqual(TEXT("Caller preserved after incompatible edit"), Other.Ref<double>(), 25.0);
	FClingScriptDocument Published;
	if (!FClingScriptDocument::Parse(*BP, V2, Published, Error) || !Published.Find(TEXT("Scale"))) return false;
	FClingScriptDocument::SetDraft(*BP, Published.WithoutMethod(*Published.Find(TEXT("Scale"))));
	if (!TestTrue(TEXT("Deleting a connected Blueprint function preserves caller pins"),
		!ClingScriptMethodEditor::Build(*BP, Error) && Error.Contains(TEXT("delete published function")) &&
		Actor->FindFunction(TEXT("Scale")) == Scale && BP->MethodDocument == V2)) return false;
	Other.Run();
	TestEqual(TEXT("Caller still works after rejected deletion"), Other.Ref<double>(), 25.0);
	FClingScriptDocument::SetDraft(*BP, V2.Replace(TEXT("return 0.25f;"), TEXT("Score = 123; return 0.25f;")));
	TestFalse(TEXT("Const cannot write a member of the native receiver"), ClingScriptMethodEditor::Build(*BP, Error));
	TestTrue(TEXT("Const member access yields a C++ diagnostic"), Error.Contains(TEXT("const")));
	FClingScriptDocument::SetDraft(*BP, V2.Replace(TEXT("return 0.25f;"), TEXT("return MissingOperand + ;")));
	TestFalse(TEXT("Worker rejects invalid body"), ClingScriptMethodEditor::Build(*BP, Error));
	TestTrue(TEXT("Actionable diagnostic"), Error.Contains(TEXT("MissingOperand")));
	TestTrue(TEXT("Retained failed draft and last good text"), BP->bHasMethodDraft && BP->MethodDocument == V2);
	ScaleCall.Run();
	TestEqual(TEXT("Original frame survives failure"), ScaleCall.Ref<double>(), 24.5);
	FClingScriptDocument::SetDraft(*BP, V2.Replace(TEXT("double Base"), TEXT("int32* Base")));
	TestFalse(TEXT("Reject raw pointer before replacing graphs"), ClingScriptMethodEditor::Build(*BP, Error));
	TestTrue(TEXT("Previous generation still bound"), Actor->FindFunction(TEXT("Scale")) == Scale && BP->HasCompiledMethod());
	FClingScriptDocument::DiscardDraft(*BP);
	UE_LOG(LogTemp, Display, TEXT("ClingSignatures reload=%d graphs=%d v2=%.1f iterations=128"), bReload, BP->FunctionGraphs.Num(), ScaleCall.Ref<double>());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptAssistTest, "UECling.ScriptBlueprint.ScriptAPI",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptAssistTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")) &&
		!FParse::Param(FCommandLine::Get(), TEXT("ClingWorkflowWithFiles")))
	{
		AddInfo(TEXT("Run with -ClingScriptMethodTest in an isolated Editor."));
		return true;
	}
	FString Screens, Path;
	FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), Screens);
	const bool bLoad = FParse::Value(FCommandLine::Get(), TEXT("ClingAPIRead="), Path);
	auto& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
	TStrongObjectPtr<UClingScriptBlueprint> Player(Create());
	if (!Player) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Weapon;
	const FString WeaponSource = TEXT(
		"#include \"CoreMinimal.h\"\nUCLASS()\nclass AScript : public AActor\n{\n\tGENERATED_BODY()\npublic:\n"
		"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tint32 Power = 20;\n"
		"\tUFUNCTION(BlueprintCallable)\n\tint32 CalculateDamage(int32 Bonus) { return Power + Bonus; }\n"
		"\tUFUNCTION(BlueprintCallable)\n\tint32 GetAmmo() { return 8; }\n"
		"\tint32 NativeHit(int32 Damage) { return Damage; }\n};\n");
	FString Error;
	if (!bLoad)
	{
		const FString Name = TEXT("BP_Weapon_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(7);
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Weapon.Reset(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			CreatePackage(*(TEXT("/Game/Combat/") + Name)), FName(*Name), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn)));
		if (!Weapon) return false;
		Path = Weapon->GetPathName();
		FAssetRegistryModule::AssetCreated(Weapon.Get());
		FClingScriptDocument::SetDraft(*Weapon, WeaponSource);
		if (!FClingScriptDocument::Compile(*Weapon, Error)) { AddError(Error); return false; }
		FClingScriptDocument::SetDraft(*Weapon, WeaponSource.Replace(TEXT("GetAmmo"), TEXT("DraftOnly")));
		if (!TestFalse(TEXT("Index has no function bodies"), Weapon->PublishedScriptAPI.Contains(TEXT("return Power")))) return false;
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingAPISave")))
		{
			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Public | RF_Standalone;
			const auto File = FPackageName::LongPackageNameToFilename(Weapon->GetPackage()->GetName(), FPackageName::GetAssetPackageExtension());
			if (!TestTrue(TEXT("Save API fixture"), !FPaths::FileExists(File) &&
				UPackage::SavePackage(Weapon->GetOutermost(), Weapon.Get(), *File, Args))) return false;
			AddInfo(TEXT("ClingAPIRead=") + Path);
		}
	}
	const FString Name = FPackageName::ObjectPathToObjectName(Path);
	const FString Type = TEXT("A") + Name;
	const FString Header = TEXT("ScriptBlueprint") + FPackageName::ObjectPathToPackageName(Path) + TEXT(".h");
	const FString Directive = TEXT("#include \"") + Header + TEXT("\"");
	auto View = SNew(SClingScriptViews, Player.Get());
	if (bLoad)
	{
		Registry.WaitForCompletion();
		if (!TestNull(TEXT("Peer initially unloaded"), FindObject<UClingScriptBlueprint>(nullptr, *Path))) return false;
	}
	View->Catalog.Refresh(*Player, true);
	const FString Start = TEXT("#include \"CoreMinimal.h\"\n#include \"GameFramework/Actor.h\"\n\nUCLASS()\nclass AScript : public AActor\n{\n\tGENERATED_BODY()\npublic:\n")
		TEXT("\tUFUNCTION(BlueprintCallable)\n\tint32 Attack(") + Type + TEXT("* Weapon, int32 Bonus)\n\t{\n\t\treturn Weapon->");
	const FString End = TEXT(";\n\t}\n};\n");
	auto Members = View->Catalog.Suggest(Start, Start + End, View->Doc, false, FString());
	const auto InBrowser = View->Catalog.Suggest(FString(), Start + End, View->Doc, true, Type);
	AddInfo(FString::Printf(TEXT("API %s: %d browser rows, %d receiver matches, %d legacy assets, %d header edits"),
		*Type, InBrowser.Num(), Members.Num(), View->Catalog.LegacyCount(), View->Catalog.Includes(FString(), Start).Count));
	for (const auto& Member : Members) AddInfo(Member->Symbol.Owner + TEXT(" / ") + Member->Symbol.Declaration);
	auto Has = [&](const TCHAR* Member)
	{
		return Members.ContainsByPredicate([&](const auto& Item) { return Item->Symbol.Owner == Type && Item->Symbol.Name == Member; });
	};
	if (!TestTrue(TEXT("Only the accepted UFunctions, C++ method and field on this receiver"),
		Has(TEXT("CalculateDamage")) && Has(TEXT("GetAmmo")) && Has(TEXT("NativeHit")) && Has(TEXT("Power")) && !Has(TEXT("DraftOnly"))))
	{
		if (Weapon) AddInfo(Weapon->PublishedScriptAPI);
		return false;
	}
	if (!TestTrue(TEXT("No completions in comments or literal strings"),
		View->Catalog.Suggest(Start + TEXT(" /* Weapon->"), Start, View->Doc, false, FString()).IsEmpty() &&
		View->Catalog.Suggest(Start + TEXT(" TEXT(\"Weapon->"), Start, View->Doc, false, FString()).IsEmpty())) return false;
	if (!TestTrue(TEXT("No unknown receivers or duplicate imports"),
		View->Catalog.Suggest(Start + TEXT("Unknown->"), Start, View->Doc, false, FString()).IsEmpty() &&
		!View->Catalog.Includes(FString(), Directive + TEXT("\n") + Start).Count)) return false;
	const FString Noise = TEXT("// UUserWidget* Preview;\nconst char* Value = R\"(UUserWidget* Preview;)\";\n#if 0\nUUserWidget* Stub;\n#endif\n");
	TestEqual(TEXT("Ignore comments, raw literals and conditional sections"), View->Catalog.Includes(FString(), Noise).Count, 0);
	const auto Widget = View->Catalog.Suggest(TEXT("UUserWidget* Panel; Panel->AddToV"), FString(), View->Doc, false, FString());
	if (!TestTrue(TEXT("Built-in completion finds a loaded UE public UFunction"), Widget.ContainsByPredicate([](const auto& Item)
	{
		return Item->Symbol.Kind == FClingScriptSymbol::EKind::Function && Item->Symbol.Owner == TEXT("UUserWidget") &&
			Item->Insert == TEXT("AddToViewport()") && Item->Symbol.Header == TEXT("Blueprint/UserWidget.h");
	}))) return false;
	const auto Inherited = View->Catalog.Suggest(TEXT("UUserWidget* Panel; Panel->SetVisi"), FString(), View->Doc, false, FString());
	if (!TestTrue(TEXT("A public inherited member is offered once"), Inherited.FilterByPredicate([](const auto& Item)
	{
		return Item->Insert == TEXT("SetVisibility()");
	}).Num() == 1)) return false;
	if (!TestTrue(TEXT("An instance method cannot be inserted after a class qualifier"),
		View->Catalog.Suggest(TEXT("UUserWidget::AddToV"), FString(), View->Doc, false, FString()).IsEmpty())) return false;
	if (bLoad)
	{
		if (!TestNull(TEXT("Registry lookup and completion left the peer unloaded"), FindObject<UClingScriptBlueprint>(nullptr, *Path))) return false;
		AddInfo(TEXT("Found an accepted interface without loading ") + Path);
	}
	View->SwitchTo(SClingScriptViews::EView::Text);
	auto Main = View->Code;
	const FString Raw = Start + TEXT("CalculateDamage(Bonus)") + End;
	Main->SetText(FText::FromString(Raw));
	Main->GoTo(FTextLocation(11, 7));
	View->SyncEditorIncludes();
	const FString Expected = Raw.Replace(TEXT("#include \"GameFramework/Actor.h\"\n"), *(TEXT("#include \"GameFramework/Actor.h\"\n") + Directive + TEXT("\n")));
	if (!TestEqual(TEXT("Paste writes one real script include"), Player->MethodDraft, Expected) ||
		!TestEqual(TEXT("The Slate text matches the draft after platform newline conversion"),
			Main->GetText().ToString().Replace(TEXT("\r\n"), TEXT("\n")), Expected) ||
		!TestEqual(TEXT("Caret line follows inserted header"), Main->GetCursorLocation().GetLineIndex(), 12) ||
		!TestEqual(TEXT("Caret column preserved"), Main->GetCursorLocation().GetOffset(), 7)) return false;
	Main->SetText(FText::FromString(Raw));
	View->SyncEditorIncludes();
	if (!TestEqual(TEXT("Manual removal stays removed"), Player->MethodDraft, Raw)) return false;
	View->FixIncludes();
	if (!TestEqual(TEXT("Add missing includes repairs existing source"), Player->MethodDraft, Expected)) return false;
	View->SwitchTo(SClingScriptViews::EView::Members);
	if (!View->Code || !TestEqual(TEXT("Open method"), View->Selected, FString(TEXT("Attack")))) return false;
	if (bLoad)
	{
		Weapon.Reset(FindObject<UClingScriptBlueprint>(nullptr, *Path));
		if (!TestNotNull(TEXT("Using the imported type resolves the selected asset"), Weapon.Get())) return false;
		if (!FClingScriptDocument::RestoreAccepted(*Weapon, Error)) { AddError(Error); return false; }
	}
	auto Body = View->Code;
	const FString Line = TEXT("return Weapon->");
	Body->SetText(FText::FromString(Line));
	Body->GoTo(FTextLocation(0, Line.Len()));
	View->RefreshSuggestions();
	if (!TestTrue(TEXT("Receiver matches saved declarations"), View->Suggestions.Num() >= 4)) return false;
	if (!Screens.IsEmpty())
	{
		auto Window = SNew(SWindow).ClientSize(FVector2D(1340, 850))[View];
		FSlateApplication::Get().AddWindow(Window);
		TestTrue(TEXT("Completion strip"), ClingViewTest::Capture(View, Screens, TEXT("ScriptCompletions.png")));
		View->ToggleBrowser();
		View->SymbolSearch->SetText(INVTEXT("CalculateDamage"));
		TestTrue(TEXT("Script API browser"), ClingViewTest::Capture(View, Screens, TEXT("ScriptAPI.png")));
		View->ToggleBrowser();
		Window->SetContent(SNullWidget::NullWidget);
		Window->RequestDestroyWindow();
	}
	Body->SetText(FText::FromString(Line + TEXT("Calc")));
	Body->GoTo(FTextLocation(0, Line.Len() + 4));
	View->RefreshSuggestions();
	if (!TestTrue(TEXT("Filtered signature"), View->Suggestions.Num() == 1 &&
		View->Suggestions[0]->Symbol.Declaration.Contains(TEXT("int32 CalculateDamage(int32 Bonus)")))) return false;
	View->UseSuggestion(View->Suggestions[0]);
	if (!TestEqual(TEXT("Completion replaces only the prefix"), Body->GetText().ToString(), Line + TEXT("CalculateDamage()"))) return false;
	View->RefreshSuggestions();
	if (!TestTrue(TEXT("Argument hint stays visible"), View->Suggestions.Num() == 1 && View->Suggestions[0]->bInsideCall)) return false;
	const auto& Hint = *View->Suggestions[0];
	if (!TestTrue(TEXT("Argument hint marks the parameter, not the method or return type"),
		Hint.ArgStart > 0 && Hint.Symbol.Declaration.Mid(Hint.ArgStart, Hint.ArgEnd - Hint.ArgStart) == TEXT("int32 Bonus"))) return false;
	const auto Nested = View->Catalog.Suggest(TEXT("this->Attack(FindWeapon(1, 2), "), View->Doc.Text, View->Doc, false, FString());
	if (!TestTrue(TEXT("A comma inside a nested call does not advance the outer argument"),
		Nested.Num() == 1 && Nested[0]->bInsideCall && Nested[0]->ArgStart > 0 &&
		Nested[0]->Symbol.Declaration.Mid(Nested[0]->ArgStart, Nested[0]->ArgEnd - Nested[0]->ArgStart) == TEXT("int32 Bonus"))) return false;
	Body->GetTextWidget()->InsertTextAtCursor(FString(TEXT("Bonus")));
	Body->GoTo(FTextLocation(0, Body->GetText().ToString().Len()));
	Body->GetTextWidget()->InsertTextAtCursor(FString(TEXT(";")));
	const FString Both = TEXT("const auto File = FPaths::GetCleanFilename(TEXT(\"Demo.txt\"));\n") + Body->GetText().ToString();
	Body->SetText(FText::FromString(Both));
	if (!TestTrue(TEXT("Body auto-import leaves its text and signature intact"),
		Player->MethodDraft.Contains(TEXT("#include \"Misc/Paths.h\"")) &&
		Player->MethodDraft.Contains(TEXT("Weapon->CalculateDamage(Bonus);")) && !Body->GetText().ToString().Contains(TEXT("#include")))) return false;
	const FString Prior = Player->MethodDraft;
	View->EditSignature(false);
	if (!View->MethodForm) return false;
	View->MethodForm->SelectPage(2);
	const FString Proposed = TEXT("const auto AppName = FApp::GetProjectName();\n") + Both;
	View->MethodForm->BodyEditor->SetText(FText::FromString(Proposed));
	if (!TestTrue(TEXT("Form stages an include without editing the asset"), Player->MethodDraft == Prior && View->AssistedIncludes.Contains(TEXT("Misc/App.h")))) return false;
	View->CancelSignature();
	if (!TestEqual(TEXT("Cancel leaves the draft intact"), Player->MethodDraft, Prior)) return false;
	View->EditSignature(false);
	View->MethodForm->SelectPage(2);
	View->MethodForm->BodyEditor->SetText(FText::FromString(Proposed));
	View->AddMember();
	if (View->bError) { AddError(View->Status.ToString()); return false; }
	if (!TestTrue(TEXT("Apply commits both header and edited body"), !View->MethodForm && Player->MethodDraft.Contains(TEXT("Misc/App.h")) &&
		Player->MethodDraft.Contains(TEXT("GetProjectName")))) return false;
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingAPIWithNative")))
	{
		const auto Plain = View->Catalog.Suggest(TEXT("FScoreLedger Ledger; Ledger."), FString(), View->Doc, false, FString());
		const auto Static = View->Catalog.Suggest(TEXT("FScoreLedger::"), FString(), View->Doc, false, FString());
		if (!TestTrue(TEXT("Plain header exposes the public methods, not private History"), Plain.Num() == 2 &&
			Plain.ContainsByPredicate([](const auto& Choice)
			{
				return Choice->Symbol.Name == TEXT("Credit") && Choice->Symbol.bArguments &&
					Choice->Symbol.Declaration == TEXT("int32 Credit(int32 Points)") && Choice->Symbol.Header == TEXT("ScoreLedger.h");
			}) && Static.Num() == 1 && Static[0]->Symbol.Name == TEXT("Preview") &&
			!Plain.ContainsByPredicate([](const auto& Choice) { return Choice->Symbol.Name == TEXT("History"); }))) return false;
		const FString Receiver = TEXT("AScriptScoreBoard* Board; Board->Pre");
		const auto Native = View->Catalog.Suggest(Receiver, Receiver, View->Doc, false, FString());
		if (!TestTrue(TEXT("Real file script UFunction in the project API"), Native.ContainsByPredicate([](const auto& Choice)
		{
			return Choice->Symbol.Name == TEXT("Preview") && Choice->Symbol.Kind == FClingScriptSymbol::EKind::Function &&
				Choice->Symbol.Header == TEXT("ScoreBoard.h") && Choice->Insert == TEXT("Preview()");
		}))) return false;
		const FString StructUse = TEXT("FScriptScoreSummary Score;\nScore.Total = Bonus;\n");
		View->Code->SetText(FText::FromString(StructUse + Proposed.Replace(TEXT("CalculateDamage(Bonus)"), TEXT("CalculateDamage(Score.Total)"))));
		if (!TestTrue(TEXT("File USTRUCT use adds its project header"), Player->MethodDraft.Contains(TEXT("#include \"ScoreBoard.h\"")))) return false;
	}
	const bool bMirror = FParse::Param(FCommandLine::Get(), TEXT("ClingAPIWithStruct"));
	if (bMirror)
	{
		const FString Setup = TEXT("FCombatDamage Hit;\n");
		const auto Fields = View->Catalog.Suggest(Setup + TEXT("Hit.Am"), Setup, View->Doc, false, FString());
		if (!TestTrue(TEXT("Registered Script Struct suggests reflected fields"), Fields.ContainsByPredicate([](const auto& Choice)
		{
			return Choice->Symbol.Name == TEXT("Amount") && Choice->Symbol.Header == TEXT("Game/Combat/Damage.h");
		}))) return false;
		View->Code->SetText(FText::FromString(Setup + Proposed.Replace(TEXT("CalculateDamage(Bonus)"),
			TEXT("CalculateDamage(Bonus + Hit.Amount)"))));
		if (!TestTrue(TEXT("Script Struct adds the stable mirrored include"),
			Player->MethodDraft.Contains(TEXT("#include \"Game/Combat/Damage.h\"")))) return false;
	}
	const FString Compiling = Player->MethodDraft;
	View->Compile();
	if (View->bError) { AddError(View->Status.ToString()); return false; }
	if (!TestEqual(TEXT("F7 leaves edited source unchanged"), Player->MethodDocument, Compiling)) return false;
	FString ExpectedCompiler;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingExpectedCompiler="), ExpectedCompiler))
	{
		if (!TestTrue(TEXT("Cross-script call uses the expected environment"), Player->GetCompilerLabel().StartsWith(ExpectedCompiler))) return false;
		if (bMirror && ExpectedCompiler == TEXT("PCH") &&
			!TestTrue(TEXT("PCH still uses the adopted Script Struct declarations"),
				Player->GetCompilerDetail().Contains(TEXT("active script generated headers")))) return false;
	}
	AActor* Item = Spawn(*Weapon);
	AActor* Owner = Spawn(*Player);
	ON_SCOPE_EXIT
	{
		if (IsValid(Item)) Item->Destroy();
		if (IsValid(Owner)) Owner->Destroy();
	};
	if (!Item || !Owner || !TestNotNull(TEXT("Attack was published"), Owner->FindFunction(TEXT("Attack")))) return false;
	FCall Attack(Owner, TEXT("Attack"));
	Attack.Ref<TObjectPtr<AActor>>(TEXT("Weapon")) = Item;
	Attack.Ref<int32>(TEXT("Bonus")) = 3;
	Attack.Run();
	AddInfo(FString::Printf(TEXT("Attack => %d | %s | %s | %s"), Attack.Ref<int32>(), *Type,
		*View->ActiveEditor()->GetProviderLabel().ToString(), *Player->GetCompilerLabel()));
	return TestEqual(TEXT("The suggested cross-script invocation runs in UE"), Attack.Ref<int32>(), bMirror ? 60 : 23);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptInputTest, "UECling.ScriptBlueprint.SlateCompletion",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

// Scope to the hosted editor when asserting ownership, or to the entire view
// when exercising the same key sequence with both providers.
static bool HasCompletionLabel(const TSharedRef<SWidget>& Node, const FString& Label, TSharedPtr<SWidget>* Found = nullptr)
{
	if (!Node->GetVisibility().IsVisible()) return false;
	if (Node->GetType() == TEXT("STextBlock") &&
		StaticCastSharedRef<STextBlock>(Node)->GetText().ToString() == Label)
	{
		if (Found) *Found = Node;
		return true;
	}
	if (auto* Children = Node->GetChildren())
		for (int32 I = 0; I < Children->Num(); ++I)
			if (HasCompletionLabel(Children->GetChildAt(I), Label, Found)) return true;
	return false;
}

bool FClingScriptInputTest::RunTest(const FString&)
{
	FString Path;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")) ||
		!FParse::Value(FCommandLine::Get(), TEXT("ClingAPIRead="), Path))
	{
		AddInfo(TEXT("Use the path from ScriptAPI -ClingAPISave with -ClingScriptMethodTest -ClingAPIRead=..."));
		return true;
	}
	auto Asset = MakeShared<TStrongObjectPtr<UClingScriptBlueprint>>(ClingSignatureTest::Create());
	if (!Asset->Get()) return false;
	auto View = SNew(SClingScriptViews, Asset->Get());
	auto Window = SNew(SWindow).ClientSize(FVector2D(1120, 720))[View];
	FSlateApplication::Get().AddWindow(Window);
	View->ShowText();
	const FString Type = TEXT("A") + FPackageName::ObjectPathToObjectName(Path);
	const FString Text = TEXT("#include \"CoreMinimal.h\"\nUCLASS()\nclass AScript : public AActor\n{\nGENERATED_BODY()\npublic:\n")
		TEXT("UFUNCTION(BlueprintCallable)\nint32 Count(") + Type + TEXT("* Weapon)\n{\nreturn Weapon-\n}\n};");
	View->Code->SetText(FText::FromString(Text));
	View->Code->GoTo(FTextLocation(9, 14));
	const auto Input = View->Code->GetTextWidget();
	const auto CheckEditing = [this, View, Window](int32& Step, bool bHosted)
	{
		auto& Slate = FSlateApplication::Get();
		const auto Body = View->Code;
		const auto Key = [&](FKey K, bool Ctrl = false)
		{
			FKeyEvent Event(K, FModifierKeysState(false, false, Ctrl, false, false, false, false, false, false), 0, false, 0, 0);
			Slate.ProcessKeyDownEvent(Event);
			Slate.ProcessKeyUpEvent(Event);
		};
		const auto At = [](const FString& Line) { return FTextLocation(1, Line.Len()); };
		const auto ReadBody = [&] { return Body->GetText().ToString().Replace(TEXT("\r\n"), TEXT("\n")); };
		const FString Decl = TEXT("FScoreLedger Ledger;\n");
		const FString Prefix = TEXT("return Ledger.Cr");
		const FString Existing = Decl + TEXT("return Ledger.Credit(7);");
		if (Step == 6)
		{
			if (!TestTrue(FString::Printf(TEXT("Accepting a method places the caret inside its argument list (row %d, col %d)"),
				Body->GetCursorLocation().GetLineIndex(), Body->GetCursorLocation().GetOffset()),
				Body->GetCursorLocation() == At(TEXT("return Ledger.Credit(")))) return true;
			if (!HasCompletionLabel(View, TEXT("int32 Points")) && !HasCompletionLabel(View, TEXT("int Points"))) return false;
			FString Folder;
			if (FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), Folder))
				TestTrue(TEXT("Active argument screenshot"), ClingViewTest::Capture(View, Folder,
					bHosted ? TEXT("HostedArgs.png") : TEXT("BuiltInArgs.png")));
			Key(EKeys::Escape);
			Step = 61;
			return false;
		}
		if (Step == 61)
		{
			// Slate resolves visibility attributes during the next prepass.
			TestTrue(TEXT("Escape only closes the hint"), !HasCompletionLabel(View, TEXT("int32 Points")) &&
				!HasCompletionLabel(View, TEXT("int Points")) && Body->GetCursorLocation() == At(TEXT("return Ledger.Credit(")));
			Body->SetText(FText::FromString(Existing));
			Body->GoTo(At(Prefix));
			Key(EKeys::SpaceBar, true);
			Step = 7;
			return false;
		}
		else if (Step == 7)
		{
			if (!HasCompletionLabel(View, TEXT("Credit"))) return false;
			Key(EKeys::Enter);
			if (!TestTrue(TEXT("Manual Enter preserves the rest of the call and its existing arguments"),
				ReadBody() == Existing && Body->GetCursorLocation() == At(TEXT("return Ledger.Credit")))) return true;
			Body->SetText(FText::FromString(Decl + Prefix));
			Body->GoTo(At(Prefix));
			Slate.ProcessKeyCharEvent(FCharacterEvent('e', FModifierKeysState(), 0, false));
		}
		else if (Step == 8)
		{
			if (!HasCompletionLabel(View, TEXT("Credit"))) return false;
			Key(EKeys::Enter);
			if (!TestTrue(TEXT("Automatic completion does not steal a newline in ") + ReadBody().Replace(TEXT("\n"), TEXT("\\n")),
				ReadBody().StartsWith(Decl + Prefix + TEXT("e\n")) && !ReadBody().Contains(TEXT("Credit")))) return true;
			Body->SetText(FText::FromString(Decl + Prefix));
			Body->GoTo(At(Prefix));
			Slate.ProcessKeyCharEvent(FCharacterEvent('e', FModifierKeysState(), 0, false));
		}
		else if (Step == 9)
		{
			if (!HasCompletionLabel(View, TEXT("Credit"))) return false;
			Key(EKeys::Down);
			Key(EKeys::Enter);
			TestTrue(TEXT("A deliberate selection enables Enter"), ReadBody() == Decl + TEXT("return Ledger.Credit()"));
			Key(EKeys::Escape);
			Body->SetText(FText::FromString(Decl + Prefix));
			Body->GoTo(At(Prefix));
			Key(EKeys::SpaceBar, true);
		}
		else if (Step == 10)
		{
			TSharedPtr<SWidget> Label;
			if (!HasCompletionLabel(View, TEXT("Credit"), &Label)) return false;
			const auto& Rect = Label->GetCachedGeometry();
			if (Rect.GetLocalSize().X <= 0) return false;
			// Route the events entirely within this test window. Never move the OS pointer.
			const FVector2D Center = Rect.LocalToAbsolute(Rect.GetLocalSize() * .5f);
			// Pointer routing needs an entry for every virtual cursor. A plain
			// widget path generated for keyboard navigation has no such entries.
			auto Hit = Window->GetHittestGrid().GetBubblePath(Center, 0.f, false, 0);
			if (!TestTrue(TEXT("Hit testing at the label reaches the candidate button"), !Hit.IsEmpty() &&
				Hit[0].Widget == Window && Hit.ContainsByPredicate([](const FWidgetAndPointer& W)
				{ return W.Widget->GetType() == TEXT("SButton"); }))) return true;
			const FWidgetPath Widgets(Hit);
			const TSet<FKey> None, Held{ EKeys::LeftMouseButton };
			Slate.RoutePointerMoveEvent(Widgets, FPointerEvent(0, Center, Center, None, EKeys::Invalid, 0, FModifierKeysState()), true);
			Slate.RoutePointerDownEvent(Widgets, FPointerEvent(0, Center, Center, Held, EKeys::LeftMouseButton, 0, FModifierKeysState()));
			Slate.RoutePointerUpEvent(Widgets, FPointerEvent(0, Center, Center, None, EKeys::LeftMouseButton, 0, FModifierKeysState()));
			if (!TestTrue(FString::Printf(TEXT("Click inserts once and retains focus (focused %d, caret %d, text %s)"),
				Body->GetTextWidget()->HasKeyboardFocus(), Body->GetCursorLocation().GetOffset(), *ReadBody().Replace(TEXT("\n"), TEXT("\\n"))),
				Body->GetTextWidget()->HasKeyboardFocus() && ReadBody() == Decl + TEXT("return Ledger.Credit()") &&
				Body->GetCursorLocation() == At(TEXT("return Ledger.Credit(")))) return true;
			for (const TCHAR C : FString(TEXT("(7))"))) Slate.ProcessKeyCharEvent(FCharacterEvent(C, FModifierKeysState(), 0, false));
			if (!TestTrue(TEXT("A typed inner parenthesis is inserted, the generated closing parenthesis is skipped"),
				ReadBody() == Decl + TEXT("return Ledger.Credit((7))") && Body->GetCursorLocation() == At(TEXT("return Ledger.Credit((7))")))) return true;
			AddInfo(TEXT("Checked caret, active parameter, Escape, existing arguments, automatic newline, deliberate Enter and mouse click. Nested closing parenthesis OK."));
			const FString Access = TEXT("return Weapon-");
			Body->SetText(FText::FromString(Access));
			Body->GoTo(FTextLocation(0, Access.Len()));
			Slate.ProcessKeyCharEvent(FCharacterEvent('>', FModifierKeysState(), 0, false));
		}
		else if (Step == 11)
		{
			if (!HasCompletionLabel(View, TEXT("FUNC")) && !HasCompletionLabel(View, TEXT("VAR"))) return false;
			FString Folder;
			if (FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), Folder))
				TestTrue(TEXT("Multiple choices screenshot"), ClingViewTest::Capture(View, Folder,
					bHosted ? TEXT("HostedMembers.png") : TEXT("BuiltInMembers.png")));
			Key(EKeys::PageDown);
			Key(EKeys::PageUp);
			Key(EKeys::Escape);
			TestTrue(TEXT("Paging and closing never edit the expression"), ReadBody() == TEXT("return Weapon->") &&
				Body->GetTextWidget()->HasKeyboardFocus());
			return true;
		}
		++Step;
		return false;
	};
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingTestSemanticCompletion")))
	{
		View->SyncEditorIncludes();
		Input->InsertTextAtCursor(FString(TEXT(">GetAm")));
		View->RefreshSuggestions();
		if (!TestTrue(TEXT("Before focus the built-in index owns the fragment"), View->Code->GetHosted().IsValid() &&
			!View->HasLanguageCompletion() && View->Suggestions.Num() == 1 && View->Suggestions[0]->Symbol.Name == TEXT("GetAmmo")))
		{
			Window->RequestDestroyWindow();
			return false;
		}
		const auto Stale = View->Suggestions[0];
		const double End = FPlatformTime::Seconds() + 75.;
		AddCommand(new FFunctionLatentCommand([this, Asset, View, Window, Input, Stale, End, CheckEditing, Step = 0,
			Other = TSharedPtr<SClingCodeEditor>()]() mutable
		{
			auto& Slate = FSlateApplication::Get();
			const auto Finish = [&]() { Window->RequestDestroyWindow(); return true; };
			const auto Key = [&](FKey K, bool Ctrl = false, bool Shift = false)
			{
				FKeyEvent Event(K, FModifierKeysState(Shift, false, Ctrl, false, false, false, false, false, false), 0, false, 0, 0);
				Slate.ProcessKeyDownEvent(Event);
				Slate.ProcessKeyUpEvent(Event);
			};
			if (FPlatformTime::Seconds() >= End)
			{
				AddError(FString::Printf(TEXT("Completion ownership timed out at %d, focus=%d, fallback=%d, %s"), Step,
					View->Code->GetTextWidget()->HasKeyboardFocus(), View->Suggestions.Num(), *View->Code->GetProviderDetail().ToString()));
				return Finish();
			}
			if (Step == 0)
			{
				Slate.SetKeyboardFocus(Input, EFocusCause::SetDirectly);
				++Step;
				return false;
			}
			const auto Host = View->Code->GetHosted();
			if (Step == 3)
			{
				if (View->bAssistQueued || View->Suggestions.IsEmpty()) return false;
				TestTrue(TEXT("Loss of the active service restores one built-in result without another keystroke"),
					!View->HasLanguageCompletion() && View->ShowAssistPanel() && View->Suggestions.Num() == 1 &&
					View->Suggestions[0]->Symbol.Name == TEXT("GetAmmo"));
				AddInfo(View->Code->GetProviderLabel().ToString() + TEXT(" - built-in fallback after the shared session changed"));
				if (!FParse::Param(FCommandLine::Get(), TEXT("ClingTestFragmentIncludes"))) return Finish();
				View->SwitchTo(SClingScriptViews::EView::Members);
				if (!TestTrue(TEXT("Switched to the body alone"), View->Code && View->Code->GetHosted() &&
					View->Selected == TEXT("Count") && View->Code->GetTextWidget() != Input)) return Finish();
				Slate.SetKeyboardFocus(View->Code->GetTextWidget(), EFocusCause::SetDirectly);
				++Step;
				return false;
			}
			if (Step >= 4)
			{
				const auto Body = View->Code;
				Host->TickLanguageServerForAutomation();
				if (!Body->HasLanguageCompletion() || !Body->GetTextWidget()->HasKeyboardFocus()) return false;
				if (Step >= 6) return CheckEditing(Step, true) ? Finish() : false;
				if (Step == 4)
				{
					// This type has no reflection, and was not visible on focus.
					const FString Last = TEXT("return Ledger.Cr");
					Body->SetText(FText::FromString(TEXT("FScoreLedger Ledger;\n") + Last));
					Body->GoTo(FTextLocation(1, Last.Len()));
					if (!TestTrue(TEXT("New include goes to the draft outside the body"), Asset->Get()->MethodDraft.Contains(
						TEXT("#include \"ScoreLedger.h\"")) && !Body->GetText().ToString().Contains(TEXT("#include")))) return Finish();
					AddInfo(TEXT("Typed FScoreLedger and added its header in the same active fragment."));
					// Exercise automatic typing here. The full-source case above
					// already checks explicit Ctrl+Space with a different receiver.
					Slate.ProcessKeyCharEvent(FCharacterEvent('e', FModifierKeysState(), 0, false));
					++Step;
					return false;
				}
				if (!HasCompletionLabel(Host->GetWidget(), TEXT("Credit"))) return false;
				TestFalse(TEXT("No second list in the body"), View->ShowAssistPanel());
				FString Screens;
				if (FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), Screens))
					TestTrue(TEXT("Method completion screenshot"), ClingViewTest::Capture(View, Screens, TEXT("HostedBody.png")));
				Key(EKeys::Tab);
				TestTrue(TEXT("Non-reflected method is available without refocusing"), Asset->Get()->MethodDraft.Contains(TEXT("return Ledger.Credit(")));
				AddInfo(Body->GetProviderLabel().ToString() + TEXT(" - ") + Asset->Get()->MethodDraft);
				++Step;
				return false;
			}
			Host->TickLanguageServerForAutomation();
			if (!View->HasLanguageCompletion()) return false;
			if (Step == 1)
			{
				if (View->bAssistQueued || !View->Suggestions.IsEmpty()) return false;
				const auto Prior = Input->GetText().ToString();
				View->UseSuggestion(Stale);
				View->RefreshSuggestions();
				if (!TestTrue(TEXT("Readiness invalidates delayed fallback requests and clicks"),
					!View->ShowAssistPanel() && Input->GetText().ToString() == Prior)) return Finish();
				Key(EKeys::SpaceBar, true, true);
				if (!TestTrue(TEXT("Explicit project search is still available"), View->bBrowser && View->ShowAssistPanel())) return Finish();
				Key(EKeys::Escape);
				if (!TestTrue(TEXT("Closing project search restores code input"), !View->bBrowser && Input->HasKeyboardFocus())) return Finish();
				Key(EKeys::SpaceBar, true);
				++Step;
				return false;
			}
			if (!TestTrue(TEXT("Only the hosted editor owns completion after Ctrl+Space"), !View->ShowAssistPanel() &&
				!View->bManualPick && View->Suggestions.IsEmpty())) return Finish();
			if (!HasCompletionLabel(Host->GetWidget(), TEXT("GetAmmo"))) return false;
			FString Screens;
			if (FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), Screens))
				TestTrue(TEXT("Hosted completion screenshot"), ClingViewTest::Capture(View, Screens, TEXT("HostedOnly.png")));
			Key(EKeys::Tab);
			const auto Result = Input->GetText().ToString();
			TestTrue(TEXT("One Tab inserts the public event call, preserving Blueprint dispatch"),
				Result.Contains(TEXT("return Weapon->GetAmmo()"), ESearchCase::CaseSensitive) &&
				Result.Find(TEXT("GetAmmo")) == Result.Find(TEXT("GetAmmo"), ESearchCase::CaseSensitive, ESearchDir::FromEnd) &&
				Asset->Get()->MethodDraft.Contains(TEXT("return Weapon->GetAmmo()"), ESearchCase::CaseSensitive));
			AddInfo(View->Code->GetProviderLabel().ToString() + TEXT(" - ") + Result);
			// A second fragment takes the shared client, releasing the first.
			// No process termination or mocked language server is involved.
			// The caret is past the closing parenthesis after accepting. Place it
			// back after the same partial identifier before switching providers.
			Input->GoTo(FTextLocation(10, FString(TEXT("return Weapon->GetAm")).Len()));
			Other = SNew(SClingCodeEditor).Text(INVTEXT("int foo;"));
			if (!TestTrue(TEXT("Second fragment is hosted"), Other->GetHosted().IsValid())) return Finish();
			Other->GetHosted()->GoToDefinition();
			if (!TestFalse(TEXT("Previous fragment released the service"), View->HasLanguageCompletion())) return Finish();
			++Step;
			return false;
		}));
		return true;
	}
	// A hosted widget can prepare its workspace synchronously before noticing
	// an unavailable language service. Allow time for that first focus.
	const double Deadline = FPlatformTime::Seconds() + (View->Code->GetHosted() ? 45. : 8.);
	AddCommand(new FFunctionLatentCommand([this, Asset, View, Window, Input, Type, Deadline, CheckEditing, Step = 0]() mutable
	{
		auto& Slate = FSlateApplication::Get();
		const auto Finish = [&]()
		{
			Window->RequestDestroyWindow();
			return true;
		};
		if (FPlatformTime::Seconds() >= Deadline)
		{
			AddError(FString::Printf(TEXT("Slate completion timed out at %d, focus=%d, suggestions=%d: %s"), Step,
				Input->HasKeyboardFocus(), View->Suggestions.Num(), *Input->GetText().ToString()));
			return Finish();
		}
		if (!Step)
		{
			Slate.SetKeyboardFocus(Input, EFocusCause::SetDirectly);
			if (View->bAssistQueued || !Input->HasKeyboardFocus()) return false;
			const FTextLocation Cursor = Input->GetCursorLocation();
			if (!TestTrue(TEXT("The real tick inserts the script header"),
					Input->GetText().ToString().Contains(TEXT("ScriptBlueprint/Game/Combat/"))) ||
				!TestEqual(TEXT("Caret follows the inserted include"), Cursor.GetLineIndex(), 10) ||
				!TestEqual(TEXT("Caret keeps its column"), Cursor.GetOffset(), 14)) return Finish();
			Slate.ProcessKeyCharEvent(FCharacterEvent('>', FModifierKeysState(), 0, false));
			++Step;
			return false;
		}
		if (Step == 1)
		{
			if (View->bAssistQueued || View->Suggestions.IsEmpty()) return false;
			if (!TestTrue(TEXT("Automatic suggestions appear for the typed receiver"),
				View->Suggestions[0]->Symbol.Owner == Type && View->Suggestions.Num() >= 4)) return Finish();
			for (const TCHAR C : FString(TEXT("GetAm"))) Slate.ProcessKeyCharEvent(FCharacterEvent(C, FModifierKeysState(), 0, false));
			++Step;
			return false;
		}
		if (Step >= 6) return CheckEditing(Step, false) ? Finish() : false;
		if (View->bAssistQueued || View->Suggestions.Num() != 1) return false;
		if (Step == 3)
		{
			const auto Body = View->Code;
			if (!TestTrue(TEXT("Plain method and signature via the built-in provider"), !Body->HasLanguageCompletion() &&
				View->ShowAssistPanel() && View->Suggestions[0]->Symbol.Declaration == TEXT("int32 Credit(int32 Points)"))) return Finish();
			FString Folder;
			if (FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), Folder))
				TestTrue(TEXT("Built-in method screenshot"), ClingViewTest::Capture(View, Folder, TEXT("BuiltInBody.png")));
			FKeyEvent Tab(EKeys::Tab, FModifierKeysState(), 0, false, 0, 0);
			Slate.ProcessKeyDownEvent(Tab);
			Slate.ProcessKeyUpEvent(Tab);
			TestTrue(TEXT("Plain method and include in the draft"), Asset->Get()->MethodDraft.Contains(TEXT("#include \"ScoreLedger.h\"")) &&
				Asset->Get()->MethodDraft.Contains(TEXT("return Ledger.Credit()")) &&
				Body->GetCursorLocation() == FTextLocation(1, FString(TEXT("return Ledger.Credit(")).Len()));
			AddInfo(Body->GetProviderLabel().ToString() + TEXT(" - ") + Asset->Get()->MethodDraft);
			Step = 6;
			return false;
		}
		if (!TestTrue(TEXT("Only the built-in suggestion is visible"), !View->HasLanguageCompletion() &&
			View->ShowAssistPanel() && (!View->Code->GetHosted() ||
				!HasCompletionLabel(View->Code->GetHosted()->GetWidget(), TEXT("GetAmmo"))))) return Finish();
		FString Screens;
		if (FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), Screens))
			TestTrue(TEXT("Built-in completion screenshot"), ClingViewTest::Capture(View, Screens, TEXT("BuiltInOnly.png")));
		const FModifierKeysState Ctrl(false, false, true, false, false, false, false, false, false);
		for (const auto& Key : {EKeys::SpaceBar, EKeys::Tab})
		{
			FKeyEvent Event(Key, Key == EKeys::SpaceBar ? Ctrl : FModifierKeysState(), 0, false, 0, 0);
			Slate.ProcessKeyDownEvent(Event);
			Slate.ProcessKeyUpEvent(Event);
		}
		const FString Complete = TEXT("return Weapon->GetAmmo()");
		TestTrue(TEXT("Ctrl+Space, Tab updated actual widget and draft"), Input->GetText().ToString().Contains(Complete) &&
			Asset->Get()->MethodDraft.Contains(Complete));
		AddInfo(View->Code->GetProviderLabel().ToString() + TEXT(" - ") + Input->GetText().ToString());
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingTestFragmentIncludes")))
		{
			View->SwitchTo(SClingScriptViews::EView::Members);
			if (!TestTrue(TEXT("Built-in method body is open"), View->Code && View->Selected == TEXT("Count") &&
				View->Code->GetTextWidget() != Input)) return Finish();
			Slate.SetKeyboardFocus(View->Code->GetTextWidget(), EFocusCause::SetDirectly);
			const FString Last = TEXT("return Ledger.Cr");
			View->Code->SetText(FText::FromString(TEXT("FScoreLedger Ledger;\n") + Last));
			View->Code->GoTo(FTextLocation(1, Last.Len()));
			Slate.ProcessKeyCharEvent(FCharacterEvent('e', FModifierKeysState(), 0, false));
			++Step;
			return false;
		}
		return Finish();
	}));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptPeerTest, "UECling.ScriptBlueprint.CrossScript",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptPeerTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest to exercise two live Script Blueprints."));
		return true;
	}
	TStrongObjectPtr<UClingScriptBlueprint> Weapon(Create(true));
	TStrongObjectPtr<UClingScriptBlueprint> Player(Create(false));
	if (!Weapon || !Player) return false;
	FString Error;
	const FString WeaponSource = TEXT(
		"UCLASS()\nclass AScript : public AActor\n{\n\tGENERATED_BODY()\npublic:\n"
		"\tUPROPERTY(BlueprintReadOnly, EditAnywhere)\n\tint32 Power = 20;\n"
		"\tTOptional<int32> NativeDamage(const TOptional<int32>& Bonus, int32& Calls) const\n"
		"\t{\n\t\t++Calls;\n\t\treturn Power + Bonus.Get(0) + 100;\n\t}\n"
		"\tUFUNCTION(BlueprintCallable)\n\tint32 Damage(int32 Bonus) { return Power + Bonus; }\n"
		"\tUFUNCTION(BlueprintCallable)\n\tFString Describe(const FString& Prefix) { return Prefix + FString::FromInt(Power); }\n};\n");
	auto Build = [&](UClingScriptBlueprint& BP, const FString& Source)
	{
		FClingScriptDocument::SetDraft(BP, Source);
		if (ClingScriptMethodEditor::Build(BP, Error)) return true;
		AddError(Error);
		return false;
	};
	if (!Build(*Weapon, WeaponSource)) return false;
	const FProperty* Power = FindFProperty<FProperty>(Weapon->GeneratedClass, TEXT("Power"));
	if (!TestTrue(TEXT("The peer is read-only to graphs"), Power && Power->HasAllPropertyFlags(CPF_BlueprintVisible | CPF_BlueprintReadOnly)))
		return false;
	const FString Include = TEXT("ScriptBlueprint") + Weapon->GetOutermost()->GetName() + TEXT(".h");
	const FString HeaderPath = FPaths::ProjectSavedDir() / TEXT("UECling/EditorDocuments") / Include;
	FString Header;
	if (!TestTrue(TEXT("Mirrored public C++ header"), FFileHelper::LoadFileToString(Header, *HeaderPath) &&
		Header.Contains(TEXT("TObjectPtr<USceneComponent> DefaultSceneRoot;")) &&
		Header.Contains(TEXT("int32 Power;")) && Header.Contains(TEXT("FString Describe(const FString& Prefix)")) &&
		Header.Contains(TEXT("TOptional<int32> NativeDamage(")) && !Weapon->GeneratedClass->FindFunctionByName(TEXT("NativeDamage")))) return false;
	FClingScriptDocument Selection, Selected;
	if (!FClingScriptDocument::Parse(*Player, Player->MethodDocument, Selection, Error)) return false;
	FClingMethodSignature Added;
	Added.Name = TEXT("UseWeapon");
	Added.Type = TEXT("void");
	FClingMethodParameter Peer;
	Peer.Type = TEXT("A") + Weapon->GetName() + TEXT("*");
	Peer.ScriptPath = Weapon->GetPathName();
	Peer.Name = TEXT("Weapon");
	Added.Parameters.Add(Peer);
	const FString Written = Selection.WriteMethod(nullptr, Added);
	if (!TestTrue(TEXT("Selecting a script adds a real include to the draft"), Written.Contains(Include) &&
		FClingScriptDocument::Parse(*Player, Written, Selected, Error))) return false;
	TestEqual(TEXT("A second application does not duplicate imports"), Selected.WriteMethod(Selected.Find(Added.Name), Added), Written);
	const FString PlayerSource = FString::Printf(TEXT(
		"#include \"%s\"\n"
		"UCLASS()\nclass AScript : public AActor\n{\n\tGENERATED_BODY()\npublic:\n"
		"\tUFUNCTION(BlueprintCallable)\n"
		"\tint32 Attack(A%s* Weapon, int32 Bonus, FString& Label)\n"
		"\t{\n\t\tif (!Weapon) return -1;\n"
		"\t\tif (!Weapon->DefaultSceneRoot || Weapon->DefaultSceneRoot.Get() != Weapon->GetRootComponent()) return -2;\n"
		"\t\tWeapon->Power += 2;\n"
		"\t\tLabel = Weapon->Describe(TEXT(\"Damage \"));\n"
		"\t\treturn Weapon->Damage(Bonus);\n\t}\n"
		"\tUFUNCTION(BlueprintCallable)\n\tint32 AttackNative(A%s* Weapon)\n"
		"\t{\n\t\tint32 Calls = 0;\n\t\tauto Score = Weapon->NativeDamage(TOptional<int32>(5), Calls);\n"
		"\t\treturn Score.Get(-1) + Calls;\n\t}\n};\n"), *Include, *Weapon->GetName(), *Weapon->GetName());
	if (!Build(*Player, PlayerSource)) return false;
	AActor* Item = Spawn(*Weapon);
	AActor* Owner = Spawn(*Player);
	ON_SCOPE_EXIT
	{
		if (IsValid(Item)) Item->Destroy();
		if (IsValid(Owner)) Owner->Destroy();
	};
	if (!Item || !Owner) return false;
	FCall Attack(Owner, TEXT("Attack"));
	const FGuid Original = Player->MethodRevision;
	auto* Pin = FindFProperty<FObjectProperty>(Attack.Function, TEXT("Weapon"));
	if (!TestTrue(TEXT("Typed external object pin"), Pin && Pin->PropertyClass == Weapon->GeneratedClass)) return false;
	Attack.Ref<int32>(TEXT("Bonus")) = 3;
	Attack.Run();
	TestEqual(TEXT("Null script argument"), Attack.Ref<int32>(), -1);
	Attack.Ref<TObjectPtr<AActor>>(TEXT("Weapon")) = Item;
	Attack.Run();
	TestEqual(TEXT("C++ peer can write a BlueprintReadOnly property"), Attack.Ref<int32>(), 25);
	TestEqual(TEXT("Cross-script string return"), Attack.Ref<FString>(TEXT("Label")), FString(TEXT("Damage 22")));
	FCall Native(Owner, TEXT("AttackNative"));
	Native.Ref<TObjectPtr<AActor>>(TEXT("Weapon")) = Item;
	Native.Run();
	TestEqual(TEXT("C++ peer uses optional return and reference, no UFunction"), Native.Ref<int32>(), 128);
	const FString NewSource = WeaponSource.Replace(TEXT("return Power + Bonus;"), TEXT("return Power * Bonus;"))
		.Replace(TEXT(" + 100;"), TEXT(" + 200;"));
	if (!Build(*Weapon, NewSource)) return false;
	if (!TestTrue(TEXT("Existing caller and instance still live"), Player->MethodRevision == Original &&
		Owner->FindFunction(TEXT("Attack")) == Attack.Function && IsValid(Item))) return false;
	Attack.Run();
	TestEqual(TEXT("Only the callee was recompiled"), Attack.Ref<int32>(), 72);
	Native.Run();
	TestEqual(TEXT("Old native caller uses the new optional implementation"), Native.Ref<int32>(), 230);
	TestEqual(TEXT("Live data survives the body edit"), Attack.Ref<FString>(TEXT("Label")), FString(TEXT("Damage 24")));
	FClingScriptDocument::SetDraft(*Weapon, WeaponSource.Replace(TEXT("Power + Bonus"), TEXT("MissingTerm")));
	TestFalse(TEXT("Callee error"), ClingScriptMethodEditor::Build(*Weapon, Error));
	Attack.Run();
	TestEqual(TEXT("Callee retained after failure"), Attack.Ref<int32>(), 78);
	Native.Run();
	TestEqual(TEXT("Native peer also retains its implementation"), Native.Ref<int32>(), 232);
	UE_LOG(LogTemp, Display, TEXT("ClingCppPeer noUFunction=1 caller=unchanged optional=128,230,%d"), Native.Ref<int32>());
	UE_LOG(LogTemp, Display, TEXT("ClingPeer caller=unchanged values=25,72,%d"), Attack.Ref<int32>());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptSignatureEditTest, "UECling.ScriptBlueprint.EditSignature",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptSignatureEditTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest for graph edit tests."));
		return true;
	}
	TStrongObjectPtr<UClingScriptBlueprint> BP(Create());
	if (!BP) return false;
	FString Error;
	auto Build = [&](const FString& Source)
	{
		FClingScriptDocument::SetDraft(*BP, Source);
		if (ClingScriptMethodEditor::Build(*BP, Error)) return true;
		AddError(Error);
		return false;
	};
	const FString Head = TEXT("UCLASS()\nclass AScript : public AActor\n{\n\tGENERATED_BODY()\npublic:\n"
		"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tint64 Total = 9007199254740995;\n");
	if (!Build(Head + TEXT("};\n"))) return false;
	TestTrue(TEXT("Fields without methods"), BP->HasCompiledMethod() && BP->NewVariables.Num() == 1);
	const auto Id = BP->NewVariables[0].VarGuid;
	const FString Start = Head + TEXT("\tUFUNCTION(BlueprintCallable)\n");
	const FString V1 = Start + TEXT("\tvoid ResetTotal() { Total = 42; }\n};\n");
	if (!Build(V1)) return false;
	const FGuid Revision = BP->MethodRevision;
	UEdGraph* Graph = nullptr;
	for (UEdGraph* G : BP->FunctionGraphs)
		if (G && G->GetFName() == TEXT("ResetTotal")) Graph = G;
	if (!TestNotNull(TEXT("Created graph"), Graph)) return false;
	const auto GraphId = Graph->GraphGuid;
	const FString V2 = Start + TEXT("\tint64 ResetTotal(int64 Input) { Total += Input; return Total; }\n};\n");
	FClingScriptDocument::SetDraft(*BP, V2.Replace(TEXT("Total += Input;"), TEXT("Total += Bad;")));
	TestFalse(TEXT("Invalid body cannot change the graph"), ClingScriptMethodEditor::Build(*BP, Error));
	TestTrue(TEXT("Last good shape survives"), BP->MethodRevision == Revision &&
		BP->GeneratedClass->FindFunctionByName(TEXT("ResetTotal"))->NumParms == 0);
	if (!Build(V2)) return false;
	TestTrue(TEXT("Preserve graph and property identity"), Graph->GraphGuid == GraphId && BP->FunctionGraphs.Contains(Graph) &&
		BP->NewVariables[0].VarGuid == Id && BP->MethodRevision != Revision);
	AActor* Actor = Spawn(*BP);
	if (!Actor) return false;
	ON_SCOPE_EXIT { if (IsValid(Actor)) Actor->Destroy(); };
	FCall Call(Actor, TEXT("ResetTotal"));
	Call.Ref<int64>(TEXT("Input")) = 5;
	Call.Run();
	TestEqual(TEXT("New signature and exact integer default"), Call.Ref<int64>(), int64(9007199254741000LL));
	// A case-only edit in a string literal must get its own source revision.
	const FString Upper = V2.Replace(TEXT("return Total;"), TEXT("return Total + (TEXT(\"A\")[0] - 65);"));
	const FString Lower = Upper.Replace(TEXT("\"A\""), TEXT("\"a\""), ESearchCase::CaseSensitive);
	if (!Build(Upper)) return false;
	const FGuid UpperRevision = BP->MethodRevision;
	FClingScriptDocument::SetDraft(*BP, Upper);
	if (!Build(Lower)) return false;
	TestTrue(TEXT("Distinct case-only draft and accepted revision"), BP->MethodRevision != UpperRevision &&
		BP->MethodDocument.Equals(Lower, ESearchCase::CaseSensitive));
	Call.Run();
	TestEqual(TEXT("New literal reaches the original frame"), Call.Ref<int64>(), int64(9007199254741037LL));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptWideTest, "UECling.ScriptBlueprint.WideSignature",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptWideTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest for the large parameter frame test."));
		return true;
	}
	TStrongObjectPtr<UClingScriptBlueprint> Script(Create());
	if (!Script) return false;
	const FString Start = Script->MethodDocument.Replace(TEXT("};"), TEXT("\tUFUNCTION(BlueprintCallable)\n\tint64 SumAll("));
	FString Arguments, Sum;
	constexpr int32 Count = 40;
	for (int32 I = 1; I <= MAX_uint8; ++I)
	{
		const FString Name = FString::Printf(TEXT("Item%d"), I);
		Arguments += (I == 1 ? TEXT("int32 ") : TEXT(", int32 ")) + Name;
		Sum += (I == 1 ? TEXT("") : TEXT(" + ")) + Name;
		if (I == Count)
			FClingScriptDocument::SetDraft(*Script, Start + Arguments + TEXT(") { return ") + Sum + TEXT("; }\n};\n"));
	}
	FString Error;
	if (!ClingScriptMethodEditor::Build(*Script, Error)) { AddError(Error); return false; }
	AActor* Instance = Spawn(*Script);
	if (!Instance) return false;
	ON_SCOPE_EXIT { if (IsValid(Instance)) Instance->Destroy(); };
	FCall Call(Instance, TEXT("SumAll"));
	if (!TestTrue(TEXT("All inputs and a return slot"), Call.Function && Call.Function->NumParms == Count + 1)) return false;
	for (int32 I = 1; I <= Count; ++I)
		Call.Ref<int32>(*FString::Printf(TEXT("Item%d"), I)) = I;
	Call.Run();
	TestEqual(TEXT("Inputs beyond inline array capacity"), Call.Ref<int64>(), int64(820));
	const FGuid Revision = Script->MethodRevision;
	FClingScriptDocument::SetDraft(*Script, Start + Arguments + TEXT(") { return 0; }\n};\n"));
	TestFalse(TEXT("Reject 256 slots before creating a K2 graph"), ClingScriptMethodEditor::Build(*Script, Error));
	TestTrue(TEXT("Explicit engine limit, valid code preserved"), Error.Contains(TEXT("NumParms")) &&
		Script->MethodRevision == Revision && Script->HasCompiledMethod() && Script->bHasMethodDraft);
	Call.Run();
	UE_LOG(LogTemp, Display, TEXT("ClingWide inputs=%d overflow=blocked result=%lld"), Count, Call.Ref<int64>());
	return TestEqual(TEXT("Last valid frame is callable"), Call.Ref<int64>(), int64(820));
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptPinDefaultsTest, "UECling.ScriptBlueprint.PinDefaults",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptPinDefaultsTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest for the K2 default pin integration test."));
		return true;
	}
	TStrongObjectPtr<UClingScriptBlueprint> Script(Create());
	if (!Script) return false;
	// CreateCaller only wires Base. Every other argument must therefore survive
	// K2's default-value import as well as Clang's C++ default argument rules.
	const FString Source = Script->MethodDocument.Replace(TEXT("};"), TEXT(
		"\tUFUNCTION(BlueprintPure)\n"
		"\tdouble Scale(double Base, float Multiplier = 1.5f, FVector2D UV = FVector2D(3, 7),\n"
		"\t\tFColor Tint = FColor(241, 2, 41, 190), FText Prompt = FText::FromString(TEXT(\"选择\")),\n"
		"\t\tFName Slot = FName(TEXT(\"Team\")), FString Label = TEXT(\"Hero\"), bool Active = true,\n"
		"\t\tFRotator Rot = FRotator(10, 20, 30), UObject* Target = nullptr) const\n"
		"\t{\n\t\tif (UV.X != 3 || UV.Y != 7) return -1;\n"
		"\t\tif (Tint.R != 241 || Tint.B != 41 || Tint.A != 190) return -2;\n"
		"\t\tif (Prompt.ToString() != TEXT(\"选择\")) return -3;\n"
		"\t\tif (Slot != TEXT(\"Team\") || Label != TEXT(\"Hero\")) return -4;\n"
		"\t\tif (!Active || Rot.Pitch != 10 || Rot.Roll != 30 || Target) return -5;\n"
		"\t\treturn Base * Multiplier;\n\t}\n"
		"\tUFUNCTION(BlueprintCallable)\n\tdouble Native() { return Scale(10); }\n"
		"\tUFUNCTION(BlueprintCallable, meta=(WorldContext=\"WorldContext\", DefaultToSelf=\"Target\"))\n"
		"\tvoid WithContext(UObject* WorldContext, UObject* Target) { }\n};"));
	FClingScriptDocument::SetDraft(*Script, Source);
	FString Error;
	if (!ClingScriptMethodEditor::Build(*Script, Error)) { AddError(Error); return false; }
	const UFunction* WithContext = Script->GeneratedClass->FindFunctionByName(TEXT("WithContext"));
	if (!TestTrue(TEXT("Object pin and metadata may share the WorldContext name"), WithContext &&
		WithContext->GetMetaData(TEXT("WorldContext")) == TEXT("WorldContext") &&
		WithContext->GetMetaData(TEXT("DefaultToSelf")) == TEXT("Target"))) return false;
	TStrongObjectPtr<UBlueprint> CallerBP(CreateCaller(*Script, Error));
	if (!CallerBP) { AddError(TEXT("Pin defaults: ") + Error); return false; }
	AActor* Target = Spawn(*Script);
	AActor* Caller = Spawn(*CallerBP);
	ON_SCOPE_EXIT
	{
		if (IsValid(Target)) Target->Destroy();
		if (IsValid(Caller)) Caller->Destroy();
	};
	if (!Target || !Caller) return false;
	FCall Native(Target, TEXT("Native"));
	Native.Run();
	FCall K2(Caller, TEXT("ShowScore"));
	K2.Ref<TObjectPtr<AActor>>(TEXT("TargetActor")) = Target;
	K2.Ref<double>(TEXT("StartScore")) = 10;
	K2.Run();
	TestEqual(TEXT("Native C++ defaults"), Native.Ref<double>(), 15.0);
	TestEqual(TEXT("Unwired Blueprint defaults"), K2.Ref<double>(), Native.Ref<double>());
	UE_LOG(LogTemp, Display, TEXT("ClingPinDefaults native=%.1f blueprint=%.1f"), Native.Ref<double>(), K2.Ref<double>());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptParentTest, "UECling.ScriptBlueprint.ParentClass",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptParentTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest to check native parent classes."));
		return true;
	}
	TestFalse(TEXT("Interface parent excluded"), UClingScriptBlueprintFactory::IsSupportedParent(UInterface::StaticClass()));
	for (UClass* Class : {UObject::StaticClass(), UActorComponent::StaticClass()})
	{
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = Class;
		if (!TestTrue(*Class->GetName(), Factory->IsSupportedParent(Class))) return false;
		const FName Name(*(TEXT("BP_Logic_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12)));
		TStrongObjectPtr<UClingScriptBlueprint> Script(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
			UClingScriptBlueprint::StaticClass(), GetTransientPackage(), Name, RF_Transient | RF_Transactional, nullptr, GWarn)));
		if (!Script || !Script->GeneratedClass->IsChildOf(Class)) return false;
		const FString Head = TEXT("class U") + Script->GetName() + TEXT(" : public U") + Class->GetName();
		if (!TestTrue(TEXT("Native base in document"), Script->MethodDocument.Contains(Head))) return false;
		const FString Source = Script->MethodDocument.Replace(TEXT("};"), TEXT(
			"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tint32 Value = 2;\n"
			"\tUFUNCTION(BlueprintCallable)\n\tUObject* AddValue(int32 Amount, int32& Sum)\n"
			"\t{\n\t\tValue += Amount;\n\t\tSum = Value;\n\t\treturn Self;\n\t}\n};"));
		FClingScriptDocument::SetDraft(*Script, Source);
		FString Error;
		if (!ClingScriptMethodEditor::Build(*Script, Error)) { AddError(Error); return false; }
		TStrongObjectPtr<UObject> Object(NewObject<UObject>(GetTransientPackage(), Script->GeneratedClass, NAME_None, RF_Transient));
		if (!Object) return false;
		FCall Add(Object.Get(), TEXT("AddValue"));
		Add.Ref<int32>(TEXT("Amount")) = 5;
		Add.Run();
		TestEqual(TEXT("Instance property and out pin"), Add.Ref<int32>(TEXT("Sum")), 7);
		TestTrue(TEXT("Returns its own UObject"), Add.Ref<TObjectPtr<UObject>>() == Object.Get());
		TestTrue(TEXT("Inline Script Blueprints can derive from the published class"), Factory->IsSupportedParent(Script->GeneratedClass));
		TestFalse(TEXT("A skeleton is never a parent"), Factory->IsSupportedParent(Script->SkeletonGeneratedClass));
		UE_LOG(LogTemp, Display, TEXT("ClingParent %s result=%d"), *Class->GetName(), Add.Ref<int32>(TEXT("Sum")));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptOverrideTest, "UECling.ScriptBlueprint.Override",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptOverrideTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	FString Error;
	auto Build = [&](UClingScriptBlueprint& BP, const FString& Source)
	{
		FClingScriptDocument::SetDraft(BP, Source);
		if (FClingScriptDocument::Compile(BP, Error)) return true;
		AddError(Error);
		return false;
	};
	auto Derive = [](UClass* Parent, const TCHAR* Name)
	{
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = Parent;
		return Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), Name),
			RF_Transient | RF_Transactional, nullptr, GWarn));
	};
	TStrongObjectPtr<UClingScriptBlueprint> Base(Create(true)), Caller(Create());
	if (!Base || !Caller) return false;
	FAssetRegistryModule::AssetCreated(Base.Get());
	ON_SCOPE_EXIT
	{
		FAssetRegistryModule::AssetDeleted(Base.Get());
		Base->ClearFlags(RF_Public | RF_Standalone);
		Base->GetPackage()->SetDirtyFlag(false);
	};
	if (!Build(*Base, Base->MethodDocument.Replace(TEXT("};"), TEXT(
		"UPROPERTY(EditAnywhere, BlueprintReadWrite)\nint32 Visits = 0;\n"
		"UFUNCTION(BlueprintCallable)\nint32 Score(int32 Value = 3) { ++Visits; return Value + 1; }\n"
		"UFUNCTION(BlueprintCallable)\nint32 FromBase() { return Score(); }\n"
		"UFUNCTION(BlueprintCallable)\nvoid Label(UPARAM(ref) int32& Count, FString& Output) { ++Count; Output = TEXT(\"A\"); }\n"
		"UFUNCTION(BlueprintCallable)\nFString CallLabel() { int32 N = 2; FString Out; Label(N, Out); return Out + FString::FromInt(N); }\n"
		"UFUNCTION(BlueprintPure)\nint32 ReadVisits() const { return Visits; }\n};")))) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Child(Derive(Base->GeneratedClass, TEXT("BP_Scorer")));
	if (!Child) return false;
	FClingMethodInterface Interface;
	FClingScriptDocument Empty;
	if (!FClingScriptDocument::ParentInterface(Child->ParentClass, Interface, Error) ||
		!FClingScriptDocument::Parse(*Child, Child->MethodDocument, Empty, Error)) { AddError(Error); return false; }
	auto* Override = Interface.Methods.FindByPredicate([](const auto& M) { return M.Name == TEXT("Score"); });
	if (!TestNotNull(TEXT("Score in parent interface"), Override)) return false;
	Override->bOverride = true;
	const FString Draft = Empty.WriteMethod(nullptr, *Override);
	if (!TestTrue(TEXT("Override menu uses inherited defaults and explicit Super"),
		Draft.Contains(TEXT("int32 Score(int32 Value) override")) && Draft.Contains(TEXT("return Super::Score(Value);")))) return false;
	const FString Text = Draft.Replace(TEXT("Super::Score(Value);"), TEXT("Super::Score(Value) + 10;")).Replace(TEXT("};"), TEXT(
		"void Label(UPARAM(ref) int32& Count, FString& Output) override { Super::Label(Count, Output); Output += TEXT(\"B\"); }\n"
		"int32 ReadVisits() const override { return Super::ReadVisits() + 100; }\n};"));
	if (!Build(*Child, Text)) return false;
	UFunction* ParentFn = Base->GeneratedClass->FindFunctionByName(TEXT("Score"));
	UFunction* ChildFn = Child->GeneratedClass->FindFunctionByName(TEXT("Score"));
	if (!TestTrue(TEXT("Separate K2 override with a parent"), ChildFn && ParentFn &&
		ChildFn->GetSuperFunction() == ParentFn && ChildFn->GetOuterUClass() == Child->GeneratedClass)) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Leaf(Derive(Child->GeneratedClass, TEXT("BP_ScoreLeaf")));
	if (!Leaf || !Build(*Leaf, Leaf->MethodDocument.Replace(TEXT("};"), TEXT(
		"UFUNCTION(BlueprintCallable)\nint32 FromLeaf() { return Score(); }\n};")))) return false;
	const FString Import = TEXT("#include \"ScriptBlueprint") + Base->GetPackage()->GetName() + TEXT(".h\"\n");
	const FString Third = TEXT("UFUNCTION(BlueprintCallable)\nint32 ThroughBase(A") + Base->GetName() +
		TEXT("* Target) { return Target->Score(3); }\n};");
	if (!Build(*Caller, Import + Caller->MethodDocument.Replace(TEXT("};"), *Third))) return false;
	AActor* Receiver = Spawn(*Leaf);
	AActor* ThirdParty = Spawn(*Caller);
	ON_SCOPE_EXIT
	{
		if (IsValid(Receiver)) Receiver->Destroy();
		if (IsValid(ThirdParty)) ThirdParty->Destroy();
	};
	if (!Receiver || !ThirdParty) return false;
	auto Call = [&](const TCHAR* Name, int32 Expected, bool bExternal = false)
	{
		FCall Frame(bExternal ? ThirdParty : Receiver, Name);
		if (!TestNotNull(Name, Frame.Function)) return false;
		if (bExternal) Frame.Ref<TObjectPtr<AActor>>(TEXT("Target")) = Receiver;
		if (Frame.Function == ChildFn) Frame.Ref<int32>(TEXT("Value")) = 3;
		Frame.Run();
		return TestEqual(Name, Frame.Ref<int32>(), Expected);
	};
	if (!Call(TEXT("Score"), 14) || !Call(TEXT("FromBase"), 14) || !Call(TEXT("FromLeaf"), 14) ||
		!Call(TEXT("ThroughBase"), 14, true) || !Call(TEXT("ReadVisits"), 104)) return false;
	{
		FCall Label(Receiver, TEXT("CallLabel"));
		if (!TestNotNull(TEXT("CallLabel"), Label.Function)) return false;
		Label.Run();
		if (!TestEqual(TEXT("In/out parameter and non-trivial output survive nested dispatch"),
			Label.Ref<FString>(), FString(TEXT("AB3")))) return false;
	}
	const FGuid Revision = Caller->MethodRevision;
	if (!Build(*Child, Text.Replace(TEXT("Super::Score(Value) + 10"), TEXT("Value + 20"))) ||
		!Call(TEXT("ThroughBase"), 23, true) || !Call(TEXT("ReadVisits"), 104) ||
		!TestTrue(TEXT("No caller rebuild"), Revision == Caller->MethodRevision)) return false;
	for (const FString& Invalid : {Text.Replace(TEXT("int32 Value"), TEXT("float Value")),
		Text.Replace(TEXT(") override"), TEXT(")")), Text.Replace(TEXT("Score("), TEXT("Missing("))})
	{
		FClingScriptDocument::SetDraft(*Child, Invalid);
		if (!TestTrue(TEXT("Invalid override preserves the published method"),
			!FClingScriptDocument::Compile(*Child, Error) && !Error.IsEmpty() && Call(TEXT("ThroughBase"), 23, true))) return false;
		FClingScriptDocument::DiscardDraft(*Child);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptDerivedTest, "UECling.ScriptBlueprint.ScriptParent",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptDerivedTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	FString Error;
	auto Build = [&](UClingScriptBlueprint& BP, const FString& Source)
	{
		FClingScriptDocument::SetDraft(BP, Source);
		if (FClingScriptDocument::Compile(BP, Error)) return true;
		AddError(Error);
		return false;
	};
	auto Derive = [](UClass* Parent, const TCHAR* Name)
	{
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = Parent;
		return Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), Name),
			RF_Transient | RF_Transactional, nullptr, GWarn));
	};
	TStrongObjectPtr<UClingScriptBlueprint> Base(Derive(AActor::StaticClass(), TEXT("BP_ClingBase")));
	if (!Base) return false;
	const FString ParentText = Base->MethodDocument.Replace(TEXT("UCLASS()"), TEXT("UCLASS(Abstract, Blueprintable)"))
		.Replace(TEXT("};"), TEXT(
			"UPROPERTY(EditAnywhere, BlueprintReadWrite)\nint32 Armor = 10;\n"
			"UFUNCTION(BlueprintCallable)\nint32 AddArmor(int32 Amount) { Armor += Amount; return Armor; }\n"
			"UFUNCTION(BlueprintPure)\nint32 ReadArmor() const { return Armor; }\n};"));
	if (!Build(*Base, ParentText)) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Child(Derive(Base->GeneratedClass, TEXT("BP_ClingChild")));
	if (!TestTrue(TEXT("Use the asset name as the C++ base"), Child &&
		Child->MethodDocument.Contains(TEXT("class A") + Child->GetName() + TEXT(" : public A") + Base->GetName() + TEXT("\n")))) return false;
	const FString ChildText = Child->MethodDocument.Replace(TEXT("};"), TEXT(
		"UPROPERTY(EditAnywhere, BlueprintReadWrite)\nint32 Boost = 2;\n"
		"UFUNCTION(BlueprintCallable)\nint32 Strike(int32 Amount) { Armor += Boost; int32 Total = Super::AddArmor(Amount); return Total + ReadArmor(); }\n"
		"UFUNCTION(BlueprintPure)\nint32 ReportArmor() const { return Super::ReadArmor() + Armor; }\n};"));
	if (!Build(*Child, ChildText)) return false;
	auto* Armor = FindFProperty<FIntProperty>(Child->GeneratedClass, TEXT("Armor"));
	if (!TestTrue(TEXT("Single inherited property, no duplicate or baked offset"),
		Armor && Armor->GetOwnerClass() == Base->GeneratedClass && Child->NewVariables.Num() == 1 &&
		Child->GeneratedClass->GetSuperClass() == Base->GeneratedClass &&
		!Child->GeneratedClass->HasAnyClassFlags(CLASS_Abstract) && FClingActorScriptEditor::Supports(*Child))) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Empty(Derive(Child->GeneratedClass, TEXT("BP_ClingEmpty")));
	if (!TestTrue(TEXT("Intermediate has no code of its own"), Empty && !Empty->HasCompiledMethod())) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Leaf(Derive(Empty->GeneratedClass, TEXT("BP_ClingLeaf")));
	if (!Leaf || !Build(*Leaf, Leaf->MethodDocument.Replace(TEXT("};"), TEXT(
		"UFUNCTION(BlueprintCallable)\nint32 Nested(int32 Amount) { int32 Total = Strike(Amount); return Total + Armor; }\n};")))) return false;
	FClingScriptDocument Doc;
	if (!FClingScriptDocument::Parse(*Leaf, Leaf->MethodDocument, Doc, Error)) { AddError(Error); return false; }
	FClingScriptCatalog Catalog;
	Catalog.Refresh(*Leaf);
	auto Suggests = [&](const TCHAR* At, const TCHAR* Expected)
	{
		const auto List = Catalog.Suggest(At, Doc.Text, Doc, false, TEXT(""));
		return List.FilterByPredicate([&](const auto& Item)
		{
			return Item->Insert == Expected && Item->Symbol.Header.IsEmpty();
		}).Num() == 1;
	};
	TestTrue(TEXT("Complete inherited field once without an include"), Suggests(TEXT("this->Arm"), TEXT("Armor")));
	TestTrue(TEXT("Complete a grandparent call"), Suggests(TEXT("Super::AddAr"), TEXT("AddArmor()")));
	TestTrue(TEXT("Complete unqualified parent method"), Suggests(TEXT("Stri"), TEXT("Strike()")));
	TestFalse(TEXT("Super excludes child methods"), Suggests(TEXT("Super::Nes"), TEXT("Nested()")));
	if (!TestFalse(TEXT("Reject self parenting"), FClingScriptDocument::Reparent(*Base, Base->GeneratedClass, Error)) ||
		!TestFalse(TEXT("Reject descendant parenting"), FClingScriptDocument::Reparent(*Base, Leaf->GeneratedClass, Error))) return false;
	AActor* Receiver = Spawn(*Leaf);
	if (!TestNotNull(TEXT("Concrete script leaf"), Receiver)) return false;
	ON_SCOPE_EXIT { if (IsValid(Receiver)) Receiver->Destroy(); };
	auto Call = [&](const TCHAR* Name, int32 Expected, int32 Amount = -1)
	{
		FCall Entry(Receiver, Name);
		if (!TestNotNull(Name, Entry.Function)) return false;
		if (Amount >= 0) Entry.Ref<int32>(TEXT("Amount")) = Amount;
		Entry.Run();
		return TestEqual(Name, Entry.Ref<int32>(), Expected);
	};
	if (!Call(TEXT("ReadArmor"), 10) || !Call(TEXT("Nested"), 45, 3) || !Call(TEXT("ReportArmor"), 30)) return false;
	const FGuid ChildRevision = Child->MethodRevision, LeafRevision = Leaf->MethodRevision;
	// Parent body edits must reach both existing call sites through live bindings.
	if (!Build(*Base, ParentText.Replace(TEXT("Armor += Amount;"), TEXT("Armor += 2 * Amount;"))) ||
		!Call(TEXT("Nested"), 63, 2) || !Call(TEXT("AddArmor"), 23, 1) ||
		!TestTrue(TEXT("Same leaf, no child recompile"), Receiver->GetClass() == Leaf->GeneratedClass &&
			ChildRevision == Child->MethodRevision && LeafRevision == Leaf->MethodRevision)) return false;
	FClingScriptDocument::SetDraft(*Child, ChildText.Replace(TEXT("return Super::ReadArmor() + Armor;"), TEXT("return ++Armor;")));
	if (!TestTrue(TEXT("Const child cannot write the inherited field"),
		!FClingScriptDocument::Compile(*Child, Error) && !Error.IsEmpty() && Call(TEXT("ReportArmor"), 46))) return false;
	FClingScriptDocument::DiscardDraft(*Child);
	if (!TestTrue(TEXT("Cannot reparent away from required members"),
		!FClingScriptDocument::Reparent(*Child, AActor::StaticClass(), Error) && Child->ParentClass == Base->GeneratedClass &&
		Child->MethodDocument == ChildText && Call(TEXT("ReportArmor"), 46))) return false;
	FClingScriptDocument::SetDraft(*Base, Base->MethodDocument.Replace(TEXT("};"), TEXT(
		"UPROPERTY(EditAnywhere, BlueprintReadWrite)\nint32 Boost = 100;\n};")));
	if (!TestTrue(TEXT("Conflicting parent addition leaves the child intact"),
		!FClingScriptDocument::Compile(*Base, Error) && Error.Contains(Child->GetName()) && Error.Contains(TEXT("Boost")) &&
		Child->NewVariables.Num() == 1 && Child->NewVariables[0].VarName == TEXT("Boost") &&
		Child->MethodDocument == ChildText && Call(TEXT("ReportArmor"), 46))) return false;
	FClingScriptDocument::DiscardDraft(*Base);
	// Update only inherited defaults. Never rewrite the state of a running
	// instance, or propagate through a branch with a child-specific default.
	auto Default = [&](const UClingScriptBlueprint& BP)
	{
		return Armor->GetPropertyValue_InContainer(BP.GeneratedClass->GetDefaultObject());
	};
	if (!Build(*Base, Base->MethodDocument.Replace(TEXT("Armor = 10;"), TEXT("Armor = 12;"))) ||
		!TestTrue(TEXT("Descendant defaults follow the base"), Default(*Child) == 12 && Default(*Leaf) == 12) ||
		!Call(TEXT("ReportArmor"), 46)) return false;
	Armor->SetPropertyValue_InContainer(Child->GeneratedClass->GetDefaultObject(), 41);
	if (!Build(*Base, Base->MethodDocument.Replace(TEXT("Armor = 12;"), TEXT("Armor = 18;"))) ||
		!TestTrue(TEXT("An overridden branch keeps both defaults"), Default(*Base) == 18 && Default(*Child) == 41 && Default(*Leaf) == 12) ||
		!Call(TEXT("ReportArmor"), 46)) return false;
	UE_LOG(LogTemp, Display, TEXT("ClingScriptParent leaf=%s nested=45 updated=63 armor=23"), *Leaf->GetName());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptParentLoadTest, "UECling.ScriptBlueprint.ScriptParentLoad",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptParentLoadTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	FString Root, Error;
	const bool bReload = FParse::Value(FCommandLine::Get(), TEXT("ClingDerivedReload="), Root);
	if (!bReload && !FParse::Value(FCommandLine::Get(), TEXT("ClingDerivedSave="), Root))
	{
		AddInfo(TEXT("Use -ClingDerivedSave=/Game/ClingDerived_<id> and -ClingDerivedReload=<same root> in separate Editors."));
		return true;
	}
	if (!Root.StartsWith(TEXT("/Game/ClingDerived_")) || !FPackageName::IsValidLongPackageName(Root)) return false;
	auto Get = [&](const FString& Name) -> UClingScriptBlueprint*
	{
		const FString Package = Root / Name;
		if (bReload) return LoadObject<UClingScriptBlueprint>(nullptr, *(Package + TEXT(".") + Name));
		if (FPackageName::DoesPackageExist(Package) || FindPackage(nullptr, *Package)) return nullptr;
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = UObject::StaticClass();
		auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			CreatePackage(*Package), FName(*Name), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn));
		if (BP) FAssetRegistryModule::AssetCreated(BP);
		return BP;
	};
	auto Build = [&](UClingScriptBlueprint& BP, const FString& Text)
	{
		FClingScriptDocument::SetDraft(BP, Text);
		if (FClingScriptDocument::Compile(BP, Error)) return true;
		AddError(Error);
		return false;
	};
	if (bReload)
	{
		IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
		Registry.WaitForCompletion();
		const FAssetData Data = Registry.GetAssetByObjectPath(FSoftObjectPath(Root / TEXT("BP_Base.BP_Base")), true);
		FString Generated;
		if (!TestTrue(TEXT("Saved parent is available to Class Viewer before load"),
			Data.IsValid() && UClingScriptBlueprintFactory::IsScriptParentAsset(Data) &&
			Data.GetTagValue(FBlueprintTags::GeneratedClassPath, Generated) &&
			FPackageName::ExportTextPathToObjectPath(Generated) == (Root / TEXT("BP_Base.BP_Base_C")))) return false;
		UE_LOG(LogTemp, Display, TEXT("ClingParentRegistry class=%s loaded=%d"), *Generated, Data.IsAssetLoaded());
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingDerivedConflict")))
		{
			const FAssetData Other = Registry.GetAssetByObjectPath(FSoftObjectPath(Root / TEXT("BP_Derived.BP_Derived")), true);
			TStrongObjectPtr<UClingScriptBlueprint> Owner(Get(TEXT("BP_Base")));
			if (!TestTrue(TEXT("Start without a loaded child"), Owner && Other.IsValid() && !Other.IsAssetLoaded())) return false;
			const FString Draft = Owner->MethodDraft;
			FClingScriptDocument::SetDraft(*Owner, Owner->MethodDocument.Replace(TEXT("};"), TEXT(
				"UPROPERTY(EditAnywhere, BlueprintReadWrite)\nint32 RunDerived = 42;\n};")));
			const bool bRejected = !FClingScriptDocument::Compile(*Owner, Error) && Error.Contains(TEXT("BP_Derived")) &&
				Error.Contains(TEXT("RunDerived")) && !Other.IsAssetLoaded();
			FClingScriptDocument::SetDraft(*Owner, Draft);
			if (!TestTrue(TEXT("Block name collision without loading the child. ") + Error, bRejected)) return false;
			UE_LOG(LogTemp, Display, TEXT("ClingParentConflict childLoaded=0 %s"), *Error);
		}
	}
	TStrongObjectPtr<UClingScriptBlueprint> Child(Get(TEXT("BP_Derived")));
	if (!TestNotNull(TEXT("Open child first"), Child.Get())) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Base(bReload ?
		UClingScriptBlueprintFactory::InlineParent(Child->ParentClass) : Get(TEXT("BP_Base")));
	if (!TestNotNull(TEXT("Base resolved through actual child class"), Base.Get())) return false;
	auto Check = [&](int32 Expected)
	{
		TStrongObjectPtr<UObject> Object(NewObject<UObject>(GetTransientPackage(), Child->GeneratedClass, NAME_None, RF_Transient));
		if (Expected == 20)
		{
			const auto* Extra = FindFProperty<FIntProperty>(Base->GeneratedClass, TEXT("Extra"));
			if (!TestNotNull(TEXT("Parent has added Extra"), Extra)) return false;
			const int32 BaseDefault = Extra->GetPropertyValue_InContainer(Base->GeneratedClass->GetDefaultObject());
			const int32 ChildDefault = Extra->GetPropertyValue_InContainer(Child->GeneratedClass->GetDefaultObject());
			const int32 Instance = Extra->GetPropertyValue_InContainer(Object.Get());
			TStrongObjectPtr<UObject> Plain(NewObject<UObject>(GetTransientPackage(), Base->GeneratedClass, NAME_None, RF_Transient));
			FCall Gain(Plain.Get(), TEXT("Gain"));
			if (!TestNotNull(TEXT("Base gain"), Gain.Function)) return false;
			Gain.Ref<int32>(TEXT("Amount")) = 3;
			Gain.Run();
			UE_LOG(LogTemp, Display, TEXT("ClingDerivedDefaults base=%d derived=%d instance=%d baseGain=%d"),
				BaseDefault, ChildDefault, Instance, Gain.Ref<int32>());
			TestEqual(TEXT("Parent default"), BaseDefault, 9);
			TestEqual(TEXT("Inherited default"), ChildDefault, 9);
			TestEqual(TEXT("New instance default"), Instance, 9);
			TestEqual(TEXT("Published parent implementation"), Gain.Ref<int32>(), 16);
		}
		FCall Entry(Object.Get(), TEXT("RunDerived"));
		if (!TestNotNull(TEXT("Callable derived method"), Entry.Function)) return false;
		Entry.Run();
		return TestEqual(TEXT("UObject uses current parent"), Entry.Ref<int32>(), Expected);
	};
	if (!bReload)
	{
		const FString Parent = Base->MethodDocument.Replace(TEXT("};"), TEXT(
			"UPROPERTY(EditAnywhere, BlueprintReadWrite)\nint32 Stamina = 4;\n"
			"UFUNCTION(BlueprintCallable)\nint32 Gain(int32 Amount) { return Stamina + Amount; }\n};"));
		if (!Build(*Base, Parent) || !Build(*Child, Child->MethodDocument.Replace(TEXT("};"), TEXT(
			"UFUNCTION(BlueprintCallable)\nint32 RunDerived() { return 7; }\n};")))) return false;
		if (!FClingScriptDocument::Reparent(*Child, Base->GeneratedClass, Error)) { AddError(Error); return false; }
		if (!TestTrue(TEXT("Rewrite base token and preserve method"), Child->MethodDocument.Contains(TEXT("public UBP_Base\n")) &&
			Child->GeneratedClass->GetSuperClass() == Base->GeneratedClass && Check(7))) return false;
		if (!Build(*Child, Child->MethodDocument.Replace(TEXT("return 7;"), TEXT("return Super::Gain(3) + Stamina;"))) ||
			!Check(11)) return false;
		// A new field changes the parent's call frame even though the child's
		// compiled view of the inherited API is still the previous one.
		if (!Build(*Base, Parent.Replace(TEXT("UFUNCTION("), TEXT("UPROPERTY(EditAnywhere, BlueprintReadWrite)\nint32 Extra = 9;\nUFUNCTION("))
			.Replace(TEXT("Stamina + Amount"), TEXT("Stamina + Amount + Extra")))) return false;
		if (!Check(20)) return false;
		// A non-relative importing only the child must bind both local and
		// inherited methods to their actual owners on that same instance.
		TStrongObjectPtr<UClingScriptBlueprint> Client(Get(TEXT("BP_Client")));
		if (!Client || !Build(*Client, TEXT("#include \"ScriptBlueprint") + Root + TEXT("/BP_Derived.h\"\n") +
			Client->MethodDocument.Replace(TEXT("};"), TEXT(
			"UFUNCTION(BlueprintCallable)\nint32 UseDerived(UBP_Derived* Target) { "
			"return Target->RunDerived() + Target->Gain(3) + Target->Extra; }\n};")))) return false;
		TStrongObjectPtr<UObject> Reader(NewObject<UObject>(GetTransientPackage(), Client->GeneratedClass, NAME_None, RF_Transient));
		TStrongObjectPtr<UObject> Target(NewObject<UObject>(GetTransientPackage(), Child->GeneratedClass, NAME_None, RF_Transient));
		FCall Use(Reader.Get(), TEXT("UseDerived"));
		if (!TestNotNull(TEXT("Cross-script entry"), Use.Function)) return false;
		Use.Ref<TObjectPtr<UObject>>(TEXT("Target")) = Target.Get();
		Use.Run();
		if (!TestEqual(TEXT("Cross-script child, parent and field"), Use.Ref<int32>(), 45)) return false;
		UE_LOG(LogTemp, Display, TEXT("ClingDerivedClient value=%d"), Use.Ref<int32>());
		FClingScriptDocument::SetDraft(*Base, Base->MethodDocument.Replace(TEXT("return Stamina"), TEXT("return UnfinishedDraft")));
		auto Save = [](UClingScriptBlueprint& BP)
		{
			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Public | RF_Standalone;
			const FString File = FPackageName::LongPackageNameToFilename(BP.GetOutermost()->GetName(), FPackageName::GetAssetPackageExtension());
			return !FPaths::FileExists(File) && UPackage::SavePackage(BP.GetOutermost(), &BP, *File, Args);
		};
		if (!TestTrue(TEXT("Save derived fixtures"), Save(*Base) && Save(*Child))) return false;
	}
	else
	{
		if (!FClingScriptDocument::RestoreAccepted(*Child, Error)) { AddError(TEXT("Restore child. ") + Error); return false; }
		if (!TestTrue(TEXT("Only accepted parent code is loaded"), Base->HasCompiledMethod() && Base->bHasMethodDraft &&
			Base->MethodDraft.Contains(TEXT("UnfinishedDraft")) && Child->GeneratedClass->GetSuperClass() == Base->GeneratedClass) ||
			!Check(20)) return false;
	}
	auto* Context = NewObject<UContentBrowserAssetContextMenuContext>();
	Context->SelectedAssets.Add(FAssetData(Base.Get()));
	Context->CommonClass = UClingScriptBlueprint::StaticClass();
	Context->bCanBeModified = true;
	Context->bCanView = true;
	FToolMenuContext Selection;
	Selection.AddObject(Context);
	UToolMenu* Menu = UToolMenus::Get()->GenerateMenu(TEXT("ContentBrowser.AssetContextMenu.ClingScriptBlueprint"), Selection);
	const auto* Actions = Menu ? Menu->FindSection(TEXT("GetAssetActions")) : nullptr;
	TestTrue(TEXT("Content Browser offers a script child for a single script parent"),
		Actions && Actions->FindEntry(TEXT("UEClingCreateChildScriptBlueprint")));
	auto View = SNew(SClingScriptViews, Child.Get());
	FString Before, After;
	View->BuildContext(Before, After);
	const FString Include = TEXT("ScriptBlueprint") + Root + TEXT("/BP_Base.h");
	FString Header;
	TestTrue(TEXT("Hosted editor sees the updated base and Super outside the user's document"),
		Before.Contains(Include) && Before.Contains(TEXT("using Super = UBP_Base;")) && !Child->MethodDocument.Contains(Include) &&
		FFileHelper::LoadFileToString(Header, *(FPaths::ProjectSavedDir() / TEXT("UECling/EditorDocuments") / Include)) &&
		Header.Contains(TEXT("class UBP_Base : public UObject {")) && Header.Contains(TEXT("static UClass* StaticClass();")) && Header.Contains(TEXT("int32 Extra;")) && Header.Contains(TEXT("int32 Gain(")));
	UE_LOG(LogTemp, Display, TEXT("ClingScriptParentPersistence reload=%d root=%s result=20"), bReload, *Root);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingSlotDispatchTest, "UECling.ScriptBlueprint.SlotDispatch",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingSlotDispatchTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	IConsoleVariable* Switch = IConsoleManager::Get().FindConsoleVariable(TEXT("UECling.SBP.UseSlots"));
	if (!TestNotNull(TEXT("Dispatch switch"), Switch)) return false;
	const int32 Saved = Switch->GetInt();
	TStrongObjectPtr<UClingScriptBlueprint> Base(Create(true));
	if (!Base) return false;
	FAssetRegistryModule::AssetCreated(Base.Get());
	ON_SCOPE_EXIT
	{
		UClingScriptBlueprint::SetSlotCounters(nullptr);
		Switch->Set(Saved, ECVF_SetByCode);
		FAssetRegistryModule::AssetDeleted(Base.Get());
		Base->ClearFlags(RF_Public | RF_Standalone);
		Base->GetPackage()->SetDirtyFlag(false);
	};
	FString Error;
	auto Build = [&](UClingScriptBlueprint& BP, const FString& Source)
	{
		FClingScriptDocument::SetDraft(BP, Source);
		if (FClingScriptDocument::Compile(BP, Error)) return true;
		AddError(Error);
		return false;
	};
	const FString BaseText = Base->MethodDocument.Replace(TEXT("};"), TEXT(
		"UFUNCTION(BlueprintCallable)\nint32 Score(int32 Value) { return Value + 1; }\n"
		"UFUNCTION(BlueprintCallable)\nint32 FromBase(int32 Value) { return Score(Value); }\n};"));
	if (!Build(*Base, BaseText)) return false;
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = Base->GeneratedClass;
	TStrongObjectPtr<UClingScriptBlueprint> Child(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), GetTransientPackage(),
		MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), TEXT("BP_SlotChild")),
		RF_Transient | RF_Transactional, nullptr, GWarn)));
	if (!Child) return false;
	const FString ChildTemplate = Child->MethodDocument;
	const FString Decoy = TEXT("UFUNCTION(BlueprintCallable)\nint32 Decoy(int32 Value) { return Value + 700; }\n");
	const FString OverrideText = TEXT("int32 Score(int32 Value) override { return Super::Score(Value) + 10; }\n");
	const FString ChildText = ChildTemplate.Replace(TEXT("};"), *(Decoy + OverrideText + TEXT("};")));
	if (!Build(*Child, ChildText)) return false;
	// A different SBP calls through the public interface of the parent. Its
	// interface ordinal is deliberately unrelated to the child's Entry index.
	TStrongObjectPtr<UClingScriptBlueprint> Peer(Create(false));
	if (!Peer) return false;
	const FString Include = TEXT("ScriptBlueprint") + Base->GetOutermost()->GetName() + TEXT(".h");
	const FString PeerSource = FString::Printf(TEXT(
		"#include \"%s\"\nUCLASS()\nclass AScript : public AActor\n{\n\tGENERATED_BODY()\npublic:\n"
		"\tUFUNCTION(BlueprintCallable)\n\tint32 ReadScore(A%s* Other) { return Other ? Other->Score(3) : -1; }\n"
		"\tUFUNCTION(BlueprintCallable)\n\tint32 Alternate(A%s* First, A%s* Second) {\n"
		"\t\tint32 A = First->Score(3);\n\t\tint32 B = Second->Score(3);\n"
		"\t\treturn A*10000 + B*100 + First->Score(3);\n\t}\n};\n"),
		*Include, *Base->GetName(), *Base->GetName(), *Base->GetName());
	if (!Build(*Peer, PeerSource)) return false;
	const FGuid PeerRevision = Peer->MethodRevision;
	TWeakObjectPtr<AActor> Reader = Spawn(*Peer);
	ON_SCOPE_EXIT { if (Reader.IsValid()) Reader->Destroy(); };
	auto ReadScore = [&](const TCHAR* Label, TWeakObjectPtr<AActor> Target, int32 Expected, bool bSlot)
	{
		if (!Reader.IsValid() || !Target.IsValid() || PeerRevision != Peer->MethodRevision) return false;
		FCall Read(Reader.Get(), TEXT("ReadScore"));
		if (!TestNotNull(Label, Read.Function)) return false;
		Read.Ref<TObjectPtr<AActor>>(TEXT("Other")) = Target.Get();
		FClingSlotCounters C;
		UClingScriptBlueprint::SetSlotCounters(&C);
		Read.Run();
		UClingScriptBlueprint::SetSlotCounters(nullptr);
		const int32 Value = Read.Ref<int32>();
		UE_LOG(LogTemp, Display, TEXT("SLOT_PEER %s value=%d direct=%d events=%d"), Label, Value, C.PeerSlots, C.PublicEvents);
		return TestTrue(Label, Value == Expected && C.PeerSlots == (bSlot ? 1 : 0) && C.PublicEvents == (bSlot ? 0 : 1));
	};
	TWeakObjectPtr<AActor> Plain = Spawn(*Base);
	TWeakObjectPtr<AActor> Receiver = Spawn(*Child);
	auto Alternate = [&](TWeakObjectPtr<AActor> Other, int32 Expected, int32 Slots)
	{
		if (!Reader.IsValid() || !Receiver.IsValid() || !Other.IsValid() || PeerRevision != Peer->MethodRevision) return false;
		FCall Read(Reader.Get(), TEXT("Alternate"));
		if (!Read.Function) return false;
		Read.Ref<TObjectPtr<AActor>>(TEXT("First")) = Receiver.Get();
		Read.Ref<TObjectPtr<AActor>>(TEXT("Second")) = Other.Get();
		FClingSlotCounters C;
		UClingScriptBlueprint::SetSlotCounters(&C);
		Read.Run();
		UClingScriptBlueprint::SetSlotCounters(nullptr);
		return TestTrue(TEXT("One caller alternates receivers without pinning an implementation"),
			Read.Ref<int32>() == Expected && C.PeerSlots == Slots && C.PublicEvents == 3 - Slots);
	};
	// Never dereference the old address. Kismet can replace the actor on a
	// graph reorder, even though the fields have the same layout.
	UObject* ReceiverKey = Receiver.Get();
	int32 Replacements = 0;
	const FDelegateHandle Handle = FCoreUObjectDelegates::OnObjectsReinstanced.AddLambda(
		[&](const FCoreUObjectDelegates::FReplacementObjectMap& Objects)
		{
			if (UObject* Next = Objects.FindRef(ReceiverKey))
			{
				ReceiverKey = Next;
				Receiver = Cast<AActor>(Next);
				++Replacements;
			}
		});
	ON_SCOPE_EXIT
	{
		FCoreUObjectDelegates::OnObjectsReinstanced.Remove(Handle);
		if (Plain.IsValid()) Plain->Destroy();
		if (Receiver.IsValid()) Receiver->Destroy();
	};
	if (!Plain.IsValid() || !Receiver.IsValid()) return false;
	auto Check = [&](const TCHAR* Label, TWeakObjectPtr<AActor> Weak, int32 Use, bool bExternal, int32 Expected,
		int32 Frames, int32 Events, int32 Native, int32 Hits, int32 SuperCalls, bool bHot = false)
	{
		Switch->Set(Use, ECVF_SetByCode);
		AActor* Object = Weak.Get();
		if (!TestTrue(Label, IsValid(Object))) return false;
		FClingSlotCounters C;
		int32 Value = -1;
		bool bSuccess = true;
		if (bExternal)
		{
			FCall From(Object, TEXT("FromBase"));
			if (!TestNotNull(Label, From.Function)) return false;
			From.Ref<int32>(TEXT("Value")) = 3;
			UClingScriptBlueprint::SetSlotCounters(&C);
			From.Run();
			Value = From.Ref<int32>();
		}
		else
		{
			UClingScriptBlueprint::SetSlotCounters(&C);
			bSuccess = Base->InvokeNamedMethod(Object, TEXT("FromBase"), 3, Value);
		}
		UClingScriptBlueprint::SetSlotCounters(nullptr);
		UE_LOG(LogTemp, Display, TEXT("SLOT_CASE name=%s mode=%d external=%d result=%d frames=%d public=%d native=%d slots=%d super=%d plans=%d parentChecks=%d replaced=%d"),
			Label, Use, bExternal, Value, C.Frames, C.PublicEvents, C.NativeCalls, C.Slots, C.Super, C.Plans, C.ParentChecks, Replacements);
		return TestTrue(Label, bSuccess && Value == Expected && C.Frames == Frames && C.PublicEvents == Events &&
			C.NativeCalls == Native && C.Slots == Hits && C.Super == SuperCalls && (!bHot || (!C.Plans && !C.ParentChecks)));
	};
	if (!Check(TEXT("plain"), Plain, 1, true, 4, 1, 0, 2, 1, 0) ||
		!Check(TEXT("old"), Receiver, 0, true, 14, 2, 1, 3, 0, 1) ||
		!ReadScore(TEXT("peerDisabled"), Receiver, 14, false) ||
		!Check(TEXT("child"), Receiver, 1, true, 14, 1, 0, 3, 1, 1) ||
		!ReadScore(TEXT("peerChild"), Receiver, 14, true) ||
		!ReadScore(TEXT("peerBase"), Plain, 4, true) ||
		!Alternate(Plain, 140414, 3) ||
		!Check(TEXT("alternating"), Plain, 1, false, 4, 0, 0, 2, 1, 0, true) ||
		!Check(TEXT("native"), Receiver, 1, false, 14, 0, 0, 3, 1, 1, true)) return false;

	const FGuid ParentRev = Base->MethodRevision;
	const FGuid First = Child->MethodRevision;
	const FString Updated = ChildText.Replace(TEXT("+ 10;"), TEXT("+ 20;"));
	if (!Build(*Child, Updated) || !TestTrue(TEXT("Only child republished"),
		ParentRev == Base->MethodRevision && First != Child->MethodRevision) ||
		!Check(TEXT("childEdit"), Receiver, 1, false, 24, 0, 0, 3, 1, 1) ||
		!ReadScore(TEXT("peerChildEdit"), Receiver, 24, true)) return false;
	// Only use editor transactions in a dedicated automation process.
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingViewTestUndo")))
	{
		const FGuid Second = Child->MethodRevision;
		if (!TestTrue(TEXT("Undo child edit"), GEditor->UndoTransaction() && Child->MethodRevision == First) ||
			!Check(TEXT("undo"), Receiver, 1, false, 14, 0, 0, 3, 1, 1) ||
			!ReadScore(TEXT("peerUndo"), Receiver, 14, true) ||
			!TestTrue(TEXT("Redo child edit"), GEditor->RedoTransaction() && Child->MethodRevision == Second) ||
			!Check(TEXT("redo"), Receiver, 1, false, 24, 0, 0, 3, 1, 1) ||
			!ReadScore(TEXT("peerRedo"), Receiver, 24, true)) return false;
	}
	FClingScriptDocument::SetDraft(*Child, Updated.Replace(TEXT("int32 Value) override"), TEXT("float Value) override")));
	if (!TestTrue(TEXT("Reject incompatible override"), !FClingScriptDocument::Compile(*Child, Error) && !Error.IsEmpty()) ||
		!Check(TEXT("failed"), Receiver, 1, false, 24, 0, 0, 3, 1, 1, true) ||
		!ReadScore(TEXT("peerFailed"), Receiver, 24, true)) return false;
	FClingScriptDocument::DiscardDraft(*Child);
	const FGuid ChildRev = Child->MethodRevision;
	if (!Build(*Base, BaseText.Replace(TEXT("+ 1;"), TEXT("+ 2;"))) ||
		!TestTrue(TEXT("Only parent republished"), ChildRev == Child->MethodRevision && ParentRev != Base->MethodRevision) ||
		!Check(TEXT("parentEdit"), Receiver, 1, false, 25, 0, 0, 3, 1, 1) ||
		!Check(TEXT("warm"), Receiver, 1, true, 25, 1, 0, 3, 1, 1, true)) return false;

	if (!TestEqual(TEXT("Body edits used the original instance"), Replacements, 0)) return false;
	const FGuid CallerRev = Base->MethodRevision;
	const FString Reordered = ChildTemplate.Replace(TEXT("};"),
		*(OverrideText.Replace(TEXT("+ 10;"), TEXT("+ 30;")) + Decoy + TEXT("};")));
	if (!Build(*Child, Reordered) || !Check(TEXT("reorder"), Receiver, 1, false, 35, 0, 0, 3, 1, 1) ||
		!TestTrue(TEXT("Same parent caller after reorder"), CallerRev == Base->MethodRevision)) return false;

	// A real K2 override must win, even when its caller is an SBP.
	using K2 = UEdGraphSchema_K2;
	auto* BP = FKismetEditorUtilities::CreateBlueprint(Base->GeneratedClass, GetTransientPackage(),
		MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("BP_K2SlotChild")),
		BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), TEXT("UEClingSlotTest"));
	if (!TestNotNull(TEXT("K2 child"), BP)) return false;
	auto* Graph = FBlueprintEditorUtils::CreateNewGraph(BP, TEXT("Score"), UEdGraph::StaticClass(), K2::StaticClass());
	FBlueprintEditorUtils::CreateFunctionGraph<UClass>(BP, Graph, false, Base->GeneratedClass);
	TArray<UK2Node_FunctionEntry*> Entries;
	Graph->GetNodesOfClass(Entries);
	if (!TestEqual(TEXT("One Score entry"), Entries.Num(), 1)) return false;
	auto* Result = FBlueprintEditorUtils::FindOrCreateFunctionResultNode(Entries[0]);
	auto* Then = Entries[0]->FindPin(K2::PN_Then);
	auto* Execute = Result ? Result->FindPin(K2::PN_Execute) : nullptr;
	auto* Return = Result ? Result->FindPin(K2::PN_ReturnValue) : nullptr;
	if (!TestTrue(TEXT("K2 override pins"), Then && Execute && Return)) return false;
	Then->BreakAllPinLinks();
	Execute->BreakAllPinLinks();
	Then->MakeLinkTo(Execute);
	Return->BreakAllPinLinks();
	GetDefault<K2>()->TrySetDefaultValue(*Return, TEXT("91"));
	BP->FunctionGraphs.Add(Graph);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
	FKismetEditorUtilities::CompileBlueprint(BP, EBlueprintCompileOptions::SkipSave);
	auto* Score = BP->GeneratedClass ? BP->GeneratedClass->FindFunctionByName(TEXT("Score")) : nullptr;
	if (!TestTrue(TEXT("K2 owns Score"), BP->Status != BS_Error && Score && Score->GetOuterUClass() == BP->GeneratedClass)) return false;
	TWeakObjectPtr<AActor> K2Actor = Spawn(*BP);
	ON_SCOPE_EXIT { if (K2Actor.IsValid()) K2Actor->Destroy(); };
	if (!Check(TEXT("k2"), K2Actor, 1, true, 91, 1, 1, 1, 0, 0) ||
		!ReadScore(TEXT("peerK2"), K2Actor, 91, false) ||
		!Alternate(K2Actor, 359135, 2) ||
		!ReadScore(TEXT("peerReorder"), Receiver, 35, true)) return false;

	if (!Build(*Child, ChildTemplate.Replace(TEXT("};"), *(Decoy + TEXT("};"))))) return false;
	return TestTrue(TEXT("Same parent caller after removing override"), CallerRev == Base->MethodRevision) &&
		Check(TEXT("removed"), Receiver, 1, false, 5, 0, 0, 2, 1, 0) &&
		ReadScore(TEXT("peerRemove"), Receiver, 5, true);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingSlotGridTest, "UECling.ScriptBlueprint.SlotGrid",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingSlotGridTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	IConsoleVariable* Switch = IConsoleManager::Get().FindConsoleVariable(TEXT("UECling.SBP.UseSlots"));
	if (!TestNotNull(TEXT("Dispatch switch"), Switch)) return false;
	const int32 Saved = Switch->GetInt();
	TStrongObjectPtr<UClingScriptBlueprint> BP(Create(true));
	if (!BP) return false;
	FAssetRegistryModule::AssetCreated(BP.Get());
	ON_SCOPE_EXIT
	{
		FAssetRegistryModule::AssetDeleted(BP.Get());
		BP->ClearFlags(RF_Public | RF_Standalone);
		BP->GetPackage()->SetDirtyFlag(false);
	};
	const FString Math = TEXT("FVector V = Position / 200.f;\n"
		"V.X = FMath::RoundToFloat(V.X)*200.f;\nV.Y = FMath::RoundToFloat(V.Y)*200.f;\nV.Z = 0.f;\n");
	const FString Loop = TEXT("(int32 Count) const {\nFVector Total = FVector::ZeroVector;\n"
		"for (int32 I=0; I<Count; ++I) {\n"
		"const FVector P((I*137)%23089-11544.25, (I*851)%31479-15739.75, I%91);\n"
		"for (int32 J=0; J<32; ++J) {\nconst FVector Position = P + FVector(101.*J, -73.*J, 0.);\n");
	const FString End = TEXT("}\n}\nreturn Total;\n}\n");
	const FString Source = TEXT("UFUNCTION(BlueprintCallable)\nFVector SteppedPosition(const FVector& Position) const {\n") +
		Math + TEXT("return V;\n}\nUFUNCTION(BlueprintCallable)\nFVector SumGrid") + Loop +
		TEXT("Total += SteppedPosition(Position);\n") + End + TEXT("UFUNCTION(BlueprintCallable)\nFVector SumBody") +
		Loop + Math + TEXT("Total += V;\n") + End +
		TEXT("UPROPERTY(EditAnywhere, BlueprintReadWrite)\nFVector ProbeVector;\n"
			"UFUNCTION(BlueprintCallable)\nFVector CopyBeforeWrite(const FVector& V) { ProbeVector.X = 99.; return V; }\n"
			"UFUNCTION(BlueprintCallable)\nFVector ProbeAlias() { ProbeVector.X = 17.; return CopyBeforeWrite(ProbeVector); }\n};");
	FString Error;
	FClingScriptDocument::SetDraft(*BP, BP->MethodDocument.Replace(TEXT("};"), *Source));
	if (!FClingScriptDocument::Compile(*BP, Error)) { AddError(Error); return false; }
	TStrongObjectPtr<UClingScriptBlueprint> Other(Create());
	if (!Other) return false;
	const FString PeerClass = TEXT("A") + BP->GetName();
	const FString PeerSource = TEXT("#include \"ScriptBlueprint") + BP->GetOutermost()->GetName() +
		TEXT(".h\"\nUCLASS()\nclass AScript : public AActor\n{\nGENERATED_BODY()\npublic:\n"
			"UFUNCTION(BlueprintCallable)\nFVector SumPeer") +
		Loop.Replace(TEXT("(int32 Count)"), *(TEXT("(") + PeerClass + TEXT("* Target, int32 Count)"))) +
		TEXT("Total += Target->SteppedPosition(Position);\n") + End + TEXT("};");
	FClingScriptDocument::SetDraft(*Other, PeerSource);
	if (!FClingScriptDocument::Compile(*Other, Error)) { AddError(Error); return false; }
	AActor* Object = Spawn(*BP);
	if (!Object) return false;
	AActor* Reader = Spawn(*Other);
	ON_SCOPE_EXIT
	{
		UClingScriptBlueprint::SetSlotCounters(nullptr);
		Switch->Set(Saved, ECVF_SetByCode);
		if (IsValid(Reader)) Reader->Destroy();
		if (IsValid(Object)) Object->Destroy();
	};
	if (!Reader) return false;
	for (int32 Mode : {0, 1})
	{
		Switch->Set(Mode, ECVF_SetByCode);
		FCall Alias(Object, TEXT("ProbeAlias"));
		if (!Alias.Function) return false;
		FClingSlotCounters C;
		UClingScriptBlueprint::SetSlotCounters(&C);
		Alias.Run();
		UClingScriptBlueprint::SetSlotCounters(nullptr);
		if (!TestTrue(TEXT("Const input snapshots the field before the callee writes to it"),
			Alias.Ref<FVector>().X == 17. && C.Slots == Mode)) return false;
	}
	constexpr int32 Count = 2048, Points = Count * 32;
	FVector Expected = FVector::ZeroVector;
	for (int32 I = 0; I < Count; ++I)
	{
		for (int32 J = 0; J < 32; ++J)
		{
			Expected.X += FMath::RoundToDouble(((I * 137) % 23089 - 11544.25 + 101. * J) / 200.) * 200.;
			Expected.Y += FMath::RoundToDouble(((I * 851) % 31479 - 15739.75 - 73. * J) / 200.) * 200.;
		}
	}
	FCall Grid(Object, TEXT("SumGrid")), Body(Object, TEXT("SumBody")), Peer(Reader, TEXT("SumPeer"));
	if (!Grid.Function || !Body.Function || !Peer.Function) return false;
	Grid.Ref<int32>(TEXT("Count")) = Body.Ref<int32>(TEXT("Count")) = Peer.Ref<int32>(TEXT("Count")) = Count;
	Peer.Ref<TObjectPtr<AActor>>(TEXT("Target")) = Object;
	FCall* Modes[] = {&Grid, &Grid, &Body, &Peer, &Peer};
	// Count dispatches separately. Each timed sample has one external entry.
	for (int32 Mode = 0; Mode < UE_ARRAY_COUNT(Modes); ++Mode)
	{
		FCall& Frame = *Modes[Mode];
		const bool bBridge = Mode == 0 || Mode == 3;
		Switch->Set(int32(!bBridge), ECVF_SetByCode);
		FClingSlotCounters C;
		UClingScriptBlueprint::SetSlotCounters(&C);
		Frame.Run();
		UClingScriptBlueprint::SetSlotCounters(nullptr);
		UE_LOG(LogTemp, Display, TEXT("SLOT_GRID mode=%d points=%d x=%.0f y=%.0f frames=%d public=%d native=%d slots=%d plans=%d peer=%d"),
			Mode, Points, Frame.Ref<FVector>().X, Frame.Ref<FVector>().Y, C.Frames, C.PublicEvents, C.NativeCalls, C.Slots, C.Plans, C.PeerSlots);
		if (!TestTrue(TEXT("Same grid and expected routing"), Frame.Ref<FVector>() == Expected &&
			C.Frames == (bBridge ? Points + 1 : 1) && C.PublicEvents == (bBridge ? Points : 0) &&
			C.PeerSlots == (Mode == 4 ? Points : 0) && C.Slots == (Mode == 1 ? Points : 0) &&
			C.NativeCalls == (Mode == 2 ? 1 : Points + 1))) return false;
	}
	for (int32 Rep = -1; Rep < 10; ++Rep)
	{
		// Rotate and reverse the order. No counters in the timed loop.
		for (int32 Index = 0; Index < UE_ARRAY_COUNT(Modes); ++Index)
		{
			const int32 Mode = ((Rep + 10) + ((Rep % 2) ? -1 : 1) * Index) % UE_ARRAY_COUNT(Modes);
			FCall& Frame = *Modes[Mode];
			Switch->Set(int32(Mode != 0 && Mode != 3), ECVF_SetByCode);
			const double Start = FPlatformTime::Seconds();
			Frame.Run();
			const double Ms = (FPlatformTime::Seconds() - Start) * 1000.;
			if (!TestTrue(TEXT("Timed checksum"), Frame.Ref<FVector>() == Expected)) return false;
			UE_LOG(LogTemp, Display, TEXT("SLOT_TIME mode=%d rep=%d ms=%.6f"), Mode, Rep, Ms);
		}
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptInheritanceTest, "UECling.ScriptBlueprint.Inheritance",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptInheritanceTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest to exercise a derived Blueprint."));
		return true;
	}
	TStrongObjectPtr<UClingScriptBlueprint> Base(Create());
	if (!Base) return false;
	FString Error;
	const FString Source = TEXT(
		"#include \"GameFramework/Actor.h\"\n"
		"UCLASS()\nclass AScript : public AActor\n{\n\tGENERATED_BODY()\npublic:\n"
		"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tint32 Armor = 10;\n"
		"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tTArray<TObjectPtr<AActor>> Team;\n"
		"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tTMap<FName, TObjectPtr<AActor>> Roster;\n"
		"\tUFUNCTION(BlueprintCallable)\n"
		"\tint32 UpdateTeam(const TArray<TObjectPtr<AActor>>& Allies, AActor*& Leader)\n"
		"\t{\n\t\tTeam = Allies;\n\t\tLeader = Team.IsEmpty() ? nullptr : Team[0].Get();\n"
		"\t\tRoster.Add(TEXT(\"Leader\"), Leader);\n\t\treturn Armor + Team.Num();\n\t}\n};\n");
	auto Build = [&](const FString& Text)
	{
		FClingScriptDocument::SetDraft(*Base, Text);
		if (ClingScriptMethodEditor::Build(*Base, Error)) return true;
		AddError(Error);
		return false;
	};
	if (!Build(Source)) return false;
	const FName Name(*(TEXT("BP_Elite_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12)));
	TStrongObjectPtr<UBlueprint> Child(FKismetEditorUtilities::CreateBlueprint(Base->GeneratedClass, GetTransientPackage(), Name,
		BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), TEXT("UEClingInheritanceTest")));
	if (!Child || !Child->GeneratedClass || !Child->GeneratedClass->IsChildOf(Base->GeneratedClass)) return false;
	const auto* Armor = FindFProperty<FIntProperty>(Child->GeneratedClass, TEXT("Armor"));
	if (!TestNotNull(TEXT("Child inherited armor"), Armor)) return false;
	Armor->SetPropertyValue_InContainer(Child->GeneratedClass->GetDefaultObject(), 25);
	AActor* DefaultActor = Spawn(*Base);
	AActor* Elite = Spawn(*Child);
	ON_SCOPE_EXIT
	{
		if (IsValid(DefaultActor)) DefaultActor->Destroy();
		if (IsValid(Elite)) Elite->Destroy();
	};
	if (!DefaultActor || !Elite) return false;
	TestEqual(TEXT("Base unaffected by derived default"), Armor->GetPropertyValue_InContainer(DefaultActor), 10);
	TestEqual(TEXT("Child default on new instance"), Armor->GetPropertyValue_InContainer(Elite), 25);
	FCall Call(Elite, TEXT("UpdateTeam"));
	Call.Ref<TArray<TObjectPtr<AActor>>>(TEXT("Allies")) = {DefaultActor, Elite};
	Call.Run();
	TestEqual(TEXT("Inherited call with child data"), Call.Ref<int32>(), 27);
	TestTrue(TEXT("Object output"), Call.Ref<TObjectPtr<AActor>>(TEXT("Leader")) == DefaultActor);
	const auto* Roster = FindFProperty<FMapProperty>(Child->GeneratedClass, TEXT("Roster"));
	if (!TestTrue(TEXT("Object map on child"), Roster &&
		Roster->ContainerPtrToValuePtr<TMap<FName, TObjectPtr<AActor>>>(Elite)->FindRef(TEXT("Leader")) == DefaultActor)) return false;
	Armor->SetPropertyValue_InContainer(Elite, 37);
	if (!Build(Source.Replace(TEXT("Armor + Team.Num()"), TEXT("Armor * 2 + Team.Num()")))) return false;
	if (!TestTrue(TEXT("Child object and inherited UFunction kept"), IsValid(Elite) &&
		Elite->FindFunction(TEXT("UpdateTeam")) == Call.Function)) return false;
	Call.Run();
	TestEqual(TEXT("Child instance override and new implementation"), Call.Ref<int32>(), 76);
	Call.Ref<TArray<TObjectPtr<AActor>>>(TEXT("Allies")).Reset();
	Call.Run();
	TestNull(TEXT("Output cleared for an empty array"), Call.Ref<TObjectPtr<AActor>>(TEXT("Leader")).Get());
	TestEqual(TEXT("Empty array"), Call.Ref<int32>(), 74);
	UE_LOG(LogTemp, Display, TEXT("ClingChild base=10 childDefault=25 instance=37 v1=27 v2=76 empty=%d"), Call.Ref<int32>());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptNativePeerTest, "UECling.ScriptBlueprint.NativePeers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptNativePeerTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	TStrongObjectPtr<UClingScriptBlueprint> Player(Create(true)), Weapon(Create(true));
	if (!Player || !Weapon) return false;
	const FString Head = TEXT("#include \"CoreMinimal.h\"\nUCLASS()\nclass AScript : public AActor\n{\n\tGENERATED_BODY()\npublic:\n");
	const FString Bonus = TEXT("\tTOptional<int32> Bonus() const { return TOptional<int32>(6); }\n");
	auto WithPeer = [&](const UClingScriptBlueprint& Peer)
	{
		return TEXT("#include \"ScriptBlueprint") + Peer.GetOutermost()->GetName() + TEXT(".h\"\n") + Head;
	};
	auto Build = [&](UClingScriptBlueprint& Script, const FString& Source)
	{
		FString Error;
		FClingScriptDocument::SetDraft(Script, Source);
		if (ClingScriptMethodEditor::Build(Script, Error)) return true;
		AddError(Script.GetName() + TEXT(" ") + Error);
		return false;
	};
	if (!Build(*Player, Head + Bonus + TEXT("};\n"))) return false;
	const FString Native = WithPeer(*Player) +
		TEXT("\tTSharedRef<int32> Share(int32 X) const { return MakeShared<int32>(X); }\n")
		TEXT("\tTUniquePtr<int32> Own(int32 X) const { return MakeUnique<int32>(X); }\n")
		TEXT("\tTOptional<int32> DamageFor(A") + Player->GetName() +
		TEXT("* Owner, int32 Power) const { return TOptional<int32>(Power + Owner->Bonus().GetValue()); }\n};\n");
	if (!Build(*Weapon, Native)) return false;
	if (!TestTrue(TEXT("Native-only class publishes no reflected helper"), Weapon->HasCompiledMethod() &&
		!Weapon->GeneratedClass->FindFunctionByName(TEXT("DamageFor")) &&
		!Player->GeneratedClass->FindFunctionByName(TEXT("Bonus")))) return false;
	const FString Caller = WithPeer(*Weapon) + Bonus + TEXT("\tUFUNCTION(BlueprintCallable)\n\tint32 Attack(A") +
		Weapon->GetName() + TEXT("* Other) {\n")
		TEXT("\t\tif (!Other) return 0;\n")
		TEXT("\t\tauto Shared = Other->Share(20);\n")
		TEXT("\t\tauto Owned = Other->Own(*Shared + 1);\n")
		TEXT("\t\treturn Other->DamageFor(this, *Owned).GetValue();\n\t}\n};\n");
	if (!Build(*Player, Caller)) return false;
	const auto Revision = Player->MethodRevision;
	auto* Source = Spawn(*Player);
	auto* Target = Spawn(*Weapon);
	ON_SCOPE_EXIT { if (IsValid(Source)) Source->Destroy(); if (IsValid(Target)) Target->Destroy(); };
	if (!Source || !Target) return false;
	auto Attack = [&]()
	{
		FCall Call(Source, TEXT("Attack"));
		Call.Ref<TObjectPtr<AActor>>(TEXT("Other")) = Target;
		Call.Run();
		return Call.Ref<int32>();
	};
	// With no native result, unwind within the calling module. In particular
	// never default-construct a TSharedRef or destroy uninitialized storage.
	if (auto* Limit = IConsoleManager::Get().FindConsoleVariable(TEXT("bp.ScriptRecurseLimit")))
	{
		const int32 Previous = Limit->GetInt();
		const auto Priority = static_cast<EConsoleVariableFlags>(Limit->GetFlags() & ECVF_SetByMask);
		ON_SCOPE_EXIT { Limit->Set(Previous, Priority); };
		Limit->Set(2, Priority);
		AddExpectedMessagePlain(TEXT("Script Blueprint recursion limit (2) reached in Share."),
			ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
		if (!TestEqual(TEXT("No result safely aborts the call"), Attack(), 0)) return false;
	}
	if (!TestEqual(TEXT("Shared reference and move-only results, passing this"), Attack(), 27)) return false;
	if (!Build(*Weapon, Native.Replace(TEXT("Power +"), TEXT("Power * 2 +")))) return false;
	TestTrue(TEXT("The caller stays compiled"), Player->MethodRevision == Revision);
	const int32 Updated = Attack();
	if (!TestEqual(TEXT("Native peer rebound after body change"), Updated, 48)) return false;

	// Deliberately keep Player on the old ABI until it has observed the
	// rejection. No stale pointer may be interpreted as the new argument.
	const FString NewAPI = Native.Replace(TEXT("int32 Power"), TEXT("double Power"))
		.Replace(TEXT("Power +"), TEXT("int32(Power) * 3 +"));
	if (!Build(*Weapon, NewAPI)) return false;
	AddExpectedMessagePlain(TEXT("Changed Script Blueprint method. Recompile the caller of A") + Weapon->GetName() +
		TEXT("::DamageFor"), ELogVerbosity::Warning, EAutomationExpectedMessageFlags::Contains, 1);
	if (!TestEqual(TEXT("Incompatible call stopped before invocation"), Attack(), 0)) return false;
	if (!Build(*Player, Caller)) return false;
	const int32 Recompiled = Attack();
	UE_LOG(LogTemp, Display, TEXT("ClingNativePeers initial=27 updated=%d stale=blocked rebound=%d, optional result and borrowed this"), Updated, Recompiled);
	return TestEqual(TEXT("Caller recompiled against the new parameter type"), Recompiled, 69);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptPassiveTest, "UECling.ScriptBlueprint.DataOnly",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptPassiveTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest to check data-only classes."));
		return true;
	}
	TStrongObjectPtr<UClingScriptBlueprint> Target(Create(true));
	TStrongObjectPtr<UClingScriptBlueprint> Writer(Create());
	if (!Target || !Writer) return false;
	FString Error;
	const FString Head = TEXT("UCLASS()\nclass AScript : public AActor\n{\n\tGENERATED_BODY()\npublic:\n");
	FClingScriptDocument::SetDraft(*Target, Head + TEXT(
		"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tint32 Ammo = 9;\n"
		"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n\tTArray<FString> Events;\n};\n"));
	if (!ClingScriptMethodEditor::Build(*Target, Error)) { AddError(Error); return false; }
	const FString Source = TEXT("#include \"ScriptBlueprint") + Target->GetOutermost()->GetName() + TEXT(".h\"\n") +
		Head + TEXT("\tUFUNCTION(BlueprintCallable)\n\tint32 Consume(A") + Target->GetName() + TEXT(
		"* Bag) { if (!Bag) return 0; Bag->Events.Add(TEXT(\"attack\")); return --Bag->Ammo; }\n};\n");
	FClingScriptDocument::SetDraft(*Writer, Source);
	if (!ClingScriptMethodEditor::Build(*Writer, Error)) { AddError(Error); return false; }
	auto* Bag = Spawn(*Target);
	auto* Shooter = Spawn(*Writer);
	ON_SCOPE_EXIT
	{
		if (IsValid(Bag)) Bag->Destroy();
		if (IsValid(Shooter)) Shooter->Destroy();
	};
	if (!Bag || !Shooter) return false;
	FCall Fire(Shooter, TEXT("Consume"));
	Fire.Ref<TObjectPtr<AActor>>(TEXT("Bag")) = Bag;
	Fire.Run();
	TestEqual(TEXT("Read/write data-only field"), Fire.Ref<int32>(), 8);
	Fire.Run();
	TestEqual(TEXT("Changes go to the instance"), Fire.Ref<int32>(), 7);
	const auto* Entries = FindFProperty<FArrayProperty>(Target->GeneratedClass, TEXT("Events"));
	return TestTrue(TEXT("Container on a data-only object"), Entries &&
		Entries->ContainerPtrToValuePtr<TArray<FString>>(Bag)->Num() == 2);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptPairTest, "UECling.ScriptBlueprint.MutualCalls",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptPairTest::RunTest(const FString&)
{
	using namespace ClingSignatureTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest to exercise reciprocal script references."));
		return true;
	}
	FString Root, Error;
	const bool bReload = FParse::Value(FCommandLine::Get(), TEXT("ClingPairReload="), Root);
	const bool bSave = !bReload && FParse::Param(FCommandLine::Get(), TEXT("ClingPairSave"));
	if (!bReload) Root = TEXT("/Game/ClingCombat_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(10);
	if (!Root.StartsWith(TEXT("/Game/ClingCombat_")) || !FPackageName::IsValidLongPackageName(Root)) return false;
	auto Get = [&](const FString& Name) -> UClingScriptBlueprint*
	{
		const FString Package = Root / Name;
		if (bReload) return LoadObject<UClingScriptBlueprint>(nullptr, *(Package + TEXT(".") + Name));
		if (FPackageName::DoesPackageExist(Package) || FindPackage(nullptr, *Package)) return nullptr;
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		return Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			CreatePackage(*Package), FName(*Name), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn));
	};
	TStrongObjectPtr<UClingScriptBlueprint> Player(Get(TEXT("BP_ScriptPlayer")));
	TStrongObjectPtr<UClingScriptBlueprint> Weapon(Get(TEXT("BP_ScriptWeapon")));
	if (!TestTrue(TEXT("Both assets available"), Player.IsValid() && Weapon.IsValid())) return false;
	const FString PlayerBody = TEXT(
		"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n"
		"\tint32 Strength = 3;\n\n"
		"\tUFUNCTION(BlueprintPure, Category=\"Combat\")\n"
		"\tint32 GetAttackBonus() const\n\t{\n\t\treturn Strength * 2;\n\t}\n");
	const FString WeaponBody = TEXT(
		"\tUPROPERTY(EditAnywhere, BlueprintReadWrite)\n"
		"\tint32 Power = 20;\n\n"
		"\tUFUNCTION(BlueprintPure, Category=\"Combat\")\n"
		"\tint32 CalculateDamage(int32 Bonus) const\n\t{\n\t\treturn Power + Bonus;\n\t}\n");
	const FString Head = TEXT("#include \"CoreMinimal.h\"\n\nUCLASS()\nclass AScript : public AActor\n{\n\tGENERATED_BODY()\n\npublic:\n");
	const FString PlayerSource = TEXT("#include \"ScriptBlueprint") + Root + TEXT("/BP_ScriptWeapon.h\"\n") +
		Head + PlayerBody + TEXT(
		"\n\tUFUNCTION(BlueprintCallable, Category=\"Combat\")\n"
		"\tint32 Attack(ABP_ScriptWeapon* Weapon, int32 Bonus = 0)\n"
		"\t{\n\t\tif (!Weapon) return 0;\n\t\tWeapon->Power += 1;\n"
		"\t\treturn Weapon->CalculateDamage(GetAttackBonus() + Bonus);\n\t}\n};\n");
	const FString WeaponSource = TEXT("#include \"ScriptBlueprint") + Root + TEXT("/BP_ScriptPlayer.h\"\n") +
		Head + WeaponBody + TEXT(
		"\n\tUFUNCTION(BlueprintCallable, Category=\"Combat\")\n"
		"\tint32 DamageFor(ABP_ScriptPlayer* Player)\n"
		"\t{\n\t\tif (!Player) return 0;\n\t\treturn CalculateDamage(Player->GetAttackBonus());\n\t}\n};\n");
	auto Build = [&](UClingScriptBlueprint& Asset, const FString& Text)
	{
		FClingScriptDocument::SetDraft(Asset, Text);
		if (ClingScriptMethodEditor::Build(Asset, Error)) return true;
		AddError(Asset.GetName() + TEXT(" ") + Error);
		return false;
	};
	if (!bReload)
	{
		// Publish an independent interface first, then add the two commands.
		if (!Build(*Weapon, Head + WeaponBody + TEXT("};\n")) || !Build(*Player, PlayerSource) || !Build(*Weapon, WeaponSource)) return false;
		if (bSave)
		{
			auto Save = [&](UClingScriptBlueprint& Asset)
			{
				FSavePackageArgs Args;
				Args.TopLevelFlags = RF_Public | RF_Standalone;
				const FString File = FPackageName::LongPackageNameToFilename(Asset.GetOutermost()->GetName(), FPackageName::GetAssetPackageExtension());
				return !FPaths::FileExists(File) && UPackage::SavePackage(Asset.GetOutermost(), &Asset, *File, Args);
			};
			if (!TestTrue(TEXT("Save both examples"), Save(*Player) && Save(*Weapon))) return false;
			UE_LOG(LogTemp, Display, TEXT("ClingPairFixture %s"), *Root);
		}
	}
	else
	{
		if (!TestTrue(TEXT("Reciprocal includes survive reload"), Player->MethodDocument == PlayerSource && Weapon->MethodDocument == WeaponSource))
			return false;
		if (FParse::Param(FCommandLine::Get(), TEXT("NoClingMethodRestore")))
		{
			TestFalse(TEXT("Opening does not restore when disabled"), FClingScriptDocument::RestoreAccepted(*Player, Error));
			FClingScriptDocument::BeforePlay(false);
			TestTrue(TEXT("No automatic binding or imported code"), !Player->HasCompiledMethod() && !Weapon->HasCompiledMethod());
			if (!Build(*Player, PlayerSource) || !Build(*Weapon, WeaponSource)) return false;
		}
		else
		{
			if (!FClingScriptDocument::RestoreAccepted(*Player, Error)) { AddError(Error); return false; }
			if (!TestTrue(TEXT("Opening Player also restores its reciprocal dependency"), Player->HasCompiledMethod() &&
				Weapon->HasCompiledMethod())) return false;
		}
	}
	FString Screens;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), Screens))
	{
		auto Inspect = [&](UClingScriptBlueprint* Asset, const TCHAR* Method, const TCHAR* File)
		{
			auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
			if (!Editors->OpenEditorForAsset(Asset)) return false;
			ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(Asset); };
			auto* Instance = Editors->FindEditorForAsset(Asset, false);
			if (!Instance || Instance->GetEditorName() != TEXT("ClingActorScriptEditor")) return false;
			auto Views = static_cast<FClingActorScriptEditor*>(Instance)->OpenInlineSource();
			if (!Views || !Views->Tree || !Views->Tree->SelectItemByName(FName(Method), ESelectInfo::OnMouseClick) ||
				Views->Selected != Method || !Views->Code || !ClingViewTest::Capture(Views.ToSharedRef(), Screens, File))
				return false;
			Views->SwitchTo(SClingScriptViews::EView::Text);
			Views->JumpTo(0, 0);
			const FString SourceFile = Asset->GetName() + TEXT(".png");
			return !Views->bError && ClingViewTest::Capture(Views.ToSharedRef(), Screens, *SourceFile);
		};
		if (!TestTrue(TEXT("Inspect Player in both views"), Inspect(Player.Get(), TEXT("Attack"), TEXT("Attack.png"))) ||
			!TestTrue(TEXT("Inspect Weapon in both views"), Inspect(Weapon.Get(), TEXT("DamageFor"), TEXT("DamageFor.png"))))
			return false;
	}
	auto* P = Spawn(*Player);
	auto* W = Spawn(*Weapon);
	ON_SCOPE_EXIT
	{
		if (IsValid(P)) P->Destroy();
		if (IsValid(W)) W->Destroy();
	};
	if (!P || !W) return false;
	FCall Forward(P, TEXT("Attack"));
	FCall Backward(W, TEXT("DamageFor"));
	if (!Forward.Function || !Backward.Function) return false;
	Forward.Ref<TObjectPtr<AActor>>(TEXT("Weapon")) = W;
	Backward.Ref<TObjectPtr<AActor>>(TEXT("Player")) = P;
	Forward.Run();
	TestEqual(TEXT("Player to Weapon"), Forward.Ref<int32>(), 27);
	Backward.Run();
	TestEqual(TEXT("Weapon reads Player and changed Power"), Backward.Ref<int32>(), 27);
	if (!Build(*Player, PlayerSource.Replace(TEXT("Strength * 2"), TEXT("Strength * 3")))) return false;
	Backward.Run();
	TestEqual(TEXT("Only Player changed"), Backward.Ref<int32>(), 30);
	if (!Build(*Weapon, WeaponSource.Replace(TEXT("Power + Bonus"), TEXT("Power + Bonus * 2")))) return false;
	Forward.Run();
	TestEqual(TEXT("Only Weapon changed"), Forward.Ref<int32>(), 40);
	// One synchronous C++ chain, entering K2 once. The player's 'this'
	// is rebound by the independently compiled Weapon and calls back into Player.
	const FString Nested = PlayerSource.Replace(TEXT("Strength * 2"), TEXT("Strength * 3"))
		.Replace(TEXT("Weapon->CalculateDamage(GetAttackBonus() + Bonus)"), TEXT("Weapon->DamageFor(this) + Bonus"));
	if (!Build(*Player, Nested)) return false;
	Forward.Ref<int32>(TEXT("Bonus")) = 2;
	Forward.Run();
	TestEqual(TEXT("Player calls Weapon which calls Player"), Forward.Ref<int32>(), 43);
	const auto Version = Player->MethodRevision;
	const FString Upgraded = WeaponSource.Replace(TEXT("Power + Bonus"), TEXT("Power + Bonus * 2"))
		.Replace(TEXT("return CalculateDamage(Player->GetAttackBonus());"), TEXT("return CalculateDamage(Player->GetAttackBonus()) + Player->Strength;"));
	if (!Build(*Weapon, Upgraded)) return false;
	Forward.Run();
	TestTrue(TEXT("Same caller reaches the new nested implementation and field"), Player->MethodRevision == Version &&
		Forward.Ref<int32>() == 47);
	UE_LOG(LogTemp, Display, TEXT("ClingPair reload=%d forward=27 reverse=27 player=30 weapon=40 nested=43 nestedV2=%d"), bReload, Forward.Ref<int32>());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingMixedSlateTest, "UECling.ScriptBlueprint.MixedSlate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingMixedSlateTest::RunTest(const FString&)
{
	// A file-script project needs its watcher active to supply the shared
	// environment. The method-only flag deliberately disables that watcher.
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")) &&
		!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestUnified"))) return true;

	// Link an actual native widget override, reflected UObject fields and a peer
	// script in one translation unit. No package is saved by this test.
	auto Make = [](UClass* Base, const FString& Name, bool bAsset)
	{
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = Base;
		return Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			bAsset ? CreatePackage(*(TEXT("/Game/") + Name)) : GetTransientPackage(), FName(*Name),
			bAsset ? RF_Public | RF_Standalone | RF_Transactional : RF_Transient | RF_Transactional, nullptr, GWarn));
	};
	const FString Suffix = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12);
	auto* Host = LoadClass<UObject>(nullptr, TEXT("/Script/UMG.NativeWidgetHost"));
	if (!TestNotNull(TEXT("Native widget host"), Host)) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Model(Make(UObject::StaticClass(), TEXT("BP_Model_") + Suffix, true));
	TStrongObjectPtr<UClingScriptBlueprint> Panel(Make(Host, TEXT("BP_MixedPanel_") + Suffix, false));
	if (!Model || !Panel) return false;
	auto Publish = [&](UClingScriptBlueprint& Asset, const FString& Source)
	{
		FClingScriptDocument::SetDraft(Asset, Source);
		FString Error;
		if (FClingScriptDocument::Compile(Asset, Error)) return true;
		AddError(Error);
		return false;
	};
	if (!Publish(*Model, FClingScriptDocument::EmptyClass(*Model).Replace(TEXT("};"), TEXT(
		"UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 Score = 40;\n"
		"UFUNCTION(BlueprintCallable) int32 GetScore(int32 Bonus) { return Score + Bonus; }\n};")))) return false;
	TStrongObjectPtr<UObject> Data(NewObject<UObject>(GetTransientPackage(), Model->GeneratedClass));
	const FString Prefix = FString::Printf(TEXT(
		"#include \"ScriptBlueprint%s.h\"\n"
		"#include \"Widgets/SBoxPanel.h\"\n"
		"#include \"Widgets/Layout/SBox.h\"\n"
		"#include \"Widgets/Layout/SBorder.h\"\n"
		"#include \"Widgets/Input/SButton.h\"\n"
		"#include \"Widgets/Input/SCheckBox.h\"\n"
		"#include \"Widgets/Input/SEditableTextBox.h\"\n"
		"#include \"Widgets/Notifications/SProgressBar.h\"\n"
		"#include \"Widgets/Text/STextBlock.h\"\n"), *Model->GetOutermost()->GetName());
	const FString Source = Prefix + FClingScriptDocument::EmptyClass(*Panel).Replace(TEXT("};"), *FString::Printf(TEXT(
		"UPROPERTY(EditAnywhere, BlueprintReadWrite) TObjectPtr<UObject> Context;\n"
		"TSharedRef<SWidget> RebuildWidget() override\n"
		"{\n"
		"    return SNew(SBorder)[SNew(SVerticalBox)\n"
		"      + SVerticalBox::Slot().AutoHeight()[SNew(STextBlock).Text(FText::FromString(GetNameSafe(Context.Get())))]\n"
		"      + SVerticalBox::Slot().AutoHeight()[SNew(SHorizontalBox)\n"
		"        + SHorizontalBox::Slot().AutoWidth()[SNew(SCheckBox)]\n"
		"        + SHorizontalBox::Slot().FillWidth(1.f)[SNew(SEditableTextBox)]]\n"
		"      + SVerticalBox::Slot().AutoHeight()[SNew(SProgressBar).Percent(0.75f)]\n"
		"      + SVerticalBox::Slot().AutoHeight()[SNew(SBox).MinDesiredWidth(100.f)\n"
		"        [SNew(SButton).Text(FText::FromString(TEXT(\"Apply\")))]]];\n"
		"}\n"
		"UFUNCTION(BlueprintCallable) int32 Inspect(U%s* Model)\n"
		"{\n"
		"    Context = Model;\n"
		"    if (!Context || !Context->GetClass() || RebuildWidget()->GetType() != FName(TEXT(\"SBorder\"))) return -1;\n"
		"    return Model->GetScore(2);\n"
		"}\n};"), *Model->GetName()));
	TStrongObjectPtr<UObject> Instance;
	const int32 Repeats = FParse::Param(FCommandLine::Get(), TEXT("ClingRepeatMixedSlate")) ? 5 : 2;
	// Only require this exact set on the warmed lab fixture. Other targets
	// may cover the same headers in a different base module graph.
	const bool bWarm = FParse::Param(FCommandLine::Get(), TEXT("ClingExpectMixedPCM"));
	for (int32 I = 0; I < Repeats; ++I)
	{
		const FString Edit = Source.Replace(TEXT("GetScore(2)"), *FString::Printf(TEXT("GetScore(%d)"), 2 + I));
		const double Start = FPlatformTime::Seconds();
		if (!Publish(*Panel, Edit)) return false;
		if (bWarm && !TestTrue(TEXT("Warm mixed panel uses all supplemental PCMs"),
			Panel->GetCompilerDetail().Contains(TEXT("SBP PCM hit (Slate,SlateCore,UMG)")))) return false;
		if (!Instance) Instance.Reset(NewObject<UObject>(GetTransientPackage(), Panel->GeneratedClass));
		if (!TestTrue(TEXT("Original instance remains valid"), Instance->GetClass() == Panel->GeneratedClass.Get())) return false;
		ClingSignatureTest::FCall Call(Instance.Get(), TEXT("Inspect"));
		if (!TestNotNull(TEXT("Callable with typed peer"), Call.Function)) return false;
		Call.Ref<TObjectPtr<UObject>>(TEXT("Model")) = Data.Get();
		Call.Run();
		const int32 Score = Call.Ref<int32>();
		UE_LOG(LogTemp, Display, TEXT("ClingMixedSlate edit=%d score=%d elapsed_ms=%.2f %s"), I, Score,
			(FPlatformTime::Seconds() - Start) * 1000., *Panel->GetCompilerDetail());
		if (!TestEqual(TEXT("Updated method builds the view and calls the other script"), Score, 42 + I)) return false;
	}
	return true;
}

#endif
