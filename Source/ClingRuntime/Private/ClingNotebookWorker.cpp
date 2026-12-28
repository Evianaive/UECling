#include "ClingNotebookWorker.h"
#include "ClingCompileTrace.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "ClingAllocationProvider.h"
#include "ClingPythonRuntime.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/SecureHash.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Templates/Atomic.h"
#endif

namespace ClingNotebookWorker
{
namespace
{
FClingCellCompilationResult Result(FString Output, bool bSuccess = false)
{
	FClingCellCompilationResult Value;
	Value.ErrorOutput = MoveTemp(Output);
	Value.bSuccess = bSuccess;
	return Value;
}

#if WITH_EDITOR && PLATFORM_WINDOWS
struct FBuildResult
{
	FString Dll;
	FString Output;
};

class FNotebookBuildSession
{
public:
	~FNotebookBuildSession() { Close(); }

	FBuildResult Request(const FString& Python, const FString& Driver, const FString& Directory,
		const FString& Plan, const FString& CellKey, const FString& Input, const FString& Cache)
	{
		FScopeLock Lock(&Mutex);
		if (bStopping.Load())
		{
			return {{}, TEXT("The Notebook Worker session is shutting down.")};
		}
		FString Error;
		if (!Open(Python, Driver, Directory, Error))
		{
			return {{}, Error.IsEmpty() ? ClingPython::Failure(Python, false) : MoveTemp(Error)};
		}

		FString AllocationLibrary, AllocationError;
		if (!ClingAllocation::Resolve(AllocationLibrary, AllocationError))
		{
			return {{}, MoveTemp(AllocationError)};
		}
		const TSharedRef<FJsonObject> Command = MakeShared<FJsonObject>();
		Command->SetBoolField(TEXT("editor_allocator"), !AllocationLibrary.IsEmpty());
		Command->SetStringField(TEXT("plan"), Plan);
		Command->SetStringField(TEXT("key"), CellKey);
		Command->SetStringField(TEXT("source"), Input);
		Command->SetStringField(TEXT("cache"), Cache);
		FString Message;
		auto Writer = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Message);
		FJsonSerializer::Serialize(Command, Writer);
		if (!FPlatformProcess::WritePipe(CommandPipe, Message))
		{
			Close();
			return {{}, TEXT("The Notebook Worker build driver closed its request pipe.")};
		}

		const double Deadline = FPlatformTime::Seconds() + 300.0;
		FString Reply;
		while (!bStopping.Load() && FPlatformTime::Seconds() < Deadline)
		{
			Reply += FPlatformProcess::ReadPipe(ResultPipe);
			int32 EndOfReply = INDEX_NONE;
			if (Reply.FindChar(TEXT('\n'), EndOfReply))
			{
				TSharedPtr<FJsonObject> Response;
				bool bSuccess = false;
				FBuildResult Result;
				if (FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Reply.Left(EndOfReply)), Response)
					&& Response && Response->TryGetBoolField(TEXT("success"), bSuccess)
					&& Response->TryGetStringField(TEXT("log"), Result.Output))
				{
					if (!bSuccess)
					{
						Result.Output = TEXT("Notebook Worker build failed.\n") + Result.Output;
						return Result;
					}
					if (Response->TryGetStringField(TEXT("notebook_dll"), Result.Dll))
					{
						return Result;
					}
				}
				Close();
				return {{}, TEXT("Invalid reply from the Notebook Worker build driver.\n") + Reply.Left(2048)};
			}
			if (Reply.Len() > 4 * 1024 * 1024 || !FPlatformProcess::IsProcRunning(Process))
			{
				break;
			}
			FPlatformProcess::SleepNoStats(0.005f);
		}
		Close();
		return {{}, TEXT("The Notebook Worker build driver stopped responding.\n") + Reply.Left(2048)};
	}

	void Shutdown()
	{
		bStopping.Store(true);
		FScopeLock Lock(&Mutex);
		Close();
	}

