#include "ClingFileScriptCompiler.h"
#include "ClingFileScriptWorkspace.h"

FSimpleMulticastDelegate& ClingFileScripts::OnActiveClassChanged()
{
	static FSimpleMulticastDelegate ActiveClassChanged;
	return ActiveClassChanged;
}

#if WITH_EDITOR && PLATFORM_WINDOWS

#include "ClingLog/ClingLog.h"
#include "ClingSavedScriptCompiler.h"
#include "Containers/Ticker.h"
#include "CoreGlobals.h"
#include "DirectoryWatcherModule.h"
#include "Dom/JsonObject.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "IDirectoryWatcher.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/MonitoredProcess.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/Class.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"

namespace ClingFileScripts
{
namespace
{
struct FProfile
{
	FString Text;
	TArray<FString> Roots;
	FString Python;
	bool bWatch = true;
};

struct FJob
{
	uint64 Serial;
	FString ProfileText;
	FString ResultPath;
	TUniquePtr<FMonitoredProcess> Process;
};

struct FWatch
{
	FString Root;
	FDelegateHandle Handle;
};

struct FDeferredAdoption
{
	TSharedRef<FJsonObject> Candidate;
	FString ProfileText;
};

FStatus Status;
TArray<FWatch> Watches;
TOptional<FJob> Job;
TOptional<FDeferredAdoption> DeferredAdoption;
FTSTicker::FDelegateHandle Ticker;
uint64 RequestedSerial = 0;
uint64 StartedSerial = 0;
double CompileAfter = 0;
FString ActiveCompatibility;
TMap<FName, int32> ActiveDefaults;
UClass* ActiveClass = nullptr;
bool bRegistrationNeedsRestart = false;
// UE keeps pointers to native class, CDO and function code after registration.
// Keep every adopted DLL mapped until the process exits.
TArray<void*> AdoptedLibraries;

FString ProfilePath()
{
	return FPaths::ConvertRelativePathToFull(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json"));
}

FString JobRoot()
{
	return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/FileScripts"));
}

FString ProjectPath(const FString& Path)
{
	return FPaths::ConvertRelativePathToFull(FPaths::ConvertRelativePathToFull(FPaths::ProjectDir()), Path);
}

bool SafeArgument(const FString& Value)
{
	return !Value.IsEmpty() && !Value.Contains(TEXT("\"")) && !Value.Contains(TEXT("\r")) && !Value.Contains(TEXT("\n"));
}

FString Quote(const FString& Value)
{
	return TEXT("\"") + Value + TEXT("\"");
}

void SetStatus(const TCHAR* Phase, FString Message)
{
	Status.Phase = Phase;
	Status.Message = MoveTemp(Message);
	UE_LOG(LogCling, Display, TEXT("file_script phase=%s active=%s candidate=%s %s"),
		Phase, *Status.ActiveGeneration, *Status.CandidateGeneration, *Status.Message);
}

bool ReadProfile(FProfile& Result, FString& Error)
{
	if (!FFileHelper::LoadFileToString(Result.Text, *ProfilePath()))
	{
		Error = FString::Printf(TEXT("Add a typed script build profile at %s."), *ProfilePath());
		return false;
	}
	TSharedPtr<FJsonObject> Json;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Result.Text), Json) || !Json.IsValid())
	{
		Error = FString::Printf(TEXT("Invalid JSON in %s."), *ProfilePath());
		return false;
	}
	const TArray<TSharedPtr<FJsonValue>>* Roots = nullptr;
	if (Json->TryGetArrayField(TEXT("source_roots"), Roots))
	{
		for (const TSharedPtr<FJsonValue>& Entry : *Roots)
		{
			FString Path;
			if (!Entry->TryGetString(Path) || !SafeArgument(Path))
			{
				Error = TEXT("Every source_roots entry must be a directory path.");
				return false;
			}
			Result.Roots.AddUnique(ProjectPath(Path));
		}
	}
	if (Result.Roots.IsEmpty())
	{
		Result.Roots.Add(ProjectPath(TEXT("Scripts")));
	}
	FString Python;
	if (Json->TryGetStringField(TEXT("python"), Python))
	{
		if (!SafeArgument(Python))
		{
			Error = TEXT("python must point to a Python 3.12 or newer executable.");
			return false;
		}
		Result.Python = ProjectPath(Python);
	}
	Json->TryGetBoolField(TEXT("watch"), Result.bWatch);
	return true;
}

