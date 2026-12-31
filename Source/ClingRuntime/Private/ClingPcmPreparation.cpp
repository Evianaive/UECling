#include "ClingPcmPreparation.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "Algo/Count.h"
#include "Async/Async.h"
#include "ClingCompileTrace.h"
#include "ClingFileScriptCompiler.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingNativePcm.h"
#include "ClingPythonRuntime.h"
#include "HAL/PlatformMisc.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Internationalization/Culture.h"
#include "Internationalization/Internationalization.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Serialization/JsonSerializer.h"

namespace ClingPcm
{
namespace
{
FCriticalSection ProgressLock;
FActivity EditorActivity, ScriptsActivity, ImportActivity;
TMap<FString, FString> ImportResults;
TOptional<FActivity> PendingEditorResult, PendingScriptsResult;

TOptional<FActivity>& PendingResult(EQueue Queue)
{
	return Queue == EQueue::Editor ? PendingEditorResult : PendingScriptsResult;
}
TFuture<void> PrebuildTask;
TFuture<void> IndexTask;
TAtomic<bool> Stopping(false);

FActivity& Slot(EQueue Queue)
{
	if (Queue == EQueue::Imports) return ImportActivity;
	return Queue == EQueue::Editor ? EditorActivity : ScriptsActivity;
}

bool ReadIndex(const FString& Path, TSharedPtr<FJsonObject>& Out)
{
	const int64 Bytes = IFileManager::Get().FileSize(*Path);
	FString Json;
	return Bytes > 0 && Bytes <= 4 * 1024 * 1024 && FFileHelper::LoadFileToString(Json, *Path) &&
		FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Out) && Out.IsValid();
}

// Only advisory files are polled here. Compilation never waits on the toast
// and the compiler independently verifies every published import before use.
void PollImports()
{
	if (ImportResults.IsEmpty()) return;
	auto& State = ImportActivity;
	const double Now = FPlatformTime::Seconds();
	for (auto It = ImportResults.CreateIterator(); It; ++It)
	{
		TSharedPtr<FJsonObject> Result;
		if (!ReadIndex(It.Key(), Result) && Now - State.Started < 300) continue;
		const int32 Modules = 1 + Algo::Count(It.Value(), TCHAR(','));
		bool bReady = false;
		if (Result && Result->TryGetBoolField(TEXT("ok"), bReady) && bReady)
		{
			State.Available += Modules;
		}
		else
		{
			State.Error = It.Value();
			FString Reason;
			if (Result) Result->TryGetStringField(TEXT("error"), Reason);
			UE_LOG(LogTemp, Display, TEXT("UECling optional PCM kept textual includes for %s. %s"), *It.Value(), *Reason);
		}
		State.Written += Modules;
		It.RemoveCurrent();
	}
	if (ImportResults.IsEmpty())
	{
		State.Phase = State.Error.IsEmpty() ? EPhase::Ready : EPhase::Failed;
		State.Ended = Now;
		UE_LOG(LogTemp, Display, TEXT("UECling background PCM ready=%d/%d %.2fs"), State.Available, State.Planned, Now - State.Started);
	}
}
}

FActivity GetActivity(EQueue Queue)
{
	FScopeLock Lock(&ProgressLock);
	if (Queue == EQueue::Imports) PollImports();
	return Slot(Queue);
}

FActivity PollNotification(EQueue Queue)
{
	if (Queue == EQueue::Imports) return GetActivity(Queue);
	FScopeLock Lock(&ProgressLock);
	auto& Completed = PendingResult(Queue);
	if (!Completed.IsSet()) return Slot(Queue);
	FActivity Snapshot = MoveTemp(Completed.GetValue());
	Completed.Reset();
	return Snapshot;
}