private:
	bool Open(const FString& Python, const FString& Driver, const FString& Directory, FString& Error)
	{
		const FString Args = FString::Printf(TEXT("-E -S -B -u -X utf8 \"%s\" --notebook-server --announce-ready"), *Driver);
		if (Process.IsValid() && Python == RunningPython && Args == RunningArguments && Directory == RunningDirectory
			&& FPlatformProcess::IsProcRunning(Process))
		{
			return true;
		}
		Close();
		void* ChildResultPipe = nullptr;
		void* ChildCommandPipe = nullptr;
		ON_SCOPE_EXIT { FPlatformProcess::ClosePipe(ChildCommandPipe, ChildResultPipe); };
		if (!FPlatformProcess::CreatePipe(ResultPipe, ChildResultPipe) ||
			!FPlatformProcess::CreatePipe(ChildCommandPipe, CommandPipe, true))
		{
			Close();
			return false;
		}
		Process = FPlatformProcess::CreateProc(*Python, *Args, false, true, true, nullptr, 0,
			*Directory, ChildResultPipe, ChildCommandPipe);
		if (!Process.IsValid())
		{
			Close();
			return false;
		}
		// Explicit legacy plans use a pipe rather than the automatic PCM queue.
		// Do not send a potentially large cell to a process that never reads stdin.
		const double Deadline = FPlatformTime::Seconds() + ClingPython::StartupSeconds;
		FString Banner;
		while (!bStopping.Load() && FPlatformTime::Seconds() < Deadline && FPlatformProcess::IsProcRunning(Process))
		{
			Banner += FPlatformProcess::ReadPipe(ResultPipe);
			if (Banner.Contains(TEXT("\n")) || Banner.Len() > 1024) break;
			FPlatformProcess::SleepNoStats(0.005f);
		}
		if (Banner.TrimStartAndEnd() != TEXT("UECLING_NOTEBOOK_READY") || bStopping.Load())
		{
			Error = ClingPython::Failure(Python, FPlatformTime::Seconds() >= Deadline);
			Close(false);
			return false;
		}
		RunningPython = Python;
		RunningArguments = Args;
		RunningDirectory = Directory;
		return true;
	}

	void Close(bool bGraceful = true)
	{
		// EOF lets the driver release its warm compiler before the pipe handles close.
		FPlatformProcess::ClosePipe(nullptr, CommandPipe);
		CommandPipe = nullptr;
		if (Process.IsValid())
		{
			const double Deadline = FPlatformTime::Seconds() + (bGraceful ? 3.0 : 0.0);
			while (FPlatformProcess::IsProcRunning(Process) && FPlatformTime::Seconds() < Deadline)
			{
				FPlatformProcess::ReadPipe(ResultPipe);
				FPlatformProcess::SleepNoStats(0.01f);
			}
			if (FPlatformProcess::IsProcRunning(Process))
			{
				FPlatformProcess::TerminateProc(Process, true);
			}
			FPlatformProcess::CloseProc(Process);
			Process.Reset();
		}
		FPlatformProcess::ClosePipe(ResultPipe, nullptr);
		ResultPipe = nullptr;
	}

	FCriticalSection Mutex;
	TAtomic<bool> bStopping{false};
	FProcHandle Process;
	void* CommandPipe = nullptr;
	void* ResultPipe = nullptr;
	FString RunningPython;
	FString RunningArguments;
	FString RunningDirectory;
};

FNotebookBuildSession& GetBuildSession()
{
	static FNotebookBuildSession Instance;
	return Instance;
}

FString HashText(const FString& Text)
{
	const FTCHARToUTF8 Utf8(*Text);
	return FMD5::HashBytes(reinterpret_cast<const uint8*>(Utf8.Get()), Utf8.Length());
}

bool WriteSourceSnapshot(const FString& Path, const FString& Source)
{
	FString Existing;
	if (FFileHelper::LoadFileToString(Existing, *Path))
	{
		return Existing == Source;
	}
	IFileManager& Files = IFileManager::Get();
	if (!Files.MakeDirectory(*FPaths::GetPath(Path), true))
	{
		return false;
	}
	const FString Temporary = Path + TEXT(".") + FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT(".tmp");
	ON_SCOPE_EXIT { Files.Delete(*Temporary, false, true, true); };
	if (!FFileHelper::SaveStringToFile(Source, *Temporary, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		return false;
	}
	if (Files.Move(*Path, *Temporary, false, false, false, true))
	{
		return true;
	}
	// Another Editor may already have written the identical content snapshot.
	return FFileHelper::LoadFileToString(Existing, *Path) && Existing == Source;
}

FBuildResult Build(const FString& Driver, const FString& AssetPath, FGuid CellId, const FString& Source)
{
	const FString ConfigPath = FPaths::ProjectConfigDir() / TEXT("UEClingNotebookWorker.json");
	TSharedPtr<FJsonObject> Config;
	FString ConfigText, Python, Plan;
	int32 Version = 0, EngineChangelist = 0;
	if (!FFileHelper::LoadFileToString(ConfigText, *ConfigPath) ||
		!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(ConfigText), Config) || !Config.IsValid() ||
		!Config->TryGetNumberField(TEXT("version"), Version) || Version != 1 ||
		!Config->TryGetNumberField(TEXT("engine_changelist"), EngineChangelist) ||
		EngineChangelist != FEngineVersion::Current().GetChangelist() ||
		!Config->TryGetStringField(TEXT("python"), Python) || FPaths::IsRelative(Python) ||
		!Config->TryGetStringField(TEXT("plan"), Plan) || Plan.IsEmpty())
	{
		return {{}, TEXT("Configure Python and the build plan for this engine in Config/UEClingNotebookWorker.json.")};
	}
	const FString ProjectDirectory = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	Plan = FPaths::ConvertRelativePathToFull(ProjectDirectory, Plan);
	if (!ClingPython::IsExecutable(Python)) return {{}, ClingPython::Failure(Python, false)};
	if (!FPaths::FileExists(Plan) || !FPaths::FileExists(Driver))
	{
		return {{}, TEXT("Notebook Worker could not find the configured build plan or BuildIncremental.py.")};
	}

	const FString Directory = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/NotebookWorker"));
	const FString Cache = Directory / TEXT("Cache");
	const FString CellKey = HashText(AssetPath + TEXT("/") + CellId.ToString(EGuidFormats::Digits));
	const FString Input = Directory / TEXT("Inputs") / CellKey / HashText(Source) / TEXT("Cell.cpp");
	if (!WriteSourceSnapshot(Input, Source))
	{
		return {{}, FString::Printf(TEXT("Could not write the Notebook source snapshot: %s"), *Input)};
	}

	FBuildResult Built = GetBuildSession().Request(Python, Driver, Directory, Plan, CellKey, Input, Cache);
	if (Built.Dll.IsEmpty())
	{
		return Built;
	}
	FPaths::NormalizeFilename(Built.Dll);
	if (FPaths::IsRelative(Built.Dll) || !FPaths::CollapseRelativeDirectories(Built.Dll) ||
		!FPaths::IsUnderDirectory(Built.Dll, Cache) || !Built.Dll.EndsWith(TEXT(".dll"), ESearchCase::IgnoreCase) ||
		!FPaths::FileExists(Built.Dll))
	{
		return {{}, TEXT("The Notebook Worker returned an invalid cache artifact.")};
	}
	return Built;
}
#endif
}