FString FindPython(const FString& Configured)
{
	if (!Configured.IsEmpty())
	{
		return FPaths::FileExists(Configured) ? Configured : FString();
	}
	TArray<FString> Entries;
	FPlatformMisc::GetEnvironmentVariable(TEXT("PATH")).ParseIntoArray(Entries, TEXT(";"), true);
	for (FString& Directory : Entries)
	{
		Directory.TrimStartAndEndInline();
		Directory.TrimQuotesInline();
		const FString Path = Directory / TEXT("python.exe");
		if (!FPaths::IsRelative(Path) && FPaths::FileExists(Path))
		{
			return Path;
		}
	}
	return {};
}

bool Tick(float);

void QueueBuild()
{
	DeferredAdoption.Reset();
	++RequestedSerial;
	CompileAfter = FPlatformTime::Seconds() + 0.25;
	if (!Ticker.IsValid())
	{
		Ticker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateStatic(&Tick), 0.1f);
	}
	SetStatus(TEXT("queued"), TEXT("Script changes queued."));
}

void OnFilesChanged(const TArray<FFileChangeData>& Changes)
{
	for (const FFileChangeData& Change : Changes)
	{
		const FString Extension = FPaths::GetExtension(Change.Filename).ToLower();
		if (Extension == TEXT("cpp") || Extension == TEXT("cxx") || Extension == TEXT("cc") ||
			Extension == TEXT("h") || Extension == TEXT("hpp") || Extension == TEXT("inl"))
		{
			QueueBuild();
			return;
		}
	}
}

void ClearWatches()
{
	if (FDirectoryWatcherModule* Module = FModuleManager::GetModulePtr<FDirectoryWatcherModule>(TEXT("DirectoryWatcher")))
	{
		if (IDirectoryWatcher* Watcher = Module->Get())
		{
			for (const FWatch& Watch : Watches)
			{
				Watcher->UnregisterDirectoryChangedCallback_Handle(Watch.Root, Watch.Handle);
			}
		}
	}
	Watches.Reset();
}

void WatchProfile(const FProfile& Profile)
{
	ClearWatches();
	if (!Profile.bWatch)
	{
		return;
	}
	FDirectoryWatcherModule* Module = FModuleManager::LoadModulePtr<FDirectoryWatcherModule>(TEXT("DirectoryWatcher"));
	IDirectoryWatcher* Watcher = Module ? Module->Get() : nullptr;
	for (const FString& Root : Profile.Roots)
	{
		FDelegateHandle Handle;
		if (Watcher && Watcher->RegisterDirectoryChangedCallback_Handle(Root,
			IDirectoryWatcher::FDirectoryChanged::CreateStatic(&OnFilesChanged), Handle))
		{
			Watches.Add({Root, Handle});
		}
		else
		{
			UE_LOG(LogCling, Warning, TEXT("file_script cannot watch %s. Use Build Scripts to retry."), *Root);
		}
	}
}

bool LaunchBuild()
{
	StartedSerial = RequestedSerial;
	Status.CandidateGeneration.Reset();
	Status.LogPath.Reset();
	Status.DiagnosticFile.Reset();
	Status.DiagnosticLine = 0;
	Status.Affected.Reset();
	FProfile Profile;
	FString Error;
	if (!ReadProfile(Profile, Error))
	{
		SetStatus(TEXT("configuration_required"), MoveTemp(Error));
		return false;
	}
	const FString Python = FindPython(Profile.Python);
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
	const FString Driver = Plugin ? FPaths::ConvertRelativePathToFull(Plugin->GetBaseDir() / TEXT("Tools/ScriptCompiler/BuildTypedScripts.py")) : FString();
	if (Python.IsEmpty() || !FPaths::FileExists(Driver))
	{
		SetStatus(TEXT("configuration_required"), Python.IsEmpty()
			? TEXT("Install Python 3.12 or newer and set the python path in the build profile.")
			: TEXT("The UECling plugin is missing Tools/ScriptCompiler/BuildTypedScripts.py."));
		return false;
	}
	const FString Directory = JobRoot() / FGuid::NewGuid().ToString(EGuidFormats::Digits);
	if (!IFileManager::Get().MakeDirectory(*Directory, true))
	{
		SetStatus(TEXT("build_failed"), FString::Printf(TEXT("Cannot create %s."), *Directory));
		return false;
	}
	const FString Result = Directory / TEXT("result.json");
	const FString Arguments = TEXT("-B ") + Quote(Driver) + TEXT(" ") + Quote(ProfilePath()) + TEXT(" --result ") + Quote(Result) +
		TEXT(" --compile-commands ") + Quote(JobRoot() / TEXT("compile_commands.json"));
	TUniquePtr<FMonitoredProcess> Process = MakeUnique<FMonitoredProcess>(Python, Arguments, Directory, true);
	if (!Process->Launch())
	{
		SetStatus(TEXT("build_failed"), FString::Printf(TEXT("Cannot start Python at %s."), *Python));
		return false;
	}
	Job.Emplace(FJob{StartedSerial, MoveTemp(Profile.Text), Result, MoveTemp(Process)});
	SetStatus(TEXT("building"), TEXT("Compiling typed C++ scripts."));
	return true;
}

