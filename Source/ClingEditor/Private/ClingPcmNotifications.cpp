#include "ClingPcmNotifications.h"

#if PLATFORM_WINDOWS
#include "ClingCompileTimeline.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingPcmPreparation.h"
#include "Containers/Ticker.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Notifications/NotificationManager.h"
#include "Internationalization/Culture.h"
#include "Internationalization/Internationalization.h"
#include "Misc/App.h"
#include "Misc/CoreMisc.h"
#include "ToolMenuSection.h"
#include "Widgets/Notifications/SNotificationList.h"
#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "HAL/PlatformMisc.h"
#include "Misc/CommandLine.h"
#include "Misc/Paths.h"
#endif

#define LOCTEXT_NAMESPACE "ClingPcmNotifications"
namespace ClingPcmNotifications
{
namespace
{
using ClingPcm::EQueue;
using ClingPcm::EPhase;
using ClingPcm::EOffer;
using ClingPcm::FActivity;

bool Chinese()
{
	return FInternationalization::Get().GetCurrentLanguage()->GetTwoLetterISOLanguageName() == TEXT("zh");
}

FText PrebuildLabel()
{
	return Chinese() ? INVTEXT("预构建编辑器 PCM") : LOCTEXT("Prebuild", "Prebuild Editor PCM");
}

FText PrebuildTip()
{
	return Chinese() ? INVTEXT("在后台检查并构建 Notebook 和脚本蓝图常用的 UE 模块，无需创建脚本。需要 Win64 编辑器目标的编译信息。") :
		LOCTEXT("PrebuildTip", "Check and build common UE modules for Notebook and Script Blueprint in the background. Requires a built Win64 Editor target, no script files needed.");
}

FText Details(const FActivity& Activity, EQueue Queue)
{
	const bool Zh = Chinese();
	if (Queue == EQueue::Imports)
	{
		if (Activity.Phase == EPhase::Failed)
			return FText::Format(Zh ? INVTEXT("{0} 未通过预构建。仍可使用文本头文件编译。") :
				LOCTEXT("ImportFailed", "{0} could not be prebuilt. Textual includes are still available."),
				FText::FromString(Activity.Error.Left(96)));
		if (Activity.Phase == EPhase::Ready)
			return Zh ? INVTEXT("下一次编译会自动复用兼容的模块。") :
				LOCTEXT("ImportReady", "Compatible modules will be reused on the next compile.");
		return FText::Format(Zh ? INVTEXT("正在后台准备 {0}。可以继续编辑和编译。") :
			LOCTEXT("ImportProgress", "Preparing {0} in the background. You can keep editing and compiling."),
			FText::FromString(Activity.ActiveModules.Left(96)));
	}
	switch (Activity.Phase)
	{
	case EPhase::Checking:
		return Zh ? INVTEXT("正在检查依赖和本地缓存。已有的兼容模块会直接复用。") :
			LOCTEXT("Checking", "Checking dependencies and the local cache. Compatible modules will be reused.");
	case EPhase::Building:
		if (!Activity.ActiveModules.IsEmpty())
			return FText::Format(Zh ? INVTEXT("正在处理 {0}。首次构建可能需要几十秒，写入后还会校验。") :
				LOCTEXT("Modules", "Processing {0}. The first build can take a minute, including verification."),
				FText::FromString(Activity.ActiveModules.Left(96)));
		return Zh ? INVTEXT("首次构建可能需要几十秒。计数显示已写入的模块，完成后还会校验。") :
			LOCTEXT("Building", "The first build can take a minute. Modules are verified after they are written.");
	case EPhase::Verifying:
		if (Queue == EQueue::Scripts)
			return Zh ? INVTEXT("正在验证模块并继续编译脚本。") : LOCTEXT("Scripts", "Checking modules and continuing the script build.");
		return Zh ? INVTEXT("正在校验模块和编辑器编译配置。") : LOCTEXT("Verifying", "Validating modules and Editor settings.");
	case EPhase::Ready:
		if (Queue == EQueue::Scripts)
			return Zh ? INVTEXT("脚本依赖的模块已就绪。") : LOCTEXT("ScriptsReady", "Modules for this script build are ready.");
		return Activity.bBuilt
			? (Zh ? INVTEXT("Notebook 和脚本蓝图现在可以复用这些模块。") : LOCTEXT("Ready", "Notebook and Script Blueprint can now reuse these modules."))
			: (Zh ? INVTEXT("已有缓存通过校验，无需重新构建。") : LOCTEXT("Reused", "The existing cache passed validation. No rebuild needed."));
	case EPhase::Failed:
		return FText::FromString(Activity.Error.Left(240));
	default: return FText::GetEmpty();
	}
}

FTSTicker::FDelegateHandle Ticker;
FDelegateHandle BuildStatusChanged;
FString PendingServiceIssue;
bool bFileServiceIssue = false;
TWeakPtr<SNotificationItem> Offer;
bool bChecked = false;
double OfferAfter = 0;

void DismissOffer()
{
	bChecked = true;
	bFileServiceIssue = false;
	if (const auto Item = Offer.Pin()) Item->Fadeout();
	Offer.Reset();
}

void ObserveFileStatus()
{
	const auto Status = ClingFileScripts::GetStatus();
	PendingServiceIssue = (Status.Phase == TEXT("configuration_required") && Status.BuildStage == TEXT("service"))
		? Status.Message : FString();
	if (bFileServiceIssue && PendingServiceIssue.IsEmpty()) DismissOffer();
	if (Offer.IsValid() && Status.Phase == TEXT("active") &&
		ClingPcm::StartupOffer() == EOffer::None) DismissOffer();
}

void StartPrebuild()
{
	DismissOffer();
	ClingPcm::Prebuild();
}

void ShowOffer(EOffer Action, const FString& ServiceIssue = {})
{
	if (Action == EOffer::None) return;
	const bool Zh = Chinese();
	const bool bBuildable = Action == EOffer::Prebuild;
	FText Title;
	if (bBuildable)
		Title = Zh ? INVTEXT("UECling  ·  尚未找到编辑器 PCM") : LOCTEXT("Missing", "UECling  ·  Editor PCM cache not found");
	else if (Action == EOffer::Python)
		Title = Zh ? INVTEXT("UECling  ·  脚本编译服务不可用") : LOCTEXT("NoPython", "UECling  ·  Script build service unavailable");
	else
		Title = Zh ? INVTEXT("UECling  ·  缺少编辑器目标编译信息") : LOCTEXT("NoTarget", "UECling  ·  Editor target information missing");
	FNotificationInfo Info(Title);
	if (bBuildable)
	{
		Info.SubText = Zh
			? INVTEXT("建议先在后台构建常用 UE 模块，减少首次编译的等待。也可稍后通过「工具 → UECling」启动。")
			: LOCTEXT("MissingInfo", "Prepare common UE modules in the background to shorten your first compile. You can also do this later from Tools → UECling.");
		Info.ButtonDetails.Emplace(Zh ? INVTEXT("立即预构建") : LOCTEXT("Now", "Prebuild now"), PrebuildTip(), FSimpleDelegate::CreateStatic(&StartPrebuild));
	}
	else if (Action == EOffer::Python)
	{
		Info.SubText = ServiceIssue.IsEmpty()
			? (Zh ? INVTEXT("未找到 Python 3.11 或更新版本。请检查引擎自带的 Python，或将 UECLING_PYTHON 设为 python.exe 的完整路径并重新启动编辑器。") :
				LOCTEXT("MissingPython", "Python 3.11+ not found. Check the engine Python or set UECLING_PYTHON to the full path of python.exe and restart the Editor."))
			: FText::FromString(ServiceIssue.Left(280));
	}
	else
	{
		Info.SubText = Zh
			? INVTEXT("请先构建当前工程的 Win64 Editor 目标，生成 ModuleBuildInfos.json。然后在「工具 → UECling」中预构建编辑器 PCM。")
			: LOCTEXT("NoTargetInfo", "Build this project's Win64 Editor target to export ModuleBuildInfos.json. Then choose Prebuild Editor PCM under Tools → UECling.");
	}
	Info.bUseThrobber = false;
	Info.bUseSuccessFailIcons = false;
	Info.bUseLargeFont = false;
	Info.bFireAndForget = false;
	Info.WidthOverride = 390;
	Info.DefaultState = SNotificationItem::CS_Pending;
	const FText CloseLabel = bBuildable ? (Zh ? INVTEXT("稍后") : LOCTEXT("Later", "Later")) :
		(Zh ? INVTEXT("知道了") : LOCTEXT("OK", "OK"));
	Info.ButtonDetails.Emplace(CloseLabel, FText::GetEmpty(), FSimpleDelegate::CreateStatic(&DismissOffer));
	bFileServiceIssue = !ServiceIssue.IsEmpty();
	Offer = FSlateNotificationManager::Get().AddNotification(Info);
}

struct FToast
{
	TWeakPtr<SNotificationItem> Pending;
	FString Job;
	bool bFinished = false;

