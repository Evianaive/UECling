#include "ClingCompileTimeline.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "ClingCompileTrace.h"
#include "Dom/JsonObject.h"
#include "Framework/Docking/TabManager.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/ScopeExit.h"
#include "Serialization/JsonSerializer.h"
#include "Widgets/Docking/SDockTab.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingCompileTimelineTest, "UECling.Compile.Timeline",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingCompileTimelineTest::RunTest(const FString&)
{
	ClingCompileTimeline::FHistory History;
	TArray<TSharedPtr<FString>> Jobs;
	History.Update(Jobs);
	TestTrue(TEXT("No phantom selection"), History.Selected.IsEmpty());
	Jobs.Add(MakeShared<FString>(TEXT("A")));
	History.Update(Jobs);
	TestEqual(TEXT("Follow first job"), History.Selected, FString(TEXT("A")));
	History.Pin(History.Selected);
	Jobs.Insert(MakeShared<FString>(TEXT("B")), 0);
	History.Update(Jobs);
	TestEqual(TEXT("A later save cannot move a pin"), History.Selected, FString(TEXT("A")));
	History.bFollow = true;
	History.Update(Jobs);
	TestEqual(TEXT("Resume following"), History.Selected, FString(TEXT("B")));

	FClingCompileTrace Trace(TEXT("Automation"), TEXT("Compile timeline"), TEXT("Compile > Adopt"));
	const FString Directory = Trace.GetDirectory();
	if (!TestFalse(TEXT("Created trace folder"), Directory.IsEmpty())) return false;
	const FString File = Directory / TEXT("events.jsonl");
	ON_SCOPE_EXIT
	{
		// Only remove our one test stream, never recurse through a project directory.
		IFileManager::Get().Delete(*File);
		IFileManager::Get().DeleteDirectory(*Directory, false, false);
	};
	ClingCompileTimeline::FRecord Record;
	Trace.Step(TEXT("Build service"));
	Trace.ServiceStep(TEXT("compile"), 2);
	Trace.ServiceStep(TEXT("compile"), 15); // Simulate a missing PCM notification.
	auto Result = MakeShared<FJsonObject>();
	Result->SetNumberField(TEXT("elapsed_ms"), 51);
	Result->SetStringField(TEXT("job"), TEXT("unrelated"));
	Trace.ServiceResult(Result);
	if (!TestTrue(TEXT("Read live record"), Record.Read(Directory))) return false;
	TestTrue(TEXT("Current session is running"), Record.IsRunning());
	TestEqual(TEXT("One job"), Record.Id, Trace.GetId());
	TestEqual(TEXT("Reject other job's time"), Record.ServiceMs, -1.);
	TestEqual(TEXT("Two live service markers"), Record.Service.Num(), 2);

	const FName TabId(TEXT("UEClingCompileTimeline"));
	auto Tabs = FGlobalTabmanager::Get();
	TestTrue(TEXT("Dockable timeline registered"), Tabs->HasTabSpawner(TabId));
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingTimelineTabTest")) && !Tabs->FindExistingLiveTab(TabId))
	{
		ClingCompileTimeline::Open();
		auto Live = Tabs->FindExistingLiveTab(TabId);
		if (TestTrue(TEXT("Open the timeline while a job is running"), Live.IsValid()))
		{
			TestTrue(TEXT("Timeline is a nomad tab"), Live->GetTabRole() == ETabRole::NomadTab);
			Live->RequestCloseTab();
		}
	}

	FString Snapshot;
	if (!FFileHelper::LoadFileToString(Snapshot, *File)) return false;
	Snapshot = Snapshot.Replace(*FClingCompileTrace::Session(), TEXT("old-session"));
	TestTrue(TEXT("Ignore partial tail"), Record.Parse(Directory, Snapshot + TEXT("{\"event\":\"en")));
	TestEqual(TEXT("Previous session is interrupted"), Record.State, FString(TEXT("interrupted")));
	TestFalse(TEXT("Reject another folder"), Record.Parse(Directory + TEXT("x"), Snapshot));

	TSharedPtr<FJsonObject> Complete;
	const FString Payload = TEXT("{\"elapsed_ms\":51,\"progress\":[{\"stage\":\"compile\",\"ms\":2},")
		TEXT("{\"stage\":\"pcm\",\"ms\":5},{\"stage\":\"compile\",\"ms\":15}],")
		TEXT("\"built_actions\":[\"one\"],\"pcm_cache\":{\"created\":[\"a\"],\"cached\":[\"b\",\"c\"]}}");
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Payload), Complete)) return false;
	Complete->SetStringField(TEXT("job"), Trace.GetId());
	Trace.ServiceResult(Complete.ToSharedRef());
	Trace.Step(TEXT("Adopt"));
	Trace.Finish(TEXT("active"));
	Trace.Finish(TEXT("failed"));
	Trace.Step(TEXT("late"));
	if (!TestTrue(TEXT("Read completed record"), Record.Read(Directory))) return false;
	TestEqual(TEXT("One terminal state"), Record.State, FString(TEXT("active")));
	TestEqual(TEXT("Only editor markers"), Record.Editor.Num(), 2);
	TestEqual(TEXT("No duplicated service markers"), Record.Service.Num(), 3);
	if (Record.Service.Num() == 3)
	{
		TestEqual(TEXT("Recover missed PCM progress"), Record.Service[1].Label, FString(TEXT("pcm")));
		TestEqual(TEXT("PCM interval"), Record.Service[2].Ms - Record.Service[1].Ms, 10.);
	}
	TestEqual(TEXT("Independent service clock"), Record.ServiceMs, 51.);
	TestEqual(TEXT("Created"), Record.Created, 1);
	TestEqual(TEXT("Reused"), Record.Cached, 2);
	TestEqual(TEXT("Built"), Record.Actions, 1);

	// A failed link and retry must stay distinct. Workers that lack a
	// successful internal timer must never be credited the whole round trip.
	FClingCompileTrace Links(TEXT("Automation"), TEXT("Link timing"), TEXT("Link > Retry > Link"));
	ON_SCOPE_EXIT
	{
		IFileManager::Get().Delete(*(Links.GetDirectory() / TEXT("events.jsonl")));
		IFileManager::Get().DeleteDirectory(*Links.GetDirectory(), false, false);
	};
	Links.Step(TEXT("Link"));
	auto Failure = MakeShared<FJsonObject>();
	Failure->SetNumberField(TEXT("link_roundtrip_ms"), 125.);
	Links.Step(TEXT("Handle link failure"), Failure);
	Links.Step(TEXT("Retry optional headers as text"));
	Links.Step(TEXT("Link"));
	Links.ServiceStep(TEXT("compile"), 0.);
	if (!TestTrue(TEXT("Read live retry"), Record.Read(Links.GetDirectory()) && Record.Editor.Num() == 4)) return false;
	TestTrue(TEXT("Missing LLD time remains unknown"), Record.Editor[0].LinkSummary().Contains(TEXT("LLD —")));
	TestTrue(TEXT("No stale details on the next live attempt"), Record.Editor[3].LinkSummary().IsEmpty());
	auto Timing = MakeShared<FJsonObject>();
	Timing->SetNumberField(TEXT("marker_ms"), 30.);
	Timing->SetNumberField(TEXT("link_roundtrip_ms"), 8100.);
	Timing->SetNumberField(TEXT("link_ms"), 120.);
	Timing->SetNumberField(TEXT("dispatch_ms"), 15.);
	Timing->SetNumberField(TEXT("lock_ms"), 7800.);
	Timing->SetNumberField(TEXT("launch_ms"), 25.);
	Timing->SetBoolField(TEXT("launched"), true);
	Timing->SetNumberField(TEXT("library_count"), 20);
	Links.Step(TEXT("Commit artifact"), Timing);
	Links.Finish();
	if (!TestTrue(TEXT("Details do not add a second timing lane"),
		Record.Read(Links.GetDirectory()) && Record.Editor.Num() == 5 && Record.Service.Num() == 1)) return false;
	const FString Summary = Record.Editor[3].LinkSummary();
	TestTrue(TEXT("LLD, contention and remainder are distinct"), Summary.Contains(TEXT("LLD 120.00 ms")) &&
		Summary.Contains(TEXT("7.800 s")) && Summary.Contains(TEXT("140.00 ms")));
	TestTrue(TEXT("Trace write is outside the request"), Summary.Contains(TEXT("30.00 ms")));
	TestTrue(TEXT("Commit has no duplicated link time"), Record.Editor[4].LinkSummary().IsEmpty());
	return true;
}
#endif
