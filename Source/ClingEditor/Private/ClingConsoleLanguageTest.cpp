#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "ClingConsoleLanguage.h"
#include "Features/IModularFeatures.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingConsoleLanguageTest, "UECling.Integration.ConsoleLanguage",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingConsoleLanguageTest::RunTest(const FString&)
{
	FString Unsafe = TEXT("KeepMe");
	for (const TCHAR* Edit : {TEXT("#include \"../Outside.h\""), TEXT("#include \"Ok.h\"\nint Extra;"),
		TEXT("using namespace Hidden;"), TEXT("#include MACRO")})
		ClingConsoleAssist::InsertHeader(Unsafe, Edit);
	TestEqual(TEXT("Only literal header edits are accepted"), Unsafe, FString(TEXT("KeepMe")));
	if (!FApp::IsUnattended()) return true;

	const auto Providers = IModularFeatures::Get().GetModularFeatureImplementations<ICppLanguageServiceProvider>(
		ICppLanguageServiceProvider::FeatureName());
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestConsoleLanguage")))
	{
		if (FParse::Param(FCommandLine::Get(), TEXT("UEClingTestNoLanguage")))
			TestTrue(TEXT("No configured language provider"), Providers.IsEmpty() ||
				(Providers.Num() == 1 && !Providers[0]->IsAvailable()));
		return true;
	}
	if (!TestTrue(TEXT("One usable language service"), Providers.Num() == 1 && Providers[0]->IsAvailable())) return false;

	// A project-independent fixture outside the built-in header index. Only
	// background indexing of the separate translation unit can find the type.
	const FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("Automation/ClingConsole") /
		FGuid::NewGuid().ToString(EGuidFormats::Digits));
	const auto Write = [&Root](const TCHAR* File, const FString& Text)
	{
		return FFileHelper::SaveStringToFile(Text, *(Root / File), FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
	};
	const FString Index = Root / TEXT("Index.cpp");
	const FString Database = FString::Printf(TEXT("[{\"directory\":\"%s\",\"file\":\"%s\",")
		TEXT("\"arguments\":[\"clang++\",\"-std=c++20\",\"-I%s\",\"-c\",\"%s\"]}]"), *Root, *Index, *Root, *Index);
	if (!TestTrue(TEXT("Prepare isolated workspace"), IFileManager::Get().MakeDirectory(*Root, true) &&
		Write(TEXT("Gauge.hpp"), TEXT("#pragma once\nstruct FHiddenConsoleGauge { int Sum(int A, int B) const {return A+B;} };\n")) &&
		Write(TEXT("Index.cpp"), TEXT("#include \"Gauge.hpp\"\n")) &&
		Write(TEXT("compile_commands.json"), Database))) return false;

	struct FRun
	{
		TUniquePtr<ICppLanguageSession> Session;
		FClingConsoleLanguage Query;
		int32 Step = 0;
		double RetryAt = 0;
		bool bWaiting = false;
	};
	const auto Run = MakeShared<FRun>();
	Run->Session = Providers[0]->CreateSession(Root);
	if (!TestTrue(TEXT("Start an independent session"), Run->Session.IsValid())) return false;
	const double Deadline = FPlatformTime::Seconds() + 45;
	AddCommand(new FFunctionLatentCommand([this, Run, Root, Deadline]()
	{
		auto& Session = *Run->Session;
		Session.Tick();
		const double Now = FPlatformTime::Seconds();
		if (!Session.IsRunning() || Now > Deadline)
		{
			AddError(FString::Printf(TEXT("Console language step %d failed in %s"), Run->Step, *Root));
			return true;
		}
		if (!Session.IsReady() || Now < Run->RetryAt) return false;
		const FString Header = TEXT("#include \"Gauge.hpp\"\n");
		const FString Object = Header + TEXT("auto Gauge = FHiddenConsoleGauge{};\nGauge.");
		const FString Inputs[] = {TEXT("FHiddenConsoleGau"), Object + TEXT("Su"), Object + TEXT("Sum(40, ")};
		if (!Run->bWaiting)
		{
			if (Run->RetryAt == 0 && !TestTrue(TEXT("Prepare virtual command"), Run->Query.Prepare(Inputs[Run->Step]))) return true;
			Run->Query.Request(Session, Root);
			Run->bWaiting = true;
			return false;
		}
		if (!Run->Query.Poll(Session)) return false;
		TArray<FConsoleSuggestion> Rows;
		Run->Query.Suggest(&Session, Rows, true);
		const FString Expected[] = {Header + TEXT("FHiddenConsoleGauge"), Object + TEXT("Sum("), Inputs[2]};
		const bool bFound = Rows.ContainsByPredicate([&](const auto& Row)
		{
			return Row.Name.Equals(Expected[Run->Step], ESearchCase::CaseSensitive) &&
				(Run->Step != 2 || Run->Query.Signature().Active == TEXT("int B"));
		});
		Run->bWaiting = false;
		if (!bFound)
		{
			const double Delay = Run->Query.NextIndexRetryDelay();
			if (Delay <= 0)
			{
				AddError(FString::Printf(TEXT("No matching result for %s in %s"), *Inputs[Run->Step], *Root));
				return true;
			}
			Run->RetryAt = Now + Delay;
			return false;
		}
		Run->RetryAt = 0;
		AddInfo(FString::Printf(TEXT("Console language step %d passed"), Run->Step));
		return ++Run->Step == 3;
	}));
	return true;
}
#endif
