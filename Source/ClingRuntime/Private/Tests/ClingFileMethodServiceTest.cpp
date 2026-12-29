#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "ClingFileScriptWorkspace.h"
#include "ClingFunctionReload.h"
#include "Containers/ArrayView.h"
#include "Dom/JsonObject.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonReader.h"
#include "UObject/Class.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/StructOnScope.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"
#include "Windows/WindowsHWrapper.h"

namespace
{
// Requires the disposable Tools/ScriptCompiler/tests/fixtures/MethodServiceFixture.
// A call from a second file into the panel stays bound across every edit.
struct FClingMethodServiceProbe
{
	struct FEdit { int32 First, Second; };
	static constexpr FEdit Sequence[] = {
		{0, 1}, {11, 1}, {12, 1}, {13, 1}, {14, 4}, {11, 4}, {0, 1}, {15, 1}
	};
	static constexpr FEdit AfterRestart[] = {
		{15, 1}, {16, 1}, {17, 1}, {-1, 1}, {18, 1}, {15, 1}
	};
	const FString Leaf = FPaths::ProjectDir() / TEXT("MethodServiceFixture/MethodPanel.cpp");
	TStrongObjectPtr<UObject> Receiver;
	FString Previous;
	FString LastJob;
	FString LastSource;
	FString BaseDll;
	FString Republished;
	UClass* OriginalClass = nullptr;
	int32 Index = 0;
	bool bAfterRestart = false;
	TConstArrayView<FEdit> Steps() const
	{
		return bAfterRestart ? MakeConstArrayView(AfterRestart) : MakeConstArrayView(Sequence);
	}
	double Start = FPlatformTime::Seconds();

	static FString First(int32 N)
	{
		if (N < 0) return TEXT("return MissingPanelValue;");
		return N ? FString::Printf(TEXT("return PanelAdd<7>(2) + %d;"), N) : TEXT("return 10;");
	}

	static FString Second(int32 N)
	{
		return FString::Printf(TEXT("return First() + %d;"), N);
	}

	bool CheckImage(const ClingFileScripts::FStatus& Status)
	{
		FString Text;
		TSharedPtr<FJsonObject> Root;
		const TSharedPtr<FJsonObject>* Manifest = nullptr;
		const TSharedPtr<FJsonObject>* Links = nullptr;
		const TSharedPtr<FJsonObject>* Link = nullptr;
		FString Dll;
		int32 Version = 0;
		if (!FFileHelper::LoadFileToString(Text, *(FPaths::GetPath(Status.LogPath) / TEXT("result.json"))) ||
			!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Root) || !Root ||
			!Root->TryGetObjectField(TEXT("function_reload"), Manifest) ||
			!(*Manifest)->TryGetNumberField(TEXT("version"), Version) ||
			!Root->TryGetObjectField(TEXT("links"), Links) || (*Links)->Values.Num() != 1 ||
			!(*Links)->Values.CreateConstIterator().Value()->TryGetObject(Link) ||
			!(*Link)->TryGetStringField(TEXT("dll"), Dll)) return false;
		// On restart the first edit can establish a new base if the old
		// process is gone. Subsequent edits in that scope must stay on it.
		if (Index == 0 || (bAfterRestart && Index == 1 && Version == 1)) BaseDll = Dll;
		const bool bBase = bAfterRestart ? (Index == 1 && Version == 1) :
			(!Steps()[Index].First && Steps()[Index].Second == 1);
		if (Dll != BaseDll || Dll.IsEmpty() || Version != (bBase ? 1 : 2) ||
			(*Link)->HasField(TEXT("changes")) == bBase) return false;
		if (Index == 5 && !Republished.IsEmpty())
		{
			// There are no in-flight script calls in this fixture.
			if (::GetModuleHandleW(*Republished)) return false;
		}
		if (Index != 4) return true;
		// A restarted compiler can deliver the very same cached delta again.
		// Retiring the previous revision must neither unmap it nor leak it.
		if (!(*Link)->TryGetStringField(TEXT("changes"), Republished)) return false;
		Republished = FPaths::ConvertRelativePathToFull(Republished);
		void* Existing = ::GetModuleHandleW(*Republished);
		ClingFileScripts::Functions::FPlan Repeat;
		FString Error;
		void* Owned = nullptr;
		if (!Existing || !Repeat.Read(*Root, Dll, true, Error) || !Repeat.bFunctionsOnly ||
			!Repeat.Load(Owned)) return false;
		if (Owned != Existing || !Repeat.Bind(Owned, Error))
		{
			if (Owned) FPlatformProcess::FreeDllHandle(Owned);
			return false;
		}
		Repeat.Commit();
		return ::GetModuleHandleW(*Republished) == Existing;
	}