	void Close()
	{
		if (const auto Item = Pending.Pin()) Item->Fadeout();
		Pending.Reset();
	}

	void Update(EQueue Queue, const FActivity& Activity, double Now)
	{
		if (Activity.Job != Job)
		{
			Close();
			Job = Activity.Job;
			bFinished = false;
		}
		if (bFinished || Job.IsEmpty()) return;
		if (Activity.Phase == EPhase::Cancelled) { Close(); bFinished = true; return; }
		auto Item = Pending.Pin();
		if (!Item && !Activity.ShouldShow(Now)) return;
		const FText Title = Activity.Describe(Queue, Now);
		if (!Item)
		{
			FNotificationInfo Info(Title);
			Info.bFireAndForget = false;
			Info.bUseLargeFont = false;
			Info.WidthOverride = 390;
			Info.DefaultState = SNotificationItem::CS_Pending;
			Info.Hyperlink = FSimpleDelegate::CreateStatic(&ClingCompileTimeline::Open);
			Info.HyperlinkText = Chinese() ? INVTEXT("编译时间线") : LOCTEXT("Timeline", "Compile Timeline");
			Item = FSlateNotificationManager::Get().AddNotification(Info);
			if (!Item) return;
			Pending = Item;
		}
		Item->SetText(Title);
		Item->SetSubText(Details(Activity, Queue));
		if (!Activity.IsActive())
		{
			const bool bFailed = Activity.Phase == EPhase::Failed;
			Item->SetCompletionState(bFailed ? SNotificationItem::CS_Fail : SNotificationItem::CS_Success);
			Item->SetExpireDuration(bFailed ? 10.f : 3.f);
			Item->ExpireAndFadeout();
			Pending.Reset();
			bFinished = true;
		}
	}
};

FToast Editor, Scripts, Imports;

bool Tick(float)
{
	if (IsEngineExitRequested()) return false;
	if (!GIsRunning || GIsInitialLoad || !FSlateApplication::IsInitialized() || GIsSlowTask) return true;
	const double Now = FPlatformTime::Seconds();
	if (!PendingServiceIssue.IsEmpty())
	{
		DismissOffer();
		ShowOffer(EOffer::Python, PendingServiceIssue);
		PendingServiceIssue.Reset();
	}
	const auto Native = ClingPcm::PollNotification(EQueue::Editor);
	const auto Files = ClingPcm::PollNotification(EQueue::Scripts);
	if (Native.Phase != EPhase::Idle || Files.IsActive())
	{
		if (!bFileServiceIssue && (!bChecked || Offer.IsValid())) DismissOffer();
	}
	else if (!bChecked && Now >= OfferAfter)
	{
		// Let the initial file package publish a compatible environment first.
		const auto Phase = ClingFileScripts::GetStatus().Phase;
		if (Phase == TEXT("building") || Phase == TEXT("queued")) return true;
		bChecked = true;
		ShowOffer(ClingPcm::StartupOffer());
	}
	Editor.Update(EQueue::Editor, Native, Now);
	Scripts.Update(EQueue::Scripts, Files, Now);
	Imports.Update(EQueue::Imports, ClingPcm::PollNotification(EQueue::Imports), Now);
	return true;
}
}

void AddMenuEntry(FToolMenuSection& Section)
{
	Section.AddMenuEntry("UEClingPrebuildPCM", PrebuildLabel(), PrebuildTip(), FSlateIcon(),
		FUIAction(FExecuteAction::CreateStatic(&StartPrebuild), FCanExecuteAction::CreateStatic(&ClingPcm::CanPrebuild)));
}

void Startup()
{
	if (IsRunningCommandlet() || FApp::IsUnattended() || !GIsEditor) return;
	bChecked = false;
	OfferAfter = FPlatformTime::Seconds() + 3;
	// A package restored without a writer can satisfy a still-open offer.
	BuildStatusChanged = ClingFileScripts::OnBuildStatusChanged().AddStatic(&ObserveFileStatus);
	ObserveFileStatus();
	Ticker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateStatic(&Tick), .25f);
}

