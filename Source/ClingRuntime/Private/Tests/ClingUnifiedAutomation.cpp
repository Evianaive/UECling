#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "ClingFileScriptCompiler.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingInterpreterSession.h"
#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingUnifiedNotebookTest, "UECling.Integration.AdoptedModules",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingUnifiedNotebookTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestUnified")))
	{
		AddInfo(TEXT("Use -UEClingTestUnified with a disposable typed script using UserWidget.h."));
		return true;
	}
	const double Deadline = FPlatformTime::Seconds() + 300.0;
	AddCommand(new FFunctionLatentCommand([this, Deadline]()
	{
		const auto Status = ClingFileScripts::GetStatus();
		if (Status.Phase != TEXT("active"))
		{
			if (FPlatformTime::Seconds() < Deadline && (Status.Phase == TEXT("queued") || Status.Phase == TEXT("building")))
			{
				return false;
			}
			AddError(Status.Message + TEXT(" ") + Status.LogPath);
			return true;
		}
		ClingFileScripts::FNotebookEnvironment Environment;
		if (!TestTrue(TEXT("The adopted environment includes UMG"),
			ClingFileScripts::GetNotebookEnvironment(Environment) && Environment.Modules.ContainsByPredicate(
				[](const FString& Path) { return Path.Contains(TEXT("UEUMG-")); })))
		{
			return true;
		}
		FString Error;
		auto Open = [&]() { return FClingInterpreterSession::Create(EClingInterpreterBackend::ExternalWorker, TEXT("Default"), Error); };
		auto First = Open();
		if (!First.IsValid())
		{
			AddError(Error);
			return true;
		}
		auto Cell = [this, &First](const TCHAR* Source)
		{
			auto Result = First.Process(Source);
			if (!Result.bSuccess)
			{
				AddError(Result.Diagnostics);
			}
			return Result.bSuccess;
		};
		// Import CoreUObject directly before UMG imports it transitively.
		if (!Cell(TEXT("#include \"UObject/Object.h\"\n#include \"Blueprint/UserWidget.h\"\n"
			"template<class T> T ClingDouble(T V) { return V + V; }\n"
			"int ClingBase() { return GetDefault<UUserWidget>()->GetWidgetFromName(NAME_None) == nullptr ? 21 : -1; }\n")) ||
			!Cell(TEXT("int ClingNext() { return ClingDouble(ClingBase()); }\n")))
		{
			return true;
		}
		int64 Value = 0;
		if (!First.EvaluateInteger(TEXT("ClingNext()"), Value, Error))
		{
			AddError(Error);
			return true;
		}
		TestEqual(TEXT("The next cell can call the first cell and a template"), Value, int64(42));
		const auto Scope = First.GetScope(TEXT("UUserWidget"), Error);
		TestTrue(TEXT("UMG scope handle"), Scope.IsValid());
		TestEqual(TEXT("Native type name"), First.GetName(Scope, Error), FString(TEXT("UUserWidget")));
		auto Second = Open();
		if (!Second.IsValid())
		{
			AddError(Error);
			return true;
		}
		TestTrue(TEXT("Distinct Notebook sessions"), First.GetId() != Second.GetId());
		TestTrue(TEXT("A foreign handle must not resolve"), Second.GetName(Scope, Error).IsEmpty() && !Error.IsEmpty());
		int64 Other = 0;
		if (!Second.EvaluateInteger(TEXT("6 * 7"), Other, Error))
		{
			AddError(Error);
		}
		TestEqual(TEXT("The second clone has working code generation"), Other, int64(42));
		AddInfo(FString::Printf(TEXT("Shared environment %s with %d PCMs, Notebook results %lld and %lld"),
			*Environment.Identity, Environment.Modules.Num(), Value, Other));
		return true;
	}));
	return true;
}

#endif
