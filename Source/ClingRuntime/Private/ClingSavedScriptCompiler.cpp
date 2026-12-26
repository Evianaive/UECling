#include "ClingSavedScriptCompiler.h"
#include "ClingCompileTrace.h"

#if WITH_EDITOR && PLATFORM_WINDOWS

#include "ClingInterpreterWorker.h"
#include "ClingAllocationProvider.h"
#include "ClingLog/ClingLog.h"
#include "ClingFileScriptCompiler.h"
#include "ClingScriptCache.h"
#include "ClingSetting.h"
#include "Containers/Ticker.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/MonitoredProcess.h"
#include "Misc/Paths.h"
#include "Misc/SecureHash.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace
{
struct FRequest
{
	FString PackageName;
	FString Source;
	FString ProfileText;
	FString SavedFilename;
	FMD5Hash SavedHash;
};

struct FJob
{
	FString Id;
	FString Directory;
	FString ExpectedGeneration;
	FString ProfileText;
	FString SavedFilename;
	FMD5Hash SavedHash;
	TUniquePtr<FMonitoredProcess> Process;
	TUniquePtr<FClingCompileTrace> Trace;
};

TOptional<FRequest> PendingScriptRequest;
TOptional<FJob> Running;
FTSTicker::FDelegateHandle Ticker;

FString Quote(const FString& Path)
{
	return TEXT("\"") + Path + TEXT("\"");
}

bool ResolvePath(FString Path, const FString& PluginDir, FString& Result)
{
	if (Path.Contains(TEXT("\"")) || Path.Contains(TEXT("\n")) || Path.Contains(TEXT("\r")))
	{
		return false;
	}
	if (Path.RemoveFromStart(TEXT("$(EngineDir)/")))
	{
		Result = FPaths::ConvertRelativePathToFull(FPaths::EngineDir()) / Path;
	}
	else if (Path.RemoveFromStart(TEXT("$(PluginDir)/")))
	{
		Result = PluginDir / Path;
	}
	else if (Path.RemoveFromStart(TEXT("$(ProjectDir)/")))
	{
		Result = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()) / Path;
	}
	else if (!Path.IsEmpty() && !FPaths::IsRelative(Path))
	{
		Result = MoveTemp(Path);
	}
	else
	{
		return false;
	}
	FPaths::NormalizeFilename(Result);
	return FPaths::CollapseRelativeDirectories(Result);
}

bool ReadPaths(const FJsonObject& Profile, const TCHAR* Field, const FString& PluginDir, bool bDirectory, TArray<FString>& Paths)
{
	const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
	if (!Profile.TryGetArrayField(Field, Values))
	{
		return false;
	}
	for (const TSharedPtr<FJsonValue>& Value : *Values)
	{
		FString Path, Resolved;
		if (!Value->TryGetString(Path) || !ResolvePath(Path, PluginDir, Resolved) ||
			!(bDirectory ? FPaths::DirectoryExists(Resolved) : FPaths::FileExists(Resolved)))
		{
			UE_LOG(LogCling, Warning, TEXT("saved_script input_missing field=%s path=%s"), Field, *Path);
			return false;
		}
		Paths.Add(MoveTemp(Resolved));
	}
	return !Paths.IsEmpty();
}