bool FActivity::ShouldShow(double Now) const
{
	// Normal cache validation is deliberately quiet on a quick hit.
	return Phase != EPhase::Idle && Phase != EPhase::Cancelled &&
		(bExplicit || bBuilt || Phase == EPhase::Failed || (IsActive() && Now - Started >= 1.5));
}

FText FActivity::Describe(EQueue Queue, double Now) const
{
	const bool Zh = FInternationalization::Get().GetCurrentLanguage()->GetTwoLetterISOLanguageName() == TEXT("zh");
	const TCHAR* Kind = Queue == EQueue::Editor ? (Zh ? TEXT("编辑器 PCM") : TEXT("Editor PCM")) :
		Queue == EQueue::Imports ? (Zh ? TEXT("脚本蓝图后台 PCM") : TEXT("Script Blueprint background PCM")) :
		(Zh ? TEXT("脚本依赖 PCM") : TEXT("Script PCM"));
	const int32 Seconds = FMath::Max(0, FMath::FloorToInt((IsActive() ? Now : Ended) - Started));
	const TCHAR* Action = TEXT("");
	switch (Phase)
	{
	case EPhase::Checking: Action = Zh ? TEXT("正在检查") : TEXT("Checking"); break;
	case EPhase::Building: Action = Zh ? TEXT("正在构建") : TEXT("Building"); break;
	case EPhase::Verifying:
		Action = Queue == EQueue::Scripts
			? (Zh ? TEXT("正在校验并编译脚本") : TEXT("Checking and compiling scripts"))
			: (Zh ? TEXT("正在验证") : TEXT("Verifying"));
		break;
	case EPhase::Ready: Action = Zh ? TEXT("已就绪") : TEXT("Ready"); break;
	case EPhase::Failed: Action = Zh ? TEXT("准备失败") : TEXT("Preparation failed"); break;
	case EPhase::Cancelled: Action = Zh ? TEXT("已取消") : TEXT("Cancelled"); break;
	default: return FText::GetEmpty();
	}
	FString Text = FString::Printf(TEXT("UECling  ·  %s  ·  %s"), Kind, Action);
	if (Phase == EPhase::Building && Batch > 1)
		Text += Zh ? FString::Printf(TEXT("  第 %d 批"), Batch) : FString::Printf(TEXT("  Batch %d"), Batch);
	if (Phase == EPhase::Building && Planned > 0)
		Text += FString::Printf(TEXT("  %d/%d"), Written, Planned);
	else if (Phase == EPhase::Building && Written > 0)
		Text += Zh ? FString::Printf(TEXT("  已生成 %d 份"), Written) : FString::Printf(TEXT("  %d written"), Written);
	else if (Phase == EPhase::Ready && Available > 0)
		Text += FString::Printf(TEXT("  × %d"), Available);
	Text += FString::Printf(TEXT("  ·  %d:%02d"), Seconds / 60, Seconds % 60);
	return FText::FromString(Text);
}

static bool CanRequest()
{
	check(IsInGameThread());
	return !Stopping.Load() && !IsEngineExitRequested() && (!PrebuildTask.IsValid() || PrebuildTask.IsReady()) &&
		!GetActivity(EQueue::Editor).IsActive();
}

bool CanPrebuild()
{
	FString Why;
	return CanRequest() && ClingNativePcm::CanBuild(Why);
}

EOffer StartupOffer()
{
	if (!CanRequest() || !FPaths::IsProjectFilePathSet() ||
		FParse::Param(FCommandLine::Get(), TEXT("UEClingLegacyPCH"))) return EOffer::None;
	ClingFileScripts::FNotebookEnvironment Files;
	FString Reason;
	ClingFileScripts::GetNotebookEnvironment(Files);
	const auto Source = ClingNativePcm::SelectDefault(Files, Reason);
	if (Source == ClingNativePcm::ESource::File) return EOffer::None;
	if (Source == ClingNativePcm::ESource::Profile) return EOffer::BuildTarget;
	const auto Candidates = ClingPython::Candidates(ClingPython::ConfiguredPath(),
		FPaths::ConvertRelativePathToFull(FPaths::EngineDir()), FPlatformMisc::GetEnvironmentVariable(TEXT("PATH")));
	if (!Candidates.ContainsByPredicate(ClingPython::IsExecutable)) return EOffer::Python;
	const FString Cache = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() /
		TEXT("UECling/NativeEditor/Win64_Editor/cache"));
	return ClingNativePcm::HasCachedSurface(Cache, ClingNativePcm::UseFastDebugInfo()) ? EOffer::None : EOffer::Prebuild;
}