void RecordDiagnostics(const FJsonObject& Result)
{
	const TArray<TSharedPtr<FJsonValue>>* Built = nullptr;
	if (Result.TryGetArrayField(TEXT("built_actions"), Built))
	{
		TArray<FString> Actions;
		for (const TSharedPtr<FJsonValue>& Value : *Built)
		{
			FString Action;
			if (Value->TryGetString(Action))
			{
				Actions.Add(MoveTemp(Action));
			}
		}
		Status.Affected = FString::Join(Actions, TEXT(", "));
	}
	const TArray<TSharedPtr<FJsonValue>>* Diagnostics = nullptr;
	if (!Result.TryGetArrayField(TEXT("diagnostics"), Diagnostics))
	{
		return;
	}
	for (const TSharedPtr<FJsonValue>& Value : *Diagnostics)
	{
		const TSharedPtr<FJsonObject>* Diagnostic = nullptr;
		FString File;
		int32 Line = 0;
		if (Value->TryGetObject(Diagnostic) && (*Diagnostic)->TryGetStringField(TEXT("path"), File) &&
			(*Diagnostic)->TryGetNumberField(TEXT("line"), Line) && Line > 0)
		{
			FString Severity;
			(*Diagnostic)->TryGetStringField(TEXT("severity"), Severity);
			const bool bError = Severity == TEXT("error") || Severity == TEXT("fatal error");
			if (bError || Status.DiagnosticFile.IsEmpty())
			{
				Status.DiagnosticFile = ProjectPath(File);
				Status.DiagnosticLine = Line;
			}
			if (bError)
			{
				return;
			}
		}
	}
}

bool CanApplyDefaults()
{
	return !IsGarbageCollecting() && !IsAsyncLoading() && !UE::IsSavingPackage() && !GIsTransacting;
}