void Shutdown()
{
	if (BuildStatusChanged.IsValid())
	{
		ClingFileScripts::OnBuildStatusChanged().Remove(BuildStatusChanged);
		BuildStatusChanged.Reset();
	}
	FTSTicker::RemoveTicker(Ticker);
	Ticker.Reset();
	DismissOffer();
	Editor.Close();
	Scripts.Close();
	Imports.Close();
}

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingPcmFeedbackTest, "UECling.Compile.PCMNotifications",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingPcmFeedbackTest::RunTest(const FString&)
{
	FActivity Sample;
	Sample.Started = 2.;
	TestFalse(TEXT("No work"), Sample.ShouldShow(100.));
	Sample.Phase = EPhase::Checking;
	TestFalse(TEXT("Quick automatic cache checks are quiet"), Sample.ShouldShow(2.1));
	TestTrue(TEXT("Long checks are visible"), Sample.ShouldShow(4.));
	Sample.bExplicit = true;
	TestTrue(TEXT("Explicit action gives feedback immediately"), Sample.ShouldShow(2.1));
	Sample.bExplicit = false;
	Sample.bBuilt = true;
	Sample.Phase = EPhase::Building;
	Sample.Written = 2;
	Sample.Planned = 8;
	Sample.ActiveModules = TEXT("UECore");
	TestTrue(TEXT("Active modules are visible even during a long write"),
		Details(Sample, EQueue::Editor).ToString().Contains(TEXT("UECore")));
	TestTrue(TEXT("Writer does not need to wait for the slow check threshold"), Sample.ShouldShow(2.1));
	const FString Title = Sample.Describe(EQueue::Scripts, 67.).ToString();
	TestTrue(TEXT("Actual module count and elapsed time"), Title.Contains(TEXT("2/8")) && Title.Contains(TEXT("1:05")));
	Sample.Batch = 3;
	TestTrue(TEXT("A second group is distinguishable from restarting the first"),
		Sample.Describe(EQueue::Scripts, 4.).ToString().Contains(TEXT("3")));
	Sample.Planned = 0;
	TestFalse(TEXT("An implicit map has no invented denominator"), Sample.Describe(EQueue::Scripts, 4.).ToString().Contains(TEXT("/0")));
	Sample.Phase = EPhase::Ready;
	TestTrue(TEXT("Even a writer completing between two ticks is visible"), Sample.ShouldShow(2.1));
	Sample.bBuilt = false;
	TestFalse(TEXT("Automatic cache hit"), Sample.ShouldShow(100.));
	Sample.Phase = EPhase::Failed;
	TestTrue(TEXT("Failed validation is visible"), Sample.ShouldShow(2.1));
	Sample.Phase = EPhase::Cancelled;
	TestFalse(TEXT("Superseded requests are dismissed"), Sample.ShouldShow(100.));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingPcmFileOfferTest, "UECling.Compile.PCMFileOffer",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingPcmFileOfferTest::RunTest(const FString&)
{
	if (!FApp::IsUnattended() || !FParse::Param(FCommandLine::Get(), TEXT("ClingPcmFileOfferTest"))) return true;
	// An explicit UMG file fixture can satisfy the default consumer even when
	// the independent Editor surface has never been built.
	if (!TestTrue(TEXT("Native preparation available"), ClingPcm::CanPrebuild()) ||
		!TestFalse(TEXT("Use a project without an independent Editor cache"),
			FPaths::FileExists(FPaths::ProjectSavedDir() / TEXT("UECling/NativeEditor/Win64_Editor/cache/obj-EditorSurface/current.json")))) return false;
	ShowOffer(EOffer::Prebuild);
	if (!TestTrue(TEXT("Initial offer"), Offer.IsValid())) return false;
	AddCommand(new FFunctionLatentCommand([this, Deadline = FPlatformTime::Seconds() + 240.]()
	{
		const auto Status = ClingFileScripts::GetStatus();
		if (Status.Phase != TEXT("active") && FPlatformTime::Seconds() < Deadline &&
			(Status.Phase == TEXT("queued") || Status.Phase == TEXT("building"))) return false;
		TestTrue(TEXT("Compatible file package active"), Status.Phase == TEXT("active"));
		ObserveFileStatus();
		TestFalse(TEXT("Adopted file modules dismiss a stale offer"), Offer.IsValid());
		TestTrue(TEXT("No independent request"), ClingPcm::GetActivity(EQueue::Editor).Phase == EPhase::Idle);
		DismissOffer();
		return true;
	}));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingPythonFailureTest, "UECling.Compile.PythonUnavailable",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingPythonFailureTest::RunTest(const FString&)
{
	// Opt-in only. Set an unusable UECLING_PYTHON in the disposable Editor process.
	if (!FApp::IsUnattended() || !FParse::Param(FCommandLine::Get(), TEXT("ClingPythonFailureTest"))) return true;
	const FString Override = FPlatformMisc::GetEnvironmentVariable(TEXT("UECLING_PYTHON"));
	if (!TestTrue(TEXT("Use a disposable test override"), !Override.IsEmpty()) ||
		!TestTrue(TEXT("Skip automatic file activation"), FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))))
		return false;
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingExpectMissingPython")))
	{
		TestTrue(TEXT("Missing interpreter is distinct from missing PCM"), ClingPcm::StartupOffer() == EOffer::Python);
		ShowOffer(ClingPcm::StartupOffer());
		TestTrue(TEXT("Python reminder visible"), Offer.IsValid());
		DismissOffer();
	}

	// Exercise the synchronous asset-import path with file scripts as well.
	const double Started = FPlatformTime::Seconds();
	ClingFileScripts::RequestBuild();
	TestFalse(TEXT("No new script types installed"), ClingFileScripts::EnsureStartupTypes());
	const auto Status = ClingFileScripts::GetStatus();
	const double Seconds = FPlatformTime::Seconds() - Started;
	UE_LOG(LogTemp, Display, TEXT("UECling Python failure file=%.3fs state=%s %s"), Seconds, *Status.Phase, *Status.Message);
	TestTrue(TEXT("Startup import wait is bounded"), Seconds < 8.);
	TestTrue(TEXT("File script explains the service failure"), Status.Phase == TEXT("configuration_required") &&
		Status.Message.Contains(TEXT("Python")) && Status.Message.Contains(TEXT("3.11")));
	ObserveFileStatus();
	Tick(0);
	TestTrue(TEXT("File service failure visible"), Offer.IsValid());
	DismissOffer();

	const FString Previous = ClingPcm::GetActivity(EQueue::Editor).Job;
	if (!TestTrue(TEXT("Start a real Editor PCM request"), ClingPcm::Prebuild())) return false;
	AddCommand(new FFunctionLatentCommand([this, Previous, Override, Deadline = FPlatformTime::Seconds() + 9.]()
	{
		Tick(0);
		const auto State = ClingPcm::GetActivity(EQueue::Editor);
		if (State.Job == Previous || State.IsActive() || !ClingPcm::CanPrebuild())
		{
			if (FPlatformTime::Seconds() < Deadline) return false;
			AddError(TEXT("No bounded service failure or retry remained blocked"));
			return true;
		}
		TestTrue(TEXT("Python failure precedes PCM writes"), State.Phase == EPhase::Failed && !State.bBuilt &&
			State.Error.Contains(TEXT("Python")) && State.Error.Contains(TEXT("3.11")));
		TestTrue(TEXT("No pending notification after failure"), Editor.bFinished && !Editor.Pending.IsValid());
		if (!FParse::Param(FCommandLine::Get(), TEXT("ClingPythonRetryTest"))) return true;
		// This test is limited to an unattended disposable Editor. Retry in this
		// same process with its engine Python, then restore the test override.
		FPlatformMisc::SetEnvironmentVar(TEXT("UECLING_PYTHON"), TEXT(""));
		if (!TestTrue(TEXT("Can retry a failed service"), ClingPcm::Prebuild()))
		{
			FPlatformMisc::SetEnvironmentVar(TEXT("UECLING_PYTHON"), *Override);
			return true;
		}
		AddCommand(new FFunctionLatentCommand([this, Override, Failed = State.Job, End = FPlatformTime::Seconds() + 180.]()
		{
			Tick(0);
			const auto Retry = ClingPcm::GetActivity(EQueue::Editor);
			if ((Retry.Job == Failed || Retry.IsActive()) && FPlatformTime::Seconds() < End) return false;
			FPlatformMisc::SetEnvironmentVar(TEXT("UECLING_PYTHON"), *Override);
			TestTrue(TEXT("Retry returned a verified environment"), Retry.Phase == EPhase::Ready && Retry.Available > 0);
			return true;
		}));
		return true;
	}));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingPcmPrebuildTest, "UECling.Compile.PCMPrebuild",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingPcmPrebuildTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingPcmPrebuildTest")))
	{
		AddInfo(TEXT("Run with -ClingPcmPrebuildTest in an empty disposable project. Add -ClingPcmExpectCold for a first build."));
		return true;
	}
	if (FParse::Param(FCommandLine::Get(), TEXT("UEClingLegacyPCH")))
	{
		TestTrue(TEXT("Explicit PCH mode does not prompt"), ClingPcm::StartupOffer() == EOffer::None);
		return TestFalse(TEXT("Explicit PCH mode does not start a writer"), ClingPcm::Prebuild());
	}
	const bool Cold = FParse::Param(FCommandLine::Get(), TEXT("ClingPcmExpectCold"));
	const bool Slate = FApp::IsUnattended() && FParse::Param(FCommandLine::Get(), TEXT("ClingPcmToastTest"));
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingPcmExpectNoTarget")))
	{
		TestTrue(TEXT("Explain how to restore a missing export"), ClingPcm::StartupOffer() == EOffer::BuildTarget);
		if (Slate)
		{
			ShowOffer(ClingPcm::StartupOffer());
			TestTrue(TEXT("Prerequisite notification is visible"), Offer.IsValid());
			DismissOffer();
		}
		return TestFalse(TEXT("Do not start a service without target information"), ClingPcm::Prebuild());
	}
	if (!TestTrue(TEXT("Ready for an explicit prebuild"), ClingPcm::CanPrebuild())) return false;
	TestTrue(TEXT("Missing cache hint before the first request"),
		ClingPcm::StartupOffer() == (Cold ? EOffer::Prebuild : EOffer::None));
	if (Slate)
	{
		// Exercise the real notification manager in an unattended test in lieu of the UI ticker.
		bChecked = false;
		OfferAfter = 0;
		Tick(0);
		TestEqual(TEXT("Offer shown only when missing"), Offer.IsValid(), Cold);
		if (Cold)
		{
			DismissOffer();
			Tick(0);
			TestFalse(TEXT("Later suppresses the reminder for this session"), Offer.IsValid());
		}
	}
	const FString OldJob = ClingPcm::GetActivity(EQueue::Editor).Job;
	StartPrebuild();
	TestFalse(TEXT("Duplicate prebuild rejected"), ClingPcm::Prebuild());
	AddCommand(new FFunctionLatentCommand([this, Cold, Slate, OldJob, SawBuild = false, SawToast = false,
		Frames = 0, Written = -1, Active = FString(), Deadline = FPlatformTime::Seconds() + 320.]() mutable
	{
		if (FPlatformTime::Seconds() >= Deadline)
		{
			AddError(TEXT("Editor PCM preparation timed out."));
			return true;
		}
		if (Slate) Tick(0);
		const auto State = ClingPcm::GetActivity(EQueue::Editor);
		if (State.Job == OldJob) return false;
		if (State.IsActive())
		{
			++Frames;
			SawToast |= Editor.Pending.IsValid();
			SawBuild |= State.Phase == EPhase::Building;
			if (State.Phase == EPhase::Building && (Written != State.Written || Active != State.ActiveModules))
			{
				Written = State.Written;
				Active = State.ActiveModules;
				UE_LOG(LogTemp, Display, TEXT("PCM prebuild progress: %s  %s"),
					*State.Describe(EQueue::Editor, FPlatformTime::Seconds()).ToString(), *Active);
			}
			return false;
		}
		UE_LOG(LogTemp, Display, TEXT("PCM prebuild observed: cold=%d frames=%d toast=%d built=%d written=%d available=%d"),
			Cold, Frames, SawToast, State.bBuilt, State.Written, State.Available);
		if (!TestTrue(TEXT("Preparation succeeded"), State.Phase == EPhase::Ready))
		{
			AddError(State.Error);
			return true;
		}
		TestTrue(TEXT("The editor advanced while the request ran"), Frames > 0);
		TestTrue(TEXT("Explicit action returned a verified module set"), State.bExplicit && State.Available > 0);
		TestEqual(TEXT("Only a cold build starts a writer"), State.bBuilt, Cold);
		if (Cold) TestTrue(TEXT("Observed module writes before completion"), SawBuild && Written > 0);
		if (Slate) TestTrue(TEXT("Notification shown then completed"), SawToast && Editor.bFinished && !Editor.Pending.IsValid());
		TestTrue(TEXT("No new reminder for the prepared cache"), ClingPcm::StartupOffer() == EOffer::None);
		return true;
	}));
	return true;
}
#endif
}
#undef LOCTEXT_NAMESPACE
#else
void ClingPcmNotifications::AddMenuEntry(FToolMenuSection&) {}
void ClingPcmNotifications::Startup() {}
void ClingPcmNotifications::Shutdown() {}
#endif