	bool Poll(FAutomationTestBase& Test)
	{
		const auto Status = ClingFileScripts::GetStatus();
		const double Elapsed = FPlatformTime::Seconds() - Start;
		if (Elapsed <= 180 && (Status.JobId.IsEmpty() || Status.JobId == LastJob)) return false;
		const auto Current = Steps()[Index];
		const bool bReject = Current.First < 0;
		const bool bFailure = Status.Phase == TEXT("build_failed");
		if (Elapsed > 180 || (Status.Phase.EndsWith(TEXT("failed")) && !(bReject && bFailure)) ||
			Status.Phase.EndsWith(TEXT("required")))
		{
			Test.AddError(FString::Printf(TEXT("Method edit %d stopped at %s (%s) %s"), Index,
				*Status.Phase, *Status.LogPath, *Status.Message));
			return true;
		}
		if (Status.Phase != TEXT("active") && !bFailure) return false;
		if (!Test.TestTrue(TEXT("Only the invalid edit fails and preserves the live generation"),
			bFailure == bReject && (Status.ActiveGeneration == Previous) == bReject)) return true;
		const FString Path = FString::Printf(TEXT("/Script/%sScripts.MethodCounter"), FApp::GetProjectName());
		UClass* Type = FindObjectSafe<UClass>(nullptr, *Path);
		UFunction* Fn = Type ? Type->FindFunctionByName(TEXT("Compute")) : nullptr;
		auto* Value = Type ? FindFProperty<FIntProperty>(Type, TEXT("Value")) : nullptr;
		auto* Delta = Fn ? FindFProperty<FIntProperty>(Fn, TEXT("Delta")) : nullptr;
		auto* Ret = Fn ? CastField<FIntProperty>(Fn->GetReturnProperty()) : nullptr;
		if (!Test.TestTrue(TEXT("Reflected caller and parameters exist"), Value && Delta && Ret)) return true;
		if (Index == 0)
		{
			OriginalClass = Type;
			Receiver.Reset(NewObject<UObject>(GetTransientPackage(), Type));
			Value->SetPropertyValue_InContainer(Receiver.Get(), 41);
		}
		if (!Test.TestTrue(TEXT("Same class and live object"), Receiver.IsValid() &&
			Type == OriginalClass && Receiver->GetClass() == Type)) return true;
		FStructOnScope Args(Fn);
		Delta->SetPropertyValue_InContainer(Args.GetStructMemory(), 5);
		Receiver->ProcessEvent(Fn, Args.GetStructMemory());
		const int32 Actual = Ret->GetPropertyValue_InContainer(Args.GetStructMemory());
		const FEdit Valid = bReject ? Steps()[Index - 1] : Current;
		const int32 Expected = 46 + (Valid.First ? 9 + Valid.First : 10) + Valid.Second;
		UE_LOG(LogTemp, Display, TEXT("MethodFixture step=%d value=%d elapsed_ms=%.3f job=%s log=%s"),
			Index, Actual, 1000 * Elapsed, *Status.JobId, *Status.LogPath);
		if (!Test.TestEqual(TEXT("Current method and unchanged caller"), Actual, Expected) ||
			(!bReject && !Test.TestTrue(TEXT("Expected base and complete delta"), CheckImage(Status)))) return true;
		if (Index == 4)
		{
			Receiver->ProcessEvent(Fn, Args.GetStructMemory());
			if (!Test.TestEqual(TEXT("Replacing the same code image keeps the current call valid"),
				Ret->GetPropertyValue_InContainer(Args.GetStructMemory()), Expected)) return true;
		}
		if (Index + 1 == Steps().Num()) return true;
		FString Source;
		if (!Test.TestTrue(TEXT("Only edit the disposable panel"), FFileHelper::LoadFileToString(Source, *Leaf) &&
			Source.Contains(TEXT("struct FFixturePanel")) && Source.Contains(First(Current.First)) &&
			Source.Contains(Second(Current.Second)) && (!Index || Source == LastSource))) return true;
		const auto Next = Steps()[++Index];
		LastSource = Source.Replace(*First(Current.First), *First(Next.First))
			.Replace(*Second(Current.Second), *Second(Next.Second));
		Previous = Status.ActiveGeneration;
		LastJob = Status.JobId;
		Start = FPlatformTime::Seconds();
		return !Test.TestTrue(TEXT("Save panel"), FFileHelper::SaveStringToFile(LastSource, *Leaf,
			FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM));
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingFileMethodServiceTest, "UECling.FileScripts.MethodService",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingFileMethodServiceTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestFileMethods")))
	{
		AddInfo(TEXT("Requires the disposable MethodServiceFixture and -UEClingTestFileMethods."));
		return true;
	}
	if (!TestTrue(TEXT("Fixture and method selector"), ClingFileScripts::SourceDirectory() == TEXT("MethodServiceFixture") &&
		FPlatformMisc::GetEnvironmentVariable(TEXT("UECLING_METHOD_SOURCE")) == TEXT("MethodPanel.cpp"))) return false;
	const auto Probe = MakeShared<FClingMethodServiceProbe>();
	Probe->bAfterRestart = FParse::Param(FCommandLine::Get(), TEXT("UEClingTestFileMethodsRestore"));
	AddCommand(new FFunctionLatentCommand([this, Probe] { return Probe->Poll(*this); }));
	return true;
}
#endif