void Adopt(const TSharedRef<FJsonObject>& Candidate, const FString& ProfileText)
{
	const FJsonObject& Result = Candidate.Get();
	FString Generation, Compatibility, Dll;
	const TSharedPtr<FJsonObject>* Links = nullptr;
	if (!Result.TryGetStringField(TEXT("generation"), Generation) || Generation.IsEmpty() ||
		!Result.TryGetStringField(TEXT("compatibility"), Compatibility) || Compatibility.IsEmpty() ||
		!Result.TryGetObjectField(TEXT("links"), Links) || (*Links)->Values.Num() != 1)
	{
		SetStatus(TEXT("build_failed"), TEXT("The builder did not supply one usable script generation."));
		return;
	}
	const TSharedPtr<FJsonValue>& Link = (*Links)->Values.CreateConstIterator().Value();
	const TSharedPtr<FJsonObject>* LinkResult = nullptr;
	if (!Link->TryGetObject(LinkResult) || !(*LinkResult)->TryGetStringField(TEXT("dll"), Dll) ||
		FPaths::IsRelative(Dll) || !FPaths::GetExtension(Dll).Equals(TEXT("dll"), ESearchCase::IgnoreCase) || !FPaths::FileExists(Dll))
	{
		SetStatus(TEXT("build_failed"), TEXT("The candidate script DLL is missing."));
		return;
	}
	Status.CandidateGeneration = Generation;
	if (bRegistrationNeedsRestart)
	{
		SetStatus(TEXT("restart_required"), TEXT("The previous registration failed. Restart the Editor before loading another candidate."));
		return;
	}
	if (Generation == Status.ActiveGeneration)
	{
		SetStatus(TEXT("active"), TEXT("The current generation already matches the sources."));
		return;
	}
	if (ActiveClass && Compatibility != ActiveCompatibility)
	{
		SetStatus(TEXT("restart_required"), TEXT("The script declaration or build inputs changed beyond a compatible update. The previous version is still active."));
		return;
	}
	TMap<FName, int32> Defaults;
	const TSharedPtr<FJsonObject>* DefaultFields = nullptr;
	if (Result.TryGetObjectField(TEXT("defaults"), DefaultFields))
	{
		for (const auto& Entry : (*DefaultFields)->Values)
		{
			int32 Value = 0;
			if (Entry.Key.IsEmpty() || !(*DefaultFields)->TryGetNumberField(Entry.Key, Value))
			{
				SetStatus(TEXT("build_failed"), TEXT("The builder returned an invalid script default value."));
				return;
			}
			Defaults.Add(FName(*Entry.Key), Value);
		}
	}
	TArray<FName> ChangedDefaults;
	if (ActiveClass)
	{
		if (Defaults.Num() != ActiveDefaults.Num())
		{
			SetStatus(TEXT("restart_required"), TEXT("The candidate has a different set of script defaults. The previous version is still active."));
			return;
		}
		for (const auto& Entry : ActiveDefaults)
		{
			const int32* NewValue = Defaults.Find(Entry.Key);
			if (!NewValue)
			{
				SetStatus(TEXT("restart_required"), TEXT("The candidate has a different set of script defaults. The previous version is still active."));
				return;
			}
			if (*NewValue != Entry.Value)
			{
				ChangedDefaults.Add(Entry.Key);
			}
		}
	}
	if (!ChangedDefaults.IsEmpty() && !CanApplyDefaults())
	{
		DeferredAdoption.Emplace(FDeferredAdoption{Candidate, ProfileText});
		SetStatus(TEXT("waiting_for_safe_update"), TEXT("Waiting for UE to finish loading, saving or editing objects before applying script defaults."));
		return;
	}
	void* Handle = FPlatformProcess::GetDllHandle(*Dll);
	if (!Handle)
	{
		SetStatus(TEXT("load_failed"), TEXT("Could not load the candidate DLL. See the Output Log for missing dependencies."));
		return;
	}
	if (ActiveClass)
	{
		bool bApplied = false;
		if (ChangedDefaults.IsEmpty())
		{
			using FApply = bool (*)(UClass*);
			const FApply Apply = reinterpret_cast<FApply>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingApplyTypedScript")));
			bApplied = Apply && Apply(ActiveClass);
		}
		else
		{
			using FApplyDefaults = bool (*)(UClass*, const FName*, int32);
			const FApplyDefaults Apply = reinterpret_cast<FApplyDefaults>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingApplyTypedScriptWithDefaults")));
			bApplied = Apply && Apply(ActiveClass, ChangedDefaults.GetData(), ChangedDefaults.Num());
		}
		if (!bApplied)
		{
			FPlatformProcess::FreeDllHandle(Handle);
			SetStatus(TEXT("restart_required"), TEXT("The candidate did not match the active native class. The previous version is still active."));
			return;
		}
	}
	else
	{
		using FInstall = UClass* (*)();
		const FInstall Install = reinterpret_cast<FInstall>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingInstallTypedScript")));
		if (!Install)
		{
			FPlatformProcess::FreeDllHandle(Handle);
			SetStatus(TEXT("load_failed"), TEXT("The DLL does not export a typed-script registration entry point."));
			return;
		}
		ActiveClass = Install();
		if (!ActiveClass)
		{
			// Once called, the installer may have entered UE's compiled-in registry.
			AdoptedLibraries.Add(Handle);
			bRegistrationNeedsRestart = true;
			SetStatus(TEXT("load_failed"), TEXT("UE did not return a registered script class. Restart the Editor before retrying."));
			return;
		}
	}
	if (!ChangedDefaults.IsEmpty())
	{
		TArray<UClass*> DerivedClasses;
		GetDerivedClasses(ActiveClass, DerivedClasses);
		for (UClass* DerivedClass : DerivedClasses)
		{
			if (UBlueprintGeneratedClass* BlueprintClass = Cast<UBlueprintGeneratedClass>(DerivedClass);
				BlueprintClass && !BlueprintClass->HasAnyClassFlags(CLASS_NewerVersionExists) && BlueprintClass->GetDefaultObject(false))
			{
				BlueprintClass->UpdateCustomPropertyListForPostConstruction();
			}
		}
	}
	if (AdoptedLibraries.Contains(Handle))
	{
		FPlatformProcess::FreeDllHandle(Handle);
	}
	else
	{
		AdoptedLibraries.Add(Handle);
	}
	ActiveCompatibility = Compatibility;
	ActiveDefaults = MoveTemp(Defaults);
	Status.ActiveGeneration = Generation;
	const FString ClassPath = ActiveClass->GetPathName();
	FString SourceFile;
	int32 SourceLine = 0;
	const TSharedPtr<FJsonObject>* Source = nullptr;
	if (Result.TryGetObjectField(TEXT("source"), Source) && (*Source)->TryGetStringField(TEXT("path"), SourceFile) && !SourceFile.IsEmpty())
	{
		SourceFile = ProjectPath(SourceFile);
		(*Source)->TryGetNumberField(TEXT("line"), SourceLine);
	}
	const bool bEntryChanged = ClassPath != Status.ClassPath || SourceFile != Status.SourceFile || SourceLine != Status.SourceLine;
	Status.ClassPath = ClassPath;
	Status.SourceFile = MoveTemp(SourceFile);
	Status.SourceLine = SourceLine;
	SetStatus(TEXT("active"), FString::Printf(TEXT("%s is active."), *Status.ClassPath));
	if (bEntryChanged)
	{
		OnActiveClassChanged().Broadcast();
	}
}

