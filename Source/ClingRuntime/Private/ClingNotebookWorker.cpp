#include "ClingNotebookWorker.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/SecureHash.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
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
	Plan = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), Plan);
	if (!FPaths::FileExists(Python) || !FPaths::FileExists(Plan) || !FPaths::FileExists(Driver))
	{
		return {{}, TEXT("Notebook Worker could not find the configured Python, build plan, or BuildIncremental.py.")};
	}

	const FString Directory = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/NotebookWorker"));
	const FString Cache = Directory / TEXT("Cache");
	const FString CellKey = HashText(AssetPath + TEXT("/") + CellId.ToString(EGuidFormats::Digits));
	const FString Input = Directory / TEXT("Inputs") / CellKey / HashText(Source) / TEXT("Cell.cpp");
	if (!WriteSourceSnapshot(Input, Source))
	{
		return {{}, FString::Printf(TEXT("Could not write the Notebook source snapshot: %s"), *Input)};
	}

	static FCriticalSection BuildLock;
	FScopeLock Lock(&BuildLock);
	const FString Args = FString::Printf(TEXT("-X utf8 \"%s\" \"%s\" --notebook-cell %s \"%s\" \"%s\""),
		*Driver, *Plan, *CellKey, *Input, *Cache);
	FString StdOut, StdErr;
	int32 ExitCode = INDEX_NONE;
	if (!FPlatformProcess::ExecProcess(*Python, *Args, &ExitCode, &StdOut, &StdErr, *Directory, true))
	{
		return {{}, TEXT("Could not start the Notebook Worker build driver.")};
	}
	if (ExitCode != 0)
	{
		return {{}, FString::Printf(TEXT("Notebook Worker build failed (%d).\n%s"), ExitCode, *StdErr)};
	}

	TSharedPtr<FJsonObject> Output;
	FString Dll;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(StdOut), Output) || !Output.IsValid() ||
		!Output->TryGetStringField(TEXT("notebook_dll"), Dll) || FPaths::IsRelative(Dll))
	{
		return {{}, TEXT("The Notebook Worker build did not return a DLL.")};
	}
	FPaths::NormalizeFilename(Dll);
	if (!FPaths::CollapseRelativeDirectories(Dll) || !FPaths::IsUnderDirectory(Dll, Cache) ||
		!Dll.EndsWith(TEXT(".dll"), ESearchCase::IgnoreCase) || !FPaths::FileExists(Dll))
	{
		return {{}, TEXT("The Notebook Worker returned an invalid cache artifact.")};
	}
	StdErr.TrimStartAndEndInline();
	return {MoveTemp(Dll), MoveTemp(StdErr)};
}
#endif
}

ClingCoro::TClingTask<FClingCellCompilationResult> Run(
	TWeakObjectPtr<UClingNotebook> Notebook, FString AssetPath, FGuid CellId, FString Source)
{
#if WITH_EDITOR && PLATFORM_WINDOWS
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
	if (!Plugin || !CellId.IsValid())
	{
		co_return Result(TEXT("Could not locate the Notebook Worker or the cell has no identifier."));
	}
	const FString Driver = FPaths::ConvertRelativePathToFull(Plugin->GetBaseDir() / TEXT("Tools/ScriptCompiler/BuildIncremental.py"));
	co_await ClingCoro::MoveToBackgroundTask();
	FBuildResult BuildResult = Build(Driver, AssetPath, CellId, Source);
	co_await ClingCoro::MoveToGameThread();
	const UClingNotebook* CurrentNotebook = Notebook.Get();
	if (!CurrentNotebook || !CurrentNotebook->Cells.ContainsByPredicate([&](const FClingNotebookCellData& Cell)
	{
		return Cell.CellId == CellId && Cell.bStandaloneWorker && Cell.Content == Source;
	}))
	{
		co_return Result(TEXT("The Notebook cell was closed or changed before the Worker finished."));
	}
	if (BuildResult.Dll.IsEmpty())
	{
		co_return Result(MoveTemp(BuildResult.Output));
	}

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
	const int32 ReturnValue = Entry();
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
}