// Waiting for the initial Asset Registry scan is too late for the startup
// map. A previous local compile and a still-present package are enough to
// schedule a read. Neither is permission to load a DLL or execute a script.
bool HasLocalScript(const FString& Receipts)
{
	bool bFound = false;
	int32 Remaining = 32; // Bound the work even in projects with many obsolete revisions.
	IFileManager::Get().IterateDirectoryStat(*Receipts, [&](const TCHAR* Path, const FFileStatData& Stat)
	{
		if (!Stat.bIsDirectory && Stat.FileSize > 0 && Stat.FileSize <= 4096 &&
			FPaths::GetExtension(Path) == TEXT("txt") && FPaths::GetBaseFilename(Path).Len() == 64)
		{
			FString Object, File;
			if (FFileHelper::LoadFileToString(Object, Path) && FPackageName::IsValidObjectPath(Object) &&
				FPackageName::TryConvertLongPackageNameToFilename(FPackageName::ObjectPathToPackageName(Object),
					File, FPackageName::GetAssetPackageExtension()) && FPaths::FileExists(File))
			{
				bFound = true;
				return false;
			}
		}
		return --Remaining > 0;
	});
	return bFound;
}

void PrimeEditorIndex()
{
	if (IsRunningCommandlet() || !CanRequest() || IndexTask.IsValid() || !FPaths::IsProjectFilePathSet() ||
		FParse::Param(FCommandLine::Get(), TEXT("NoClingMethodRestore")) ||
		FParse::Param(FCommandLine::Get(), TEXT("NoClingIndexWarmup"))) return;
	const FString Receipts = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/ScriptBlueprint/Accepted"));
	if (!IFileManager::Get().DirectoryExists(*Receipts)) return;
	FString Reason;
	if (!ClingNativePcm::CanBuild(Reason)) return;
	ClingFileScripts::FNotebookEnvironment Files;
	ClingFileScripts::GetNotebookEnvironment(Files);
	if (ClingNativePcm::SelectDefault(Files, Reason) != ClingNativePcm::ESource::Native) return;
	const FString Cache = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() /
		TEXT("UECling/NativeEditor/Win64_Editor/cache"));
	const bool bFast = ClingNativePcm::UseFastDebugInfo();
	IndexTask = Async(EAsyncExecution::Thread, [Receipts, Cache, bFast]
	{
		if (!Stopping.Load() && HasLocalScript(Receipts) && ClingNativePcm::HasCachedSurface(Cache, bFast))
			ClingFileScripts::PrimeNativeEditorIndex();
	});
}

bool Prebuild()
{
	if (!CanPrebuild()) return false;
	ClingNativePcm::UseFastDebugInfo(); // Resolve the setting on the game thread.
	PrebuildTask = Async(EAsyncExecution::Thread, []()
	{
		FClingCompileTrace Trace(TEXT("Editor PCM"), TEXT("Win64 Editor"), TEXT("Check cached modules, build missing PCMs and validate"));
		Trace.Step(TEXT("Check Editor PCM"));
		FString Error;
		ClingFileScripts::FNotebookEnvironment Result;
		const bool bReady = ClingFileScripts::PrepareNativeEditorEnvironment(Result, Error, &Trace, true);
		Trace.Finish(bReady ? TEXT("complete") : Stopping.Load() ? TEXT("cancelled") : TEXT("failed"));
	});
	return true;
}
}