bool WriteUtf8(const FString& Path, const FString& Content)
{
	return FFileHelper::SaveStringToFile(Content, *Path, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
}

bool WriteResponse(const FString& Path, const TArray<FString>& Arguments)
{
	return WriteUtf8(Path, FString::Join(Arguments, TEXT("\n")) + TEXT("\n"));
}

bool Start(const FRequest& Request, const FJsonObject& Profile, FJob& Job)
{
	Job.Trace = MakeUnique<FClingCompileTrace>(TEXT("Saved script"), Request.PackageName,
		TEXT("Prepare  >  Compile and link  >  Adopt"));
	Job.Trace->Step(TEXT("Prepare"));
	FString HeaderSetting, Header;
	int32 Format = 0, Changelist = 0;
	const FString PluginDir = FPaths::ConvertRelativePathToFull(IPluginManager::Get().FindPlugin(TEXT("UECling"))->GetBaseDir());
	const FString LLVM = PluginDir / TEXT("Source/ThirdParty/ClingLibrary/LLVM");
	const FString Resource = LLVM / TEXT("lib/clang/22/include");
	const FString Worker = FindClingCompilerWorker();
	TArray<FString> SystemDirectories, LibraryDirectories, Libraries;
	if (!Profile.TryGetNumberField(TEXT("version"), Format) || Format != 1 ||
		!Profile.TryGetNumberField(TEXT("engine_changelist"), Changelist) ||
		Changelist != FEngineVersion::Current().GetChangelist() ||
		!Profile.TryGetStringField(TEXT("pch_header"), HeaderSetting) ||
		!ResolvePath(HeaderSetting, PluginDir, Header) || !FPaths::FileExists(Header) ||
		!ReadPaths(Profile, TEXT("system_include_paths"), PluginDir, true, SystemDirectories) ||
		!ReadPaths(Profile, TEXT("library_search_paths"), PluginDir, true, LibraryDirectories) ||
		!ReadPaths(Profile, TEXT("link_libraries"), PluginDir, false, Libraries) ||
		!FPaths::DirectoryExists(Resource) || !FPaths::FileExists(Worker))
	{
		UE_LOG(LogCling, Warning, TEXT("saved_script result=profile_or_input_invalid package=%s worker=%s"), *Request.PackageName, *Worker);
		return false;
	}

	FString AllocationLibrary, AllocationError;
	if (!ClingAllocation::Resolve(AllocationLibrary, AllocationError))
	{
		UE_LOG(LogCling, Error, TEXT("saved_script result=allocator_unavailable %s"), *AllocationError);
		return false;
	}
	ClingAllocation::Prepend(Libraries, AllocationLibrary);

	Job.Id = TEXT("script-") + Job.Trace->GetId();
	Job.Directory = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/ScriptBuilds") / Job.Id);
	Job.ExpectedGeneration = ClingScriptCache::GetInstalledGeneration();
	Job.ProfileText = Request.ProfileText;
	Job.SavedFilename = Request.SavedFilename;
	Job.SavedHash = Request.SavedHash;
	const FString Pch = Job.Directory / TEXT("Script.pch");
	const FString Source = Job.Directory / TEXT("Script.cpp");
	const FString Object = Job.Directory / TEXT("Script.obj");
	const FString PchRsp = Job.Directory / TEXT("Pch.rsp");
	const FString CompileRsp = Job.Directory / TEXT("Compile.rsp");
	const FString LinkRsp = Job.Directory / TEXT("Link.rsp");
	if (!IFileManager::Get().MakeDirectory(*Job.Directory, true))
	{
		return false;
	}

	// Snapshot metadata into an isolated settings object. Interpreter workers can
	// still be reading the runtime's default settings while an asset is saved.
	UClingSetting* Settings = NewObject<UClingSetting>();
	Settings->RefreshIncludePaths();
	TArray<FString> Common{ TEXT("clang"), TEXT("-nostdinc"), TEXT("-isystem ") + Quote(Resource) };
	for (const FString& Directory : SystemDirectories)
	{
		Common.Add(TEXT("-isystem ") + Quote(Directory));
	}
	Settings->IterThroughIncludePaths([&Common](const FString& Directory)
	{
		Common.Add(TEXT("-I ") + Quote(Directory));
	});
	Settings->AppendCompileArgs(Common);
	// AppendCompileArgs contains a separate resource-dir path argument.
	const int32 ResourceIndex = Common.Find(TEXT("-resource-dir"));
	if (ResourceIndex != INDEX_NONE && Common.IsValidIndex(ResourceIndex + 1))
	{
		Common[ResourceIndex + 1] = Quote(Common[ResourceIndex + 1]);
	}
	Common.Append({ TEXT("-fpch-instantiate-templates"), TEXT("-Xclang"), TEXT("-fincremental-extensions"),
		TEXT("-fpch-validate-input-files-content") });
	TArray<FString> PchArgs = Common;
	PchArgs.Append({ TEXT("-x c++-header"), TEXT("-o ") + Quote(Pch), Quote(Header) });
	Common.Append({ TEXT("-include-pch ") + Quote(Pch), TEXT("-x c++"), TEXT("-c"), TEXT("-o ") + Quote(Object), Quote(Source) });

	TArray<FString> LinkArgs{ TEXT("/NOLOGO"), TEXT("/DLL"), TEXT("/MACHINE:X64"), TEXT("/DEBUG:FULL"),
		// This one-shot linker cannot retry LNK4217. Keep local dllimport definitions alive in LLD.
		TEXT("/LLDIGNOREENV"), TEXT("/INCREMENTAL:NO"), TEXT("/OPT:NOREF"), TEXT("/OPT:NOICF"), TEXT("/MANIFEST:NO"),
		TEXT("/PDBALTPATH:%_PDB%"), TEXT("/OUT:") + Quote(Job.Directory / TEXT("Script.dll")),
		TEXT("/PDB:") + Quote(Job.Directory / TEXT("Script.pdb")) };
	for (const FString& Directory : LibraryDirectories)
	{
		LinkArgs.Add(TEXT("/LIBPATH:") + Quote(Directory));
	}
	for (const FString& Library : Libraries)
	{
		LinkArgs.Add(Quote(Library));
	}
	LinkArgs.Add(Quote(Object));
	if (!WriteUtf8(Source, Request.Source) || !WriteResponse(PchRsp, PchArgs) ||
		!WriteResponse(CompileRsp, Common) || !WriteResponse(LinkRsp, LinkArgs))
	{
		UE_LOG(LogCling, Warning, TEXT("saved_script result=write_failed directory=%s"), *Job.Directory);
		return false;
	}

	const FString Args = TEXT("--compile ") + Quote(PchRsp) + TEXT(" --compile ") + Quote(CompileRsp) + TEXT(" --link ") + Quote(LinkRsp);
	Job.Process = MakeUnique<FMonitoredProcess>(Worker, Args, Job.Directory, true);
	Job.Trace->Step(TEXT("Compile and link"));
	if (!Job.Process->Launch())
	{
		UE_LOG(LogCling, Warning, TEXT("saved_script result=worker_launch_failed directory=%s"), *Job.Directory);
		return false;
	}
	UE_LOG(LogCling, Display, TEXT("saved_script result=building package=%s generation=%s"), *Request.PackageName, *Job.Id);
	return true;
}

FString GetProfilePath()
{
	return FPaths::ProjectConfigDir() / TEXT("UEClingScriptCompiler.json");
}

TSharedPtr<FJsonObject> ReadProfile(FString& Text)
{
	const FString Path = GetProfilePath();
	if (!FPaths::FileExists(Path))
	{
		return nullptr;
	}
	TSharedPtr<FJsonObject> Profile;
	if (!FFileHelper::LoadFileToString(Text, *Path) ||
		!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Profile) || !Profile.IsValid())
	{
		UE_LOG(LogCling, Warning, TEXT("saved_script result=profile_invalid path=%s"), *Path);
		return nullptr;
	}
	return Profile;
}