void FinishBuild(FJob& Finished)
{
	Status.LogPath = FPaths::GetPath(Finished.ResultPath) / TEXT("compiler.log");
	FFileHelper::SaveStringToFile(Finished.Process->GetFullOutputWithoutDelegate(), *Status.LogPath,
		FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM);
	FString CurrentProfile;
	if (Finished.Serial != RequestedSerial || !FFileHelper::LoadFileToString(CurrentProfile, *ProfilePath()) ||
		CurrentProfile != Finished.ProfileText)
	{
		if (Finished.Serial == RequestedSerial)
		{
			QueueBuild();
		}
		return;
	}
	FString Text;
	TSharedPtr<FJsonObject> Result;
	if (!FFileHelper::LoadFileToString(Text, *Finished.ResultPath) ||
		!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Result) || !Result.IsValid())
	{
		SetStatus(TEXT("build_failed"), FString::Printf(TEXT("The build returned no result. See %s."), *Status.LogPath));
		return;
	}
	RecordDiagnostics(*Result);
	bool bSucceeded = false;
	Result->TryGetBoolField(TEXT("ok"), bSucceeded);
	if (bSucceeded && Finished.Process->GetReturnCode() == 0)
	{
		Adopt(Result.ToSharedRef(), Finished.ProfileText);
	}
	else
	{
		FString Stage;
		Result->TryGetStringField(TEXT("stage"), Stage);
		SetStatus(TEXT("build_failed"), FString::Printf(TEXT("Script build failed during %s. See %s."), *Stage, *Status.LogPath));
	}
}

bool Tick(float)
{
	if (Job.IsSet())
	{
		if (Job->Process->Update())
		{
			return true;
		}
		FJob Finished = MoveTemp(Job.GetValue());
		Job.Reset();
		FinishBuild(Finished);
	}
	if (DeferredAdoption.IsSet())
	{
		if (!CanApplyDefaults())
		{
			return true;
		}
		FDeferredAdoption Pending = MoveTemp(DeferredAdoption.GetValue());
		DeferredAdoption.Reset();
		FString CurrentProfile;
		if (FFileHelper::LoadFileToString(CurrentProfile, *ProfilePath()) && CurrentProfile == Pending.ProfileText)
		{
			Adopt(Pending.Candidate, Pending.ProfileText);
		}
		else
		{
			QueueBuild();
		}
		if (DeferredAdoption.IsSet())
		{
			return true;
		}
	}
	if (StartedSerial != RequestedSerial)
	{
		if (FPlatformTime::Seconds() < CompileAfter || ClingSavedScriptCompiler::HasBuildWork())
		{
			return true;
		}
		if (LaunchBuild())
		{
			return true;
		}
	}
	Ticker.Reset();
	return false;
}
}

