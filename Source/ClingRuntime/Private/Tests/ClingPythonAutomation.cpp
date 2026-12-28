#if WITH_EDITOR && WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "ClingPythonRuntime.h"
#include "ClingTypedBuildService.h"
#include "HAL/FileManager.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingPythonDiscoveryTest, "UECling.Compile.PythonDiscovery",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingPythonDiscoveryTest::RunTest(const FString&)
{
	const FString Empty = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / FGuid::NewGuid().ToString());
	const FString Paths = TEXT("relative;C:\\Users\\Example\\AppData\\Local\\Microsoft\\WindowsApps;\"D:\\Test Tools\"");
	const auto Found = ClingPython::Candidates({}, Empty, Paths);
	TestTrue(TEXT("Unversioned engine Python comes before PATH"),
		Found.Num() == 2 && Found[0].EndsWith(TEXT("/Python3/Win64/python.exe")) && Found[1] == TEXT("D:/Test Tools/python.exe"));
	TestTrue(TEXT("An explicit path cannot fall through to another installation"),
		ClingPython::Candidates(TEXT("D:/Absent/python.exe"), Empty, Paths).Num() == 1);
	TestFalse(TEXT("Windows app alias is never started"),
		ClingPython::IsExecutable(TEXT("C:/Users/Example/AppData/Local/Microsoft/WindowsApps/python.exe")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingPythonFallbackTest, "UECling.Compile.PythonFallback",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingPythonFallbackTest::RunTest(const FString&)
{
	if (!FApp::IsUnattended() || !FParse::Param(FCommandLine::Get(), TEXT("ClingPythonFallbackTest"))) return true;
	// The fixture has two Python installations. The first exits before claiming
	// its request. The second accepts it and counts a single execution.
	const FString Job = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/Tests") / Job);
	const FString Driver = Root / TEXT("accept.py");
	const FString Fixture =
		TEXT("from pathlib import Path\nimport sys, time\n")
		TEXT("session = Path(sys.argv[2])\n")
		TEXT("if not list(session.parent.glob('service-*/withdrawn')): sys.exit(2)\n")
		TEXT("request = session / 'request'\n")
		TEXT("while not request.exists(): time.sleep(.01)\n")
		TEXT("job = request.read_text(encoding='utf-8')\nrequest.unlink()\n")
		TEXT("with (session.parent / 'accepted').open('a', encoding='utf-8') as f: f.write(job)\n")
		TEXT("while not (session / 'stop').exists(): time.sleep(.01)\n");
	if (!IFileManager::Get().MakeDirectory(*Root, true) ||
		!FFileHelper::SaveStringToFile(Fixture, *Driver, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM)) return false;
	auto Service = MakeShared<FClingTypedBuildService>();
	FString Error;
	if (!TestTrue(TEXT("Start automatic search"), Service->Submit({}, Driver, Root, Job, true, Error))) return false;
	const FString Initial = Service->GetDirectory();
	AddCommand(new FFunctionLatentCommand([this, Service, Initial, Root, Job, Deadline = FPlatformTime::Seconds() + 15.]()
	{
		FString Reason, Accepted, Withdrawn;
		const auto State = Service->PollStartup(Reason);
		if (State != FClingTypedBuildService::EStartup::Failed && FPlatformTime::Seconds() < Deadline &&
			(State != FClingTypedBuildService::EStartup::Ready || !FPaths::FileExists(Root / TEXT("accepted")))) return false;
		Service->Stop();
		TestTrue(TEXT("Switched interpreter before acceptance"), State == FClingTypedBuildService::EStartup::Ready &&
			Service->GetDirectory() != Initial && FFileHelper::LoadFileToString(Withdrawn, *(Initial / TEXT("withdrawn"))) && Withdrawn == Job);
		TestTrue(TEXT("One execution of the original job"),
			FFileHelper::LoadFileToString(Accepted, *(Root / TEXT("accepted"))) && Accepted == Job);
		return true;
	}));
	return true;
}
#endif