bool MatchesCurrentProfile(const FString& ProfileText)
{
	FString Current;
	return FFileHelper::LoadFileToString(Current, *GetProfilePath()) && Current == ProfileText;
}

bool Tick(float)
{
	if (Running.IsSet())
	{
		FJob& Job = Running.GetValue();
		if (Job.Process->Update())
		{
			return true;
		}
		Job.Trace->Step(TEXT("Validate and adopt"));
		const FString Log = Job.Directory / TEXT("compiler.log");
		if (!WriteUtf8(Log, Job.Process->GetFullOutputWithoutDelegate()))
		{
			UE_LOG(LogCling, Warning, TEXT("saved_script result=log_write_failed path=%s"), *Log);
		}
		const int32 Code = Job.Process->GetReturnCode();
		FString Reason;
		if (PendingScriptRequest.IsSet())
		{
			Reason = TEXT("superseded");
		}
		else if (!MatchesCurrentProfile(Job.ProfileText))
		{
			Reason = TEXT("profile_changed");
		}
		else if (Code != 0)
		{
			Reason = TEXT("compile_or_link_failed");
		}
		else if (ClingScriptCache::StageAndAdopt(Job.Id, Job.Directory / TEXT("Script.dll"), Job.Directory / TEXT("Script.pdb"),
			Job.ExpectedGeneration, Job.SavedFilename, Job.SavedHash, Reason))
		{
			UE_LOG(LogCling, Display, TEXT("saved_script result=adopted generation=%s log=%s"), *Job.Id, *Log);
		}
		if (!Reason.IsEmpty())
		{
			UE_LOG(LogCling, Display, TEXT("saved_script result=%s generation=%s exit=%d log=%s"), *Reason, *Job.Id, Code, *Log);
		}
		Job.Trace->Finish(Reason.IsEmpty() ? TEXT("complete") : Reason);
		Running.Reset();
	}

	if (PendingScriptRequest.IsSet())
	{
		if (ClingFileScripts::HasBuildWork())
		{
			return true;
		}
		FRequest Request = MoveTemp(PendingScriptRequest.GetValue());
		PendingScriptRequest.Reset();
		TSharedPtr<FJsonObject> Profile;
		if (MatchesCurrentProfile(Request.ProfileText) &&
			FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Request.ProfileText), Profile) && Profile.IsValid())
		{
			FJob Job;
			if (Start(Request, *Profile, Job))
			{
				Running.Emplace(MoveTemp(Job));
				return true;
			}
		}
	}
	Ticker.Reset();
	return false;
}
}

