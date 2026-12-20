#include "ClingFileScriptCompiler.h"
#include "ClingFileScriptWorkspace.h"
#include "Misc/Paths.h"

FString ClingFileScripts::GetProfilePath()
{
	const FString Manual = FPaths::ConvertRelativePathToFull(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json"));
	return FPaths::FileExists(Manual) ? Manual : FPaths::ConvertRelativePathToFull(
		FPaths::ProjectSavedDir() / TEXT("UECling/FileScripts/UEClingTypedScripts.json"));
}

ClingFileScripts::FSourceChanged& ClingFileScripts::OnSourceChanged()
{
	static FSourceChanged SourceChanged;
	return SourceChanged;
}

FSimpleMulticastDelegate& ClingFileScripts::OnBuildStatusChanged()
{
	static FSimpleMulticastDelegate Changed;
	return Changed;
}

FSimpleMulticastDelegate& ClingFileScripts::OnActiveClassChanged()
{
	static FSimpleMulticastDelegate ActiveClassChanged;
	return ActiveClassChanged;
}

ClingFileScripts::FCanReinstanceTypedScript& ClingFileScripts::CanReinstanceTypedScript()
{
	static FCanReinstanceTypedScript Delegate;
	return Delegate;
}

ClingFileScripts::FReinstanceTypedScript& ClingFileScripts::OnReinstanceTypedScript()
{
	static FReinstanceTypedScript Delegate;
	return Delegate;
}

#if WITH_EDITOR && PLATFORM_WINDOWS

#include "ClingLog/ClingLog.h"
#include "ClingAllocationProvider.h"
#include "ClingSavedScriptCompiler.h"
#include "ClingSetting.h"
#include "ClingTypedBuildService.h"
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
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/ScopeLock.h"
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
	FString Id;
	FString ResultPath;
	double Started;
	double FirstVisible = 0;
	int32 NextStage = 0;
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
	bool bStructural;
};

struct FStructuralField
{
	FString Name;
	FString Declaration;
	bool operator==(const FStructuralField&) const = default;
};

struct FStructuralProfile
{
	FString Base;
	TArray<FStructuralField> Fields;
};

FStatus Status;
FClingTypedBuildService Service;
FCriticalSection EnvironmentLock;
FNotebookEnvironment ActiveEnvironment;

void PublishEnvironment(const FJsonObject& Result)
{
	FNotebookEnvironment Next;
	const TSharedPtr<FJsonObject>* Env = nullptr;
	if (Result.TryGetObjectField(TEXT("notebook"), Env) && Env && Env->IsValid() &&
		(*Env)->TryGetStringArrayField(TEXT("arguments"), Next.Arguments) &&
		(*Env)->TryGetStringArrayField(TEXT("libraries"), Next.Libraries) &&
		(*Env)->TryGetStringArrayField(TEXT("pcm"), Next.Modules) && !Next.Modules.IsEmpty())
	{
		(*Env)->TryGetStringField(TEXT("identity"), Next.Identity);
	}
	FScopeLock Lock(&EnvironmentLock);
	ActiveEnvironment = MoveTemp(Next);
}
TArray<FWatch> Watches;
TOptional<FJob> Job;
TOptional<FDeferredAdoption> DeferredAdoption;
FTSTicker::FDelegateHandle Ticker;
uint64 RequestedSerial = 0;
uint64 StartedSerial = 0;
bool bDebugReload = false;
bool bExplicitQueued = false;
double CompileAfter = 0;
FString ActiveCompatibility;
TMap<FName, int32> ActiveDefaults;
TOptional<FStructuralProfile> ActiveStructure;
UClass* ActiveClass = nullptr;
bool bRegistrationNeedsRestart = false;
// UE keeps pointers to native class, CDO and function code after registration.
// Keep every adopted DLL mapped until the process exits.
TArray<void*> AdoptedLibraries;