bool PrepareWorkspace(FString& OutPath, FString& OutError)
{
	FProfile Profile;
	if (!ReadProfile(Profile, OutError))
	{
		return false;
	}
	const FString Directory = JobRoot();
	if (!IFileManager::Get().MakeDirectory(*Directory, true))
	{
		OutError = FString::Printf(TEXT("Cannot create %s."), *Directory);
		return false;
	}
	TArray<TSharedPtr<FJsonValue>> Folders;
	for (const FString& Root : Profile.Roots)
	{
		if (!IFileManager::Get().MakeDirectory(*Root, true))
		{
			OutError = FString::Printf(TEXT("Cannot open script directory %s."), *Root);
			return false;
		}
		TSharedRef<FJsonObject> Folder = MakeShared<FJsonObject>();
		Folder->SetStringField(TEXT("path"), Root);
		Folders.Add(MakeShared<FJsonValueObject>(Folder));
	}
	TSharedRef<FJsonObject> Workspace = MakeShared<FJsonObject>();
	Workspace->SetArrayField(TEXT("folders"), MoveTemp(Folders));
	TSharedRef<FJsonObject> Settings = MakeShared<FJsonObject>();
	Settings->SetArrayField(TEXT("clangd.arguments"), {
		MakeShared<FJsonValueString>(TEXT("--compile-commands-dir=") + Directory),
		MakeShared<FJsonValueString>(TEXT("--header-insertion=iwyu")),
	});
	Workspace->SetObjectField(TEXT("settings"), Settings);
	TSharedRef<FJsonObject> Extensions = MakeShared<FJsonObject>();
	Extensions->SetArrayField(TEXT("recommendations"), {MakeShared<FJsonValueString>(TEXT("llvm-vs-code-extensions.vscode-clangd"))});
	Workspace->SetObjectField(TEXT("extensions"), Extensions);
	FString Text;
	FJsonSerializer::Serialize(Workspace, TJsonWriterFactory<>::Create(&Text));
	OutPath = Directory / TEXT("UECling.code-workspace");
	if (!FFileHelper::SaveStringToFile(Text, *OutPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
	{
		OutError = FString::Printf(TEXT("Cannot write %s."), *OutPath);
		return false;
	}
	WatchProfile(Profile);
	return true;
}

FStatus GetStatus()
{
	return Status;
}

void RequestBuild()
{
	FProfile Profile;
	FString Error;
	if (ReadProfile(Profile, Error))
	{
		WatchProfile(Profile);
		QueueBuild();
	}
	else
	{
		SetStatus(TEXT("configuration_required"), MoveTemp(Error));
	}
}

void StartWatching()
{
	if (GIsEditor && !IsRunningCommandlet() && FPaths::FileExists(ProfilePath()))
	{
		RequestBuild();
	}
}

void StopWatching()
{
	ClearWatches();
	DeferredAdoption.Reset();
	FTSTicker::RemoveTicker(Ticker);
	Ticker.Reset();
	if (Job.IsSet())
	{
		Job->Process->Cancel(true);
		Job.Reset();
	}
}

bool HasBuildWork()
{
	return Job.IsSet();
}

bool HasInstalledClass()
{
	return ActiveClass != nullptr || bRegistrationNeedsRestart;
}
}

#else

bool ClingFileScripts::PrepareWorkspace(FString&, FString& OutError)
{
	OutError = TEXT("Typed file scripting is available in the Windows Editor.");
	return false;
}

ClingFileScripts::FStatus ClingFileScripts::GetStatus() { return {}; }
void ClingFileScripts::RequestBuild() {}
void ClingFileScripts::StartWatching() {}
void ClingFileScripts::StopWatching() {}
bool ClingFileScripts::HasBuildWork() { return false; }
bool ClingFileScripts::HasInstalledClass() { return false; }

#endif