void ClingSavedScriptCompiler::Submit(const FString& PackageName, const FString& Source, const FString& SavedFilename)
{
	check(IsInGameThread());
	FString ProfileText;
	const TSharedPtr<FJsonObject> Profile = ReadProfile(ProfileText);
	FString Asset;
	if (!Profile.IsValid() || !Profile->TryGetStringField(TEXT("asset"), Asset) || Asset != PackageName)
	{
		return;
	}
	const FString Path = FPaths::ConvertRelativePathToFull(SavedFilename);
	const FMD5Hash Hash = FMD5Hash::HashFile(*Path);
	if (!Hash.IsValid())
	{
		UE_LOG(LogCling, Warning, TEXT("saved_script result=package_read_failed path=%s"), *Path);
		return;
	}
	PendingScriptRequest.Emplace(FRequest{ PackageName, Source, MoveTemp(ProfileText), Path, Hash });
	if (!Ticker.IsValid())
	{
		Ticker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateStatic(&Tick));
	}
}

void ClingSavedScriptCompiler::Shutdown()
{
	FTSTicker::RemoveTicker(Ticker);
	Ticker.Reset();
	PendingScriptRequest.Reset();
	if (Running) Running->Trace->Finish(TEXT("cancelled"));
	Running.Reset();
}

bool ClingSavedScriptCompiler::HasBuildWork()
{
	return PendingScriptRequest.IsSet() || Running.IsSet();
}

#else

void ClingSavedScriptCompiler::Submit(const FString&, const FString&, const FString&) {}
void ClingSavedScriptCompiler::Shutdown() {}
bool ClingSavedScriptCompiler::HasBuildWork() { return false; }

#endif