FString ProfilePath()
{
	return GetProfilePath();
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

void SetStatus(const TCHAR* Phase, FString Message)
{
	Status.Phase = Phase;
	Status.Message = MoveTemp(Message);
	OnBuildStatusChanged().Broadcast();
	UE_LOG(LogCling, Display, TEXT("file_script phase=%s active=%s candidate=%s %s"),
		Phase, *Status.ActiveGeneration, *Status.CandidateGeneration, *Status.Message);
}

bool ReadProfile(FProfile& Result, FString& Error)
{
	// Saved is a generated output. It can be stale, incomplete or copied from
	// another checkout. Never take executable paths or watch roots from it.
	if (!FPaths::FileExists(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json")))
	{
		Result.Roots.Add(ProjectPath(TEXT("Scripts")));
		return true;
	}
	if (!FFileHelper::LoadFileToString(Result.Text, *ProfilePath()))
	{
		Error = FString::Printf(TEXT("Could not read %s."), *ProfilePath());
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
	const FString Bundled = FPaths::ConvertRelativePathToFull(FPaths::EngineDir() /
		TEXT("Binaries/ThirdParty/Python3/3.13/Win64/python.exe"));
	if (FPaths::FileExists(Bundled))
	{
		return Bundled;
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

void QueueBuild(bool bExplicit = false)
{
	DeferredAdoption.Reset();
	++RequestedSerial;
	const double Now = FPlatformTime::Seconds();
	// Editor saves publish all files before queuing. Don't postpone an
	// explicit request when the watcher reports that same save next frame.
	if (bExplicit || !bExplicitQueued)
	{
		bExplicitQueued = bExplicit;
		CompileAfter = Now + (bExplicit ? 0.020 : 0.075);
	}
	if (!Ticker.IsValid())
	{
		Ticker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateStatic(&Tick), 0.016f);
	}
	SetStatus(TEXT("queued"), TEXT("Script changes queued."));
}

void OnFilesChanged(const TArray<FFileChangeData>& Changes)
{
	TSet<FString> Files;
	for (const FFileChangeData& Change : Changes)
	{
		const FString Extension = FPaths::GetExtension(Change.Filename).ToLower();
		if (Extension == TEXT("cpp") || Extension == TEXT("cxx") || Extension == TEXT("cc") ||
			Extension == TEXT("h") || Extension == TEXT("hpp") || Extension == TEXT("inl"))
		{
			Files.Add(Change.Filename);
		}
	}
	if (Files.Num())
	{
		for (const FString& File : Files)
		{
			OnSourceChanged().Broadcast(File);
		}
		QueueBuild();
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
	// Save and Build is also used for a watched file. Re-registering the
	// same paths can cancel the in-flight Windows directory notification.
	if (Profile.bWatch && Profile.Roots.Num() == Watches.Num())
	{
		bool bUnchanged = true;
		for (int32 Index = 0; Index < Watches.Num(); ++Index)
		{
			bUnchanged &= (Watches[Index].Root == Profile.Roots[Index]);
		}
		if (bUnchanged)
		{
			return;
		}
	}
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
	bExplicitQueued = false;
	Status.CandidateGeneration.Reset();
	Status.LogPath.Reset();
	Status.DiagnosticFile.Reset();
	Status.DiagnosticLine = 0;
	Status.DiagnosticColumn = 0;
	Status.Diagnostics.Reset();
	Status.Affected.Reset();
	Status.NewPcms = 0;
	Status.CachedPcms = 0;
	Status.bUpToDate = false;
	Status.BuildStage = TEXT("profile");
	Status.ElapsedMs = 0;
	FProfile Profile;
	FString Error;
	if (!ReadProfile(Profile, Error))
	{
		SetStatus(TEXT("configuration_required"), MoveTemp(Error));
		return false;
	}
	const FString Python = FindPython(Profile.Python);
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
	const FString Driver = Plugin ? FPaths::ConvertRelativePathToFull(Plugin->GetBaseDir() / TEXT("Tools/ScriptCompiler/TypedBuildService.py")) : FString();
	if (Python.IsEmpty() || !FPaths::FileExists(Driver))
	{
		SetStatus(TEXT("configuration_required"), Python.IsEmpty()
			? TEXT("Install Python 3.12 or newer and set the python path in the build profile.")
			: TEXT("The UECling plugin is missing Tools/ScriptCompiler/TypedBuildService.py."));
		return false;
	}
	Status.JobId = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString Directory = JobRoot() / Status.JobId;
	if (!IFileManager::Get().MakeDirectory(*Directory, true))
	{
		SetStatus(TEXT("build_failed"), FString::Printf(TEXT("Cannot create %s."), *Directory));
		return false;
	}
	const FString Result = Directory / TEXT("result.json");
	if (bDebugReload && !FFileHelper::SaveStringToFile(Status.JobId, *(Directory / TEXT("relink"))))
	{
		SetStatus(TEXT("build_failed"), TEXT("Could not request a new DLL for the debugger."));
		return false;
	}
	// Keep one debug format per Editor session. Changing the format also
	// changes the PCM configuration. A manual profile always owns its flags.
	static const bool bFast = !FParse::Param(FCommandLine::Get(), TEXT("UEClingFullDebug")) &&
		(FParse::Param(FCommandLine::Get(), TEXT("UEClingFastDebug")) || GetDefault<UClingSetting>()->bFastScriptDebugInfo);
	Status.DebugInfo = FPaths::FileExists(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json")) ?
		TEXT("Custom") : (bFast ? TEXT("Fast PDB") : TEXT("Full PDB"));
	if (!Service.Submit(Python, Driver, JobRoot(), Status.JobId, bFast, Error))
	{
		SetStatus(TEXT("build_failed"), MoveTemp(Error));
		return false;
	}
	Job.Emplace(FJob{StartedSerial, Status.JobId, Result, FPlatformTime::Seconds()});
	SetStatus(TEXT("building"), bDebugReload ? TEXT("Preparing a fresh DLL for the attached debugger.") : TEXT("Compiling typed C++ scripts."));
	bDebugReload = false;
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
		Status.bUpToDate = Built->IsEmpty();
	}
	const TSharedPtr<FJsonObject>* PcmCache = nullptr;
	if (Result.TryGetObjectField(TEXT("pcm_cache"), PcmCache) && PcmCache->IsValid())
	{
		const TArray<TSharedPtr<FJsonValue>>* Files = nullptr;
		if ((*PcmCache)->TryGetArrayField(TEXT("created"), Files))
		{
			Status.NewPcms = Files->Num();
		}
		if ((*PcmCache)->TryGetArrayField(TEXT("cached"), Files))
		{
			Status.CachedPcms = Files->Num();
		}
	}
	const TArray<TSharedPtr<FJsonValue>>* Diagnostics = nullptr;
	if (!Result.TryGetArrayField(TEXT("diagnostics"), Diagnostics))
	{
		return;
	}
	for (const TSharedPtr<FJsonValue>& Value : *Diagnostics)
	{
		const TSharedPtr<FJsonObject>* Diagnostic = nullptr;
		FDiagnostic Item;
		if (!Value || !Value->TryGetObject(Diagnostic) || !Diagnostic->IsValid() ||
			!(*Diagnostic)->TryGetStringField(TEXT("message"), Item.Message))
		{
			continue;
		}
		(*Diagnostic)->TryGetStringField(TEXT("severity"), Item.Severity);
		(*Diagnostic)->TryGetNumberField(TEXT("line"), Item.Line);
		(*Diagnostic)->TryGetNumberField(TEXT("column"), Item.Column);
		FString File;
		if ((*Diagnostic)->TryGetStringField(TEXT("path"), File) && !File.IsEmpty())
		{
			Item.File = ProjectPath(File);
		}
		Status.Diagnostics.Add(MoveTemp(Item));
	}
	// Surface the real compiler error before a generic stage failure.
	auto Rank = [](const FDiagnostic& Item)
	{
		return (Item.IsError() ? 0 : 2) + (Item.File.IsEmpty() || Item.Line <= 0 ? 1 : 0);
	};
	Status.Diagnostics.StableSort([&Rank](const FDiagnostic& A, const FDiagnostic& B) { return Rank(A) < Rank(B); });
	for (const FDiagnostic& Item : Status.Diagnostics)
	{
		if (Item.Line > 0 && !Item.File.IsEmpty())
		{
			Status.DiagnosticFile = Item.File;
			Status.DiagnosticLine = Item.Line;
			Status.DiagnosticColumn = Item.Column;
			break;
		}
	}
}

bool CanApplyDefaults()
{
	return !IsGarbageCollecting() && !IsAsyncLoading() && !UE::IsSavingPackage() && !GIsTransacting;
}

bool ReadTypes(const FJsonObject& Result, const TCHAR* Field, TArray<FSourceClass>& Classes, TSet<FName>& Paths)
{
	const TArray<TSharedPtr<FJsonValue>>* Entries = nullptr;
	if (!Result.TryGetArrayField(Field, Entries))
	{
		return false;
	}
	for (const TSharedPtr<FJsonValue>& Value : *Entries)
	{
		const TSharedPtr<FJsonObject>* Entry = nullptr;
		const TSharedPtr<FJsonObject>* Source = nullptr;
		FSourceClass Class;
		if (!Value->TryGetObject(Entry) || !(*Entry)->TryGetStringField(TEXT("path"), Class.ClassPath)
			|| !Class.ClassPath.StartsWith(TEXT("/Script/")) || Paths.Contains(FName(Class.ClassPath))
			|| !(*Entry)->TryGetObjectField(TEXT("source"), Source)
			|| !(*Source)->TryGetStringField(TEXT("path"), Class.SourceFile) || Class.SourceFile.IsEmpty()
			|| !(*Source)->TryGetNumberField(TEXT("line"), Class.SourceLine) || Class.SourceLine < 1)
		{
			return false;
		}
		Paths.Add(FName(Class.ClassPath));
		Class.SourceFile = ProjectPath(Class.SourceFile);
		Classes.Add(MoveTemp(Class));
	}
	return true;
}

TOptional<FStructuralProfile> ReadStructure(const FJsonObject& Result)
{
	const TSharedPtr<FJsonObject>* Object = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* Fields = nullptr;
	FStructuralProfile Structure;
	if (!Result.TryGetObjectField(TEXT("structural"), Object) ||
		!(*Object)->TryGetStringField(TEXT("base"), Structure.Base) || Structure.Base.IsEmpty() ||
		!(*Object)->TryGetArrayField(TEXT("fields"), Fields))
	{
		return {};
	}
	TSet<FName> Names;
	for (const TSharedPtr<FJsonValue>& Value : *Fields)
	{
		const TSharedPtr<FJsonObject>* Field = nullptr;
		FStructuralField Record;
		if (!Value->TryGetObject(Field) || !(*Field)->TryGetStringField(TEXT("name"), Record.Name) ||
			Record.Name.IsEmpty() || !(*Field)->TryGetStringField(TEXT("declaration_sha256"), Record.Declaration) ||
			Record.Declaration.IsEmpty() || Names.Contains(FName(Record.Name)))
		{
			return {};
		}
		Names.Add(FName(Record.Name));
		Structure.Fields.Add(MoveTemp(Record));
	}
	return Structure;
}

bool IsAdditiveStructure(const TOptional<FStructuralProfile>& Candidate, const TMap<FName, int32>& Defaults)
{
	if (!ActiveStructure || !Candidate || ActiveStructure->Base != Candidate->Base ||
		Candidate->Fields.Num() != ActiveStructure->Fields.Num() + 1 ||
		!Defaults.Contains(FName(Candidate->Fields.Last().Name)))
	{
		return false;
	}
	for (int32 Index = 0; Index < ActiveStructure->Fields.Num(); ++Index)
	{
		if (ActiveStructure->Fields[Index] != Candidate->Fields[Index])
		{
			return false;
		}
	}
	TArray<UClass*> Descendants;
	GetDerivedClasses(ActiveClass, Descendants);
	return !Descendants.ContainsByPredicate([](const UClass* Class)
	{
		return Class->HasAnyClassFlags(CLASS_Native) && !Class->HasAnyClassFlags(CLASS_NewerVersionExists);
	});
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
	// A mismatched Python service can produce a valid DLL that still uses
	// the CRT. Check the contract before loading any candidate initializers.
	FString AllocationLibrary, AllocationError, CandidateLibrary;
	if (!ClingAllocation::Resolve(AllocationLibrary, AllocationError))
	{
		SetStatus(TEXT("build_failed"), MoveTemp(AllocationError));
		return;
	}
	if (!AllocationLibrary.IsEmpty() &&
		(!Result.TryGetStringField(TEXT("allocation_library"), CandidateLibrary) ||
		 !CandidateLibrary.Equals(FPaths::GetCleanFilename(AllocationLibrary), ESearchCase::IgnoreCase)))
	{
		SetStatus(TEXT("build_failed"), TEXT("This script build did not select the UE allocator. Update the UECling tools and restart the Editor."));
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
		PublishEnvironment(Result);
		SetStatus(TEXT("active"), TEXT("The current generation already matches the sources."));
		return;
	}
	TArray<FSourceClass> Classes, Structs;
	TSet<FName> Paths;
	if (!ReadTypes(Result, TEXT("classes"), Classes, Paths) ||
		(Result.HasField(TEXT("structs")) && !ReadTypes(Result, TEXT("structs"), Structs, Paths)) ||
		(Classes.IsEmpty() && Structs.IsEmpty()))
	{
		SetStatus(TEXT("build_failed"), TEXT("The builder did not supply valid compiled script types."));
		return;
	}
	// A header-only module still has live native struct operations. Never
	// register the same package twice or patch those operations in place.
	const auto MissingNativeStruct = [](const FSourceClass& Entry)
	{
		const auto* Registered = FindObjectSafe<UScriptStruct>(nullptr, *Entry.ClassPath);
		return !Registered || !(Registered->StructFlags & STRUCT_Native) || !Registered->GetCppStructOps();
	};
	const bool bStructsOnly = Classes.IsEmpty();
	if (!Status.ActiveGeneration.IsEmpty() && (!ActiveClass || bStructsOnly))
	{
		SetStatus(TEXT("restart_required"), TEXT("A script struct package is already active. Restart the Editor to install this build."));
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
	TOptional<FStructuralProfile> Structure = ReadStructure(Result);
	const bool bStructural = ActiveClass && Compatibility != ActiveCompatibility;
	if (bStructural && (Classes.Num() != 1 || Status.Classes.Num() != 1 ||
		!CanReinstanceTypedScript().IsBound() || !OnReinstanceTypedScript().IsBound() ||
		!IsAdditiveStructure(Structure, Defaults)))
	{
		SetStatus(TEXT("restart_required"), TEXT("The script declaration or build inputs changed beyond a compatible update. The previous version is still active."));
		return;
	}
	TArray<FName> ChangedDefaults;
	if (ActiveClass && !bStructural)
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
	if (Classes.Num() > 1 && !ChangedDefaults.IsEmpty())
	{
		SetStatus(TEXT("restart_required"), TEXT("Changing defaults in a multi-class script module requires restarting the Editor. The previous version is still active."));
		return;
	}
	if ((bStructsOnly || !ChangedDefaults.IsEmpty() || bStructural) &&
		(!CanApplyDefaults() || (bStructural && !CanReinstanceTypedScript().Execute())))
	{
		DeferredAdoption.Emplace(FDeferredAdoption{Candidate, ProfileText, bStructural});
		SetStatus(TEXT("waiting_for_safe_update"), TEXT("Waiting for a safe editor state before adopting the script generation."));
		return;
	}
	void* Handle = FPlatformProcess::GetDllHandle(*Dll);
	if (!Handle)
	{
		SetStatus(TEXT("load_failed"), TEXT("Could not load the candidate DLL. See the Output Log for missing dependencies."));
		return;
	}
	if (bStructural)
	{
		using FValidate = bool (*)(UClass*);
		using FInstall = UClass* (*)(UClass*);
		const FValidate Validate = reinterpret_cast<FValidate>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingCanReinstanceTypedScript")));
		const FInstall Install = reinterpret_cast<FInstall>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingReinstanceTypedScript")));
		if (!Validate || !Install || !Validate(ActiveClass))
		{
			FPlatformProcess::FreeDllHandle(Handle);
			SetStatus(TEXT("restart_required"), TEXT("The candidate cannot safely replace the active native class. The previous version is still active."));
			return;
		}
		UClass* Replacement = nullptr;
		bool bEnteredRegistration = false;
		const bool bApplied = OnReinstanceTypedScript().Execute(ActiveClass, [&]()
		{
			bEnteredRegistration = true;
			Replacement = Install(ActiveClass);
			return Replacement;
		});
		if (!bApplied || !Replacement)
		{
			if (bEnteredRegistration)
			{
				AdoptedLibraries.Add(Handle);
				bRegistrationNeedsRestart = true;
			}
			else
			{
				FPlatformProcess::FreeDllHandle(Handle);
			}
			SetStatus(TEXT("restart_required"), TEXT("Typed script reinstancing could not be completed. Restart the Editor before loading another generation."));
			return;
		}
		ActiveClass = Replacement;
	}
	else if (bStructsOnly)
	{
		using FInstallStructs = bool (*)();
		const auto Install = reinterpret_cast<FInstallStructs>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingInstallScriptStructs")));
		if (!Install)
		{
			FPlatformProcess::FreeDllHandle(Handle);
			SetStatus(TEXT("load_failed"), TEXT("This DLL does not export the script struct installer."));
			return;
		}
		if (!Install() || Structs.ContainsByPredicate(MissingNativeStruct))
		{
			AdoptedLibraries.Add(Handle);
			bRegistrationNeedsRestart = true;
			SetStatus(TEXT("load_failed"), TEXT("UE could not register the script structs. Restart the Editor before retrying."));
			return;
		}
	}
	else if (ActiveClass)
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
		if (!ActiveClass || ActiveClass->GetPathName() != Classes[0].ClassPath ||
			Structs.ContainsByPredicate(MissingNativeStruct) || Classes.ContainsByPredicate([](const FSourceClass& Entry)
		{
			const UClass* Registered = FindObjectSafe<UClass>(nullptr, *Entry.ClassPath);
			return !Registered || !Registered->HasAllClassFlags(CLASS_Native | CLASS_Constructed);
		}))
		{
			// Once called, the installer may have entered UE's compiled-in registry.
			AdoptedLibraries.Add(Handle);
			bRegistrationNeedsRestart = true;
			SetStatus(TEXT("load_failed"), TEXT("UE did not register all script types. Restart the Editor before retrying."));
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
	ActiveStructure = MoveTemp(Structure);
	Status.ActiveGeneration = Generation;
	PublishEnvironment(Result);
	const bool bEntryChanged = bStructural || Status.Classes != Classes;
	Status.Classes = MoveTemp(Classes);
	const auto& Entry = bStructsOnly ? Structs[0] : Status.Classes[0];
	Status.ClassPath = bStructsOnly ? FString() : Entry.ClassPath;
	Status.SourceFile = Entry.SourceFile;
	Status.SourceLine = Entry.SourceLine;
	SetStatus(TEXT("active"), bStructsOnly
		? FString::Printf(TEXT("%d script structs are active."), Structs.Num()) : Status.Classes.Num() == 1
		? FString::Printf(TEXT("%s is active."), *Status.ClassPath)
		: FString::Printf(TEXT("%d script classes are active."), Status.Classes.Num()));
	if (bEntryChanged)
	{
		OnActiveClassChanged().Broadcast();
	}
}

void FinishBuild(FJob& Finished, const FString& Text)
{
	if (Finished.Serial != RequestedSerial)
	{
		return;
	}
	const FString Directory = FPaths::GetPath(Finished.ResultPath);
	Status.LogPath = Directory / TEXT("compiler.log");
	Status.ElapsedMs = (FPlatformTime::Seconds() - Finished.Started) * 1000;
	FString ReplyId;
	TSharedPtr<FJsonObject> Result;
	if (Text.IsEmpty() || !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Result) || !Result.IsValid() ||
		!Result->TryGetStringField(TEXT("job"), ReplyId) || ReplyId != Finished.Id)
	{
		if (!FPaths::FileExists(Status.LogPath))
		{
			Status.LogPath = Service.GetDirectory() / TEXT("error.log");
		}
		Service.Stop();
		const TCHAR* Reason = Text.IsEmpty() ? TEXT("No readable result") :
			(ReplyId.IsEmpty() ? TEXT("Invalid result") : TEXT("Result belongs to a different job"));
		SetStatus(TEXT("build_failed"), FString::Printf(TEXT("%s for script build %s. See %s."), Reason, *Finished.Id, *Status.LogPath));
		return;
	}
	Result->TryGetStringField(TEXT("stage"), Status.BuildStage);
	Result->TryGetNumberField(TEXT("service_pid"), Status.ServicePid);
	RecordDiagnostics(*Result);
	bool bSucceeded = false;
	Result->TryGetBoolField(TEXT("ok"), bSucceeded);
	if (bSucceeded)
	{
		FString InputProfile, CurrentProfile;
		if (!FFileHelper::LoadFileToString(InputProfile, *(Directory / TEXT("profile.json"))) ||
			!FFileHelper::LoadFileToString(CurrentProfile, *ProfilePath()) || CurrentProfile != InputProfile)
		{
			QueueBuild();
			return;
		}
		Adopt(Result.ToSharedRef(), InputProfile);
	}
	else
	{
		FString Stage;
		Result->TryGetStringField(TEXT("stage"), Stage);
		SetStatus(TEXT("build_failed"), Status.Diagnostics.Num() ? Status.Diagnostics[0].Message :
			FString::Printf(TEXT("Script build failed during %s. See %s."), *Stage, *Status.LogPath));
	}
}

bool Tick(float)
{
	if (Job.IsSet())
	{
		const double Now = FPlatformTime::Seconds();
		const double Elapsed = Now - Job->Started;
		const FString Directory = FPaths::GetPath(Job->ResultPath);
		const bool bReady = FPaths::FileExists(Directory / TEXT("result.ready"));
		if (!bReady && !FPaths::FileExists(Job->ResultPath) && Service.IsRunning() && Elapsed < 600.0)
		{
			Status.ElapsedMs = Elapsed * 1000;
			// Stages are immutable. A reader holding one progress file can
			// never block the next transition, even on Win32. Bound per-frame work.
			for (int32 N = 0; N < 8; ++N)
			{
				const FString File = Directory / FString::Printf(TEXT("stage-%d.json"), Job->NextStage);
				FString StageText;
				TSharedPtr<FJsonObject> Stage;
				if (!FPaths::FileExists(File) || !FFileHelper::LoadFileToString(StageText, *File) ||
					!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(StageText), Stage) || !Stage.IsValid())
				{
					break;
				}
				++Job->NextStage;
				Stage->TryGetStringField(TEXT("stage"), Status.BuildStage);
			}
			return true;
		}
		FString ResultText;
		if (bReady || FPaths::FileExists(Job->ResultPath))
		{
			// Retry on later frames, never sleep the editor game thread. A
			// legacy service without the marker is readable after a short grace.
			if (!Job->FirstVisible)
			{
				Job->FirstVisible = Now;
			}
			if (!bReady && Now - Job->FirstVisible < 0.05)
			{
				return true;
			}
			if ((!FFileHelper::LoadFileToString(ResultText, *Job->ResultPath) || ResultText.IsEmpty()) &&
				Now - Job->FirstVisible < 0.5)
			{
				return true;
			}
		}
		FJob Finished = MoveTemp(Job.GetValue());
		Job.Reset();
		FinishBuild(Finished, ResultText);
	}
	if (DeferredAdoption.IsSet())
	{
		if (!CanApplyDefaults() || (DeferredAdoption->bStructural && CanReinstanceTypedScript().IsBound() && !CanReinstanceTypedScript().Execute()))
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

bool GetNotebookEnvironment(FNotebookEnvironment& Out)
{
	FScopeLock Lock(&EnvironmentLock);
	if (ActiveEnvironment.Identity.IsEmpty())
	{
		return false;
	}
	Out = ActiveEnvironment;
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
		QueueBuild(true);
	}
	else
	{
		SetStatus(TEXT("configuration_required"), MoveTemp(Error));
	}
}

void RequestDebugReload()
{
	if (!Status.ActiveGeneration.IsEmpty() && !bRegistrationNeedsRestart)
	{
		bDebugReload = true;
		RequestBuild();
	}
}

void StartWatching()
{
	if (!GIsEditor || IsRunningCommandlet())
	{
		return;
	}
	if (FPaths::FileExists(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json")))
	{
		RequestBuild();
		return;
	}
	const FString Folder = ProjectPath(TEXT("Scripts"));
	if (!FPaths::DirectoryExists(Folder))
	{
		return;
	}
	TArray<FString> Headers;
	IFileManager::Get().FindFilesRecursive(Headers, *Folder, TEXT("*.h"), true, false);
	for (const FString& File : Headers)
	{
		FString Text;
		if (FFileHelper::LoadFileToString(Text, *File) && Text.Contains(FPaths::GetBaseFilename(File) + TEXT(".generated.h\"")))
		{
			RequestBuild();
			return;
		}
	}
	// An empty Scripts folder is valid before the first asset is saved.
	FProfile Profile;
	Profile.Roots.Add(Folder);
	WatchProfile(Profile);
}

void StopWatching()
{
	ClearWatches();
	DeferredAdoption.Reset();
	FTSTicker::RemoveTicker(Ticker);
	Ticker.Reset();
	Service.Stop();
	Job.Reset();
}

bool HasBuildWork()
{
	return Job.IsSet();
}

bool HasInstalledClass()
{
	return !AdoptedLibraries.IsEmpty() || bRegistrationNeedsRestart;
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
void ClingFileScripts::RequestDebugReload() {}
void ClingFileScripts::StartWatching() {}
void ClingFileScripts::StopWatching() {}
bool ClingFileScripts::HasBuildWork() { return false; }
bool ClingFileScripts::HasInstalledClass() { return false; }

#endif