namespace ClingNativePcm
{
bool HasCachedSurface(const FString& Cache, bool bFast)
{
	// A bounded UI hint. Do not traverse the module store or trust this as
	// proof of a hit. The service always rechecks the target and inputs.
	const FString Surface = Cache / TEXT("obj-EditorSurface");
	TSharedPtr<FJsonObject> Index, Context;
	const TSharedPtr<FJsonObject>* Paths;
	FString Path;
	if (!ClingPcm::ReadIndex(Surface / TEXT("current.json"), Index) ||
		!Index->TryGetObjectField(TEXT("paths"), Paths) || !Paths->IsValid() ||
		!(*Paths)->TryGetStringField(TEXT("context"), Path)) return false;
	FPaths::NormalizeFilename(Path);
	const FString Folder = FPaths::GetCleanFilename(FPaths::GetPath(Path));
	FGuid Generation;
	if (!FGuid::ParseExact(Folder, EGuidFormats::Digits, Generation) ||
		!ClingPcm::ReadIndex(Surface / Folder / TEXT("module-context.json"), Context)) return false;
	TArray<FString> Modules, Args;
	if (!Context->TryGetStringArrayField(TEXT("pcm"), Modules) || Modules.IsEmpty() ||
		!Context->TryGetStringArrayField(TEXT("arguments"), Args) || Args.Contains(TEXT("-gmodules")) != bFast) return false;
	for (FString& Module : Modules)
	{
		// Rebase only the portion inside this project's PCM store. A project
		// opened via a junction may use a different drive letter in the index.
		FPaths::NormalizeFilename(Module);
		const int32 Offset = Module.Find(TEXT("/pcm/"), ESearchCase::IgnoreCase, ESearchDir::FromEnd);
		if (Offset < 0 || Module.Contains(TEXT("..")) || !Module.EndsWith(TEXT(".pcm")) ||
			IFileManager::Get().FileSize(*(Cache / Module.Mid(Offset + 1))) <= 0) return false;
	}
	return true;
}

void TrackImports(const FString& Directory, const FJsonObject& Result)
{
	FString Status, Job, Names;
	FGuid Id;
	if (!Result.TryGetStringField(TEXT("script_pcm"), Status) || Status != TEXT("queued") ||
		!Result.TryGetStringField(TEXT("script_pcm_job"), Job) || !FGuid::ParseExact(Job, EGuidFormats::Digits, Id) ||
		!Result.TryGetStringField(TEXT("script_pcm_modules"), Names)) return;
	FScopeLock Lock(&ClingPcm::ProgressLock);
	auto& State = ClingPcm::ImportActivity;
	if (ClingPcm::ImportResults.IsEmpty())
	{
		State = {};
		State.Job = Job;
		State.Started = FPlatformTime::Seconds();
		State.Phase = ClingPcm::EPhase::Building;
		State.bBuilt = true;
	}
	ClingPcm::ImportResults.Add(Directory / (Job + TEXT(".imports.result.json")), Names);
	State.ActiveModules = Names;
	State.Planned += 1 + Algo::Count(Names, TCHAR(','));
}

void BeginPreparation(const FString& Id, bool bExplicit)
{
	FScopeLock Lock(&ClingPcm::ProgressLock);
	auto& Activity = ClingPcm::EditorActivity;
	Activity = {};
	Activity.Job = Id;
	Activity.Started = FPlatformTime::Seconds();
	Activity.Phase = ClingPcm::EPhase::Checking;
	Activity.bExplicit = bExplicit;
}

void ObserveStage(ClingPcm::EQueue Queue, const FString& Id, const FJsonObject& Stage)
{
	FString Name;
	if (!Stage.TryGetStringField(TEXT("stage"), Name)) return;
	FScopeLock Lock(&ClingPcm::ProgressLock);
	auto& Activity = ClingPcm::Slot(Queue);
	if (Name != TEXT("pcm"))
	{
		if (Activity.Job == Id && Activity.Phase == ClingPcm::EPhase::Building)
			Activity.Phase = ClingPcm::EPhase::Verifying;
		return;
	}
	if (Queue == ClingPcm::EQueue::Scripts && Activity.Job != Id)
	{
		Activity = {};
		Activity.Job = Id;
		Activity.Started = FPlatformTime::Seconds();
	}
	if (Activity.Job != Id || Activity.Ended > 0) return;
	int32 Written = 0, Planned = 0;
	Stage.TryGetNumberField(TEXT("written"), Written);
	Stage.TryGetNumberField(TEXT("total"), Planned);
	int32 Batch = 0;
	Stage.TryGetNumberField(TEXT("batch"), Batch);
	const bool bFirst = !Activity.bBuilt || Batch > Activity.Batch;
	Activity.Batch = Batch;
	Activity.bBuilt = true;
	Activity.Phase = ClingPcm::EPhase::Building;
	Activity.Written = FMath::Max(Written, 0);
	Activity.Planned = FMath::Max(Planned, 0);
	Activity.ActiveModules.Reset();
	Stage.TryGetStringField(TEXT("active_modules"), Activity.ActiveModules);
	Lock.Unlock();
	if (bFirst)
		UE_LOG(LogTemp, Display, TEXT("UECling PCM build started job=%s input=%s planned=%d batch=%d"),
			*Id, Queue == ClingPcm::EQueue::Editor ? TEXT("Editor") : TEXT("Scripts"), Planned, FMath::Max(Batch, 1));
}

void RecoverStages(ClingPcm::EQueue Queue, const FString& Id, const FJsonObject& Result, int32 Read)
{
	const TArray<TSharedPtr<FJsonValue>>* Markers;
	if (!Result.TryGetArrayField(TEXT("progress"), Markers) || Markers->Num() <= Read) return;
	// A failed stage write does not consume a sequence number. The gap can
	// be anywhere, so replay the complete, job-validated result in order.
	for (const auto& Item : *Markers)
	{
		const TSharedPtr<FJsonObject>* Marker;
		if (Item && Item->TryGetObject(Marker) && Marker->IsValid()) ObserveStage(Queue, Id, **Marker);
	}
}

void FinishPreparation(ClingPcm::EQueue Queue, const FString& Id, ClingPcm::EPhase Result,
	int32 Available, const FString& Error)
{
	FScopeLock Lock(&ClingPcm::ProgressLock);
	auto& Activity = ClingPcm::Slot(Queue);
	if (Activity.Job != Id || Activity.Ended > 0) return;
	Activity.Phase = Result;
	Activity.Ended = FPlatformTime::Seconds();
	Activity.Error = Error;
	Activity.Available = Available;
	if (Activity.ShouldShow(Activity.Ended))
		ClingPcm::PendingResult(Queue) = Activity;
	const bool bLog = Activity.bBuilt || Activity.bExplicit || !Error.IsEmpty();
	const bool bBuilt = Activity.bBuilt;
	const double Elapsed = Activity.Ended - Activity.Started;
	Lock.Unlock();
	if (bLog)
		UE_LOG(LogTemp, Display, TEXT("UECling PCM finished job=%s ready=%d built=%d available=%d %.2fs %s"),
			*Id, Result == ClingPcm::EPhase::Ready, bBuilt, Available, Elapsed, *Error);
}

bool IsStopping()
{
	return ClingPcm::Stopping.Load();
}

void StopPreparation()
{
	ClingPcm::Stopping.Store(true);
	if (ClingPcm::IndexTask.IsValid()) ClingPcm::IndexTask.Wait();
	if (ClingPcm::PrebuildTask.IsValid()) ClingPcm::PrebuildTask.Wait();
}
}
#endif
