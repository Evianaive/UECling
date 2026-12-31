#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "ClingFileScriptWorkspace.h"
#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/StructOnScope.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

namespace
{
// Dedicated, disposable fixture. Edits go through the normal file watcher.
struct FClingChainProbe
{
	static constexpr int32 Offsets[] = {0, 10, 20, 30, -1, 40, 0};
	const FString Leaf = FPaths::ProjectSavedDir() / TEXT("UECling/ChainFixture/C.cpp");
	TStrongObjectPtr<UObject> Receiver;
	UClass* InitialClass = nullptr;
	FString Previous;
	int32 Step = 0;
	int32 LastGood = 0;
	double Start = FPlatformTime::Seconds();
	double Building = 0;

	static FString Body(int32 Offset)
	{
		const FString Term = Offset < 0 ? TEXT("IntentionalChainError") : FString::FromInt(Offset);
		return FString::Printf(TEXT("#include \"C.h\"\nint ChainC(int X) { return X + %s; }\n"), *Term);
	}

	bool ReadBack(FAutomationTestBase& Test, const ClingFileScripts::FStatus& Status, bool bBad)
	{
		UClass* Class = FindObjectSafe<UClass>(nullptr, TEXT("/Script/UEClingTypedAssetFixture.TypedAssetCounter"));
		const FIntProperty* Value = Class ? FindFProperty<FIntProperty>(Class, TEXT("Value")) : nullptr;
		UFunction* Fn = Class ? Class->FindFunctionByName(TEXT("Compute")) : nullptr;
		const FIntProperty* Delta = Fn ? FindFProperty<FIntProperty>(Fn, TEXT("Delta")) : nullptr;
		const FIntProperty* Return = Fn ? CastField<FIntProperty>(Fn->GetReturnProperty()) : nullptr;
		if (!Test.TestTrue(TEXT("Chain receiver and signature are available"), Value && Delta && Return))
		{
			return false;
		}
		if (!Step)
		{
			InitialClass = Class;
			Receiver.Reset(NewObject<UObject>(GetTransientPackage(), Class));
			Value->SetPropertyValue_InContainer(Receiver.Get(), 41);
		}
		if (!Test.TestTrue(TEXT("The original receiver and class remain valid"),
			Class == InitialClass && Receiver->GetClass() == InitialClass))
		{
			return false;
		}
		FStructOnScope Params(Fn);
		Delta->SetPropertyValue_InContainer(Params.GetStructMemory(), 5);
		Receiver->ProcessEvent(Fn, Params.GetStructMemory());
		const int32 Result = Return->GetPropertyValue_InContainer(Params.GetStructMemory());
		const double End = FPlatformTime::Seconds();
		const int32 State = Value->GetPropertyValue_InContainer(Receiver.Get());
		const int32 Expected = 2 * (41 + 5) + (bBad ? LastGood : Offsets[Step]);
		UE_LOG(LogTemp, Display, TEXT("ClingChain step=%d phase=%s receiver=%p class=%p value=%d result=%d elapsed_ms=%.3f queue_ms=%.3f generation=%s actions=[%s] job=[%s]"),
			Step, *Status.Phase, Receiver.Get(), Class, State, Result, (End - Start) * 1000,
			Building ? (Building - Start) * 1000 : -1.0, *Status.ActiveGeneration, *Status.Affected, *Status.LogPath);
		return Test.TestEqual(TEXT("Instance override survives"), State, 41)
			&& Test.TestEqual(TEXT("A calls B which calls the active C"), Result, Expected)
			&& Test.TestTrue(TEXT("Only a successful build can replace the active generation"),
				!Status.ActiveGeneration.IsEmpty() && (bBad == (Status.ActiveGeneration == Previous)))
			&& (!Step || Test.TestEqual(TEXT("Only the leaf and its link run"),
				Status.Affected, FString(bBad ? TEXT("obj-C") : TEXT("obj-C, link-counter"))));
	}

	bool Poll(FAutomationTestBase& Test)
	{
		const auto Status = ClingFileScripts::GetStatus();
		const double Now = FPlatformTime::Seconds();
		const bool bBad = Offsets[Step] < 0;
		if (Now - Start > 220 || Status.Phase == TEXT("restart_required") || Status.Phase == TEXT("load_failed")
			|| Status.Phase == TEXT("configuration_required") || (!bBad && Status.Phase == TEXT("build_failed") && Building))
		{
			Test.AddError(FString::Printf(TEXT("Chain step %d stopped in %s (%s) %s"), Step, *Status.Phase, *Status.LogPath, *Status.Message));
			return true;
		}
		if (!Building && Status.Phase == TEXT("building"))
		{
			Building = Now;
		}
		if (bBad ? Status.Phase != TEXT("build_failed") :
			Status.Phase != TEXT("active") || Status.ActiveGeneration == Previous)
		{
			return false;
		}
		if (!ReadBack(Test, Status, bBad) || Step + 1 == UE_ARRAY_COUNT(Offsets))
		{
			return true;
		}
		FString Current;
		if (!Test.TestTrue(TEXT("Only edit the expected disposable leaf"),
			FFileHelper::LoadFileToString(Current, *Leaf) && Current == Body(Offsets[Step])))
		{
			return true;
		}
		Previous = Status.ActiveGeneration;
		if (!bBad)
		{
			LastGood = Offsets[Step];
		}
		Building = 0;
		const FString Next = Body(Offsets[++Step]);
		Start = FPlatformTime::Seconds();
		return !Test.TestTrue(TEXT("Save C.cpp"), FFileHelper::SaveStringToFile(Next, *Leaf,
			FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM));
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptChainTest, "UECling.FileScripts.ChainReload",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptChainTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestChain")))
	{
		AddInfo(TEXT("Requires a disposable A/B/C test profile and -UEClingTestChain."));
		return true;
	}
	const auto Probe = MakeShared<FClingChainProbe>();
	AddCommand(new FFunctionLatentCommand([this, Probe] { return Probe->Poll(*this); }));
	return true;
}

#endif