ClingCoro::TClingTask<FClingCellCompilationResult> Run(
	TWeakObjectPtr<UClingNotebook> Notebook, FString AssetPath, FGuid CellId, FString Source)
{
#if WITH_EDITOR && PLATFORM_WINDOWS
	FClingCompileTrace Trace(TEXT("Standalone Notebook"), AssetPath + TEXT("   ") + CellId.ToString(),
		TEXT("Prepare  >  Build  >  Load  >  Run"));
	Trace.Step(TEXT("Prepare"));
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
	if (!Plugin || !CellId.IsValid())
	{
		co_return Result(TEXT("Could not locate the Notebook Worker or the cell has no identifier."));
	}
	const FString Driver = FPaths::ConvertRelativePathToFull(Plugin->GetBaseDir() / TEXT("Tools/ScriptCompiler/BuildIncremental.py"));
	co_await ClingCoro::MoveToBackgroundTask();
	Trace.Step(TEXT("Standalone Worker"));
	FBuildResult BuildResult = Build(Driver, AssetPath, CellId, Source);
	Trace.Step(TEXT("Dispatch to editor"));
	co_await ClingCoro::MoveToGameThread();
	const UClingNotebook* CurrentNotebook = Notebook.Get();
	if (!CurrentNotebook || !CurrentNotebook->Cells.ContainsByPredicate([&](const FClingNotebookCellData& Cell)
	{
		return Cell.CellId == CellId && Cell.bStandaloneWorker && Cell.Content == Source;
	}))
	{
		Trace.Finish(TEXT("superseded"));
		co_return Result(TEXT("The Notebook cell was closed or changed before the Worker finished."));
	}
	if (BuildResult.Dll.IsEmpty())
	{
		co_return Result(MoveTemp(BuildResult.Output));
	}

	Trace.Step(TEXT("Load artifact"));
	void* Handle = FPlatformProcess::GetDllHandle(*BuildResult.Dll);
	if (!Handle)
	{
		co_return Result(FString::Printf(TEXT("Could not load the Notebook Worker DLL: %s"), *BuildResult.Dll));
	}
	ON_SCOPE_EXIT { FPlatformProcess::FreeDllHandle(Handle); };
	using FNotebookEntry = int32 (*)();
	const auto Entry = reinterpret_cast<FNotebookEntry>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingNotebookRun")));
	if (!Entry)
	{
		co_return Result(TEXT("The standalone cell must export int32_t UEClingNotebookRun()."));
	}
	Trace.Step(TEXT("Run entry point"));
	const int32 ReturnValue = Entry();
	Trace.Finish();
	FString Output = FString::Printf(TEXT("Standalone Worker returned %d"), ReturnValue);
	if (!BuildResult.Output.IsEmpty())
	{
		Output += TEXT("\n") + BuildResult.Output;
	}
	co_return Result(MoveTemp(Output), true);
#else
	co_return Result(TEXT("Standalone Notebook Worker cells require a Win64 Editor."));
#endif
}

void Shutdown()
{
#if WITH_EDITOR && PLATFORM_WINDOWS
	GetBuildSession().Shutdown();
#endif
}
}
