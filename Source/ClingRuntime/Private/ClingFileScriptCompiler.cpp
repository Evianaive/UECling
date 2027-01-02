#include "ClingFileScriptCompiler.h"
#include "ClingCompileTrace.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptReflection.h"
#include "ClingFunctionReload.h"
#include "ClingNativeMigration.h"
#include "ClingScriptLifecycle.h"
#include "Misc/ScopeExit.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"

FString ClingFileScripts::GetProfilePath()
{
	const FString Manual = FPaths::ConvertRelativePathToFull(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json"));
	return FPaths::FileExists(Manual) ? Manual : FPaths::ConvertRelativePathToFull(
		FPaths::ProjectSavedDir() / TEXT("UECling/FileScripts/UEClingTypedScripts.json"));
}

// Match the managed profile's entry point (CreateTypedProfile._reflected_headers).
// A helper .cpp or a .h without its own generated include cannot start a package.
bool ClingFileScripts::ReadScriptHeader(const FString& File, FString& Text)
{
	if (!File.EndsWith(TEXT(".h")) || File.EndsWith(TEXT(".generated.h"))) return false;
	const FString Generated = FPaths::GetBaseFilename(File) + TEXT(".generated.h");
	if (!FFileHelper::LoadFileToString(Text, *File) || !Text.Contains(Generated)) return false;
	const TCHAR* Cursor = *Text;
	FString Line;
	while (FParse::Line(&Cursor, Line))
	{
		Line.TrimStartInline();
		if (!Line.RemoveFromStart(TEXT("#"))) continue;
		Line.TrimStartInline();
		if (!Line.RemoveFromStart(TEXT("include"), ESearchCase::CaseSensitive)) continue;
		Line.TrimStartInline();
		if (Line.StartsWith(TEXT("\"") + Generated + TEXT("\""))) return true;
		FString Name;
		if (Line.RemoveFromStart(TEXT("<")) && Line.Split(TEXT(">"), &Name, nullptr) &&
			Name.TrimStartAndEnd().Equals(Generated, ESearchCase::IgnoreCase)) return true;
	}
	return false;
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

ClingFileScripts::FCheckScriptPropertyUsers& ClingFileScripts::OnCheckScriptPropertyUsers()
{
	static FCheckScriptPropertyUsers Delegate;
	return Delegate;
}

ClingFileScripts::FExtendScriptSchema& ClingFileScripts::OnExtendScriptSchema()
{
	static FExtendScriptSchema Delegate;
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
#include "ClingFileScriptStartup.h"
#include "ClingInterpreterWorker.h"
#include "ClingSavedScriptCompiler.h"
#include "ClingSetting.h"
#include "ClingTypedBuildService.h"
#include "ClingPythonRuntime.h"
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
#include "Misc/Guid.h"
#include "Misc/CommandLine.h"
#include "Misc/ScopeLock.h"
#include "Misc/ScopedSlowTask.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "UObject/Class.h"
#include "UObject/PropertyAccessUtil.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"
#include "Windows/WindowsHWrapper.h"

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

// Watch the private job directory only while a request is in flight. The
// notification is a hint to run the normal game-thread checks sooner. No
// delegate, worker thread or completion callback can outlive this job.
class FResultWatch final : public FNoncopyable
{
public:
	explicit FResultWatch(const FString& Directory)
	{
		if (FPlatformMisc::GetEnvironmentVariable(TEXT("UECLING_RESULT_WAKE")) != TEXT("poll"))
		{
			Change = ::FindFirstChangeNotificationW(*FPaths::ConvertRelativePathToFull(Directory),
				false, FILE_NOTIFY_CHANGE_FILE_NAME);
		}
	}

	~FResultWatch() { Close(); }

	bool Changed()
	{
		if (Change == INVALID_HANDLE_VALUE) return false;
		const DWORD Wait = ::WaitForSingleObject(Change, 0);
		if (Wait == WAIT_TIMEOUT) return false;
		// Re-arm before inspecting the files, including when the first
		// notification was an unrelated stage file or the result.json rename.
		if (Wait != WAIT_OBJECT_0 || !::FindNextChangeNotification(Change)) Close();
		return true;
	}

private:
	void Close()
	{
		if (Change != INVALID_HANDLE_VALUE)
		{
			::FindCloseChangeNotification(Change);
			Change = INVALID_HANDLE_VALUE;
		}
	}

	HANDLE Change = INVALID_HANDLE_VALUE;
};

struct FJob
{
	uint64 Serial;
	FString Id;
	FString ResultPath;
	double Started;
	double FirstVisible = 0;
	int32 NextStage = 0;
	TMap<FString, TArray<uint8>> Published;
	TUniquePtr<FResultWatch> ResultWatch;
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
	FString ResultText;
	bool bStructural;
};

struct FStructuralField
{
	FString Name;
	FString Declaration;
	FString CppType;
	FString Owner;
	TOptional<int32> Literal;
	bool operator==(const FStructuralField&) const = default;
};

struct FStructuralProfile
{
	FString Base;
	FString DefaultBase;
	FString MethodBase;
	TMap<FString, TMap<FName, FString>> Methods;
	TArray<FString> Targets;
	TArray<FStructuralField> Fields;
};

FStatus Status;
FClingTypedBuildService Service;
FClingTypedBuildService NativeEditorService(FClingTypedBuildService::EQueue::NativeEditor);
FCriticalSection NativeEditorLock;
FCriticalSection EnvironmentLock;
FNotebookEnvironment ActiveEnvironment;
// Editor status is game-thread owned. Expose only its phase to background session creation.
FString EnvironmentPhase;

bool ReadEnvironment(const FJsonObject& Object, FNotebookEnvironment& Out)
{
	return Object.TryGetStringArrayField(TEXT("arguments"), Out.Arguments) && !Out.Arguments.IsEmpty()
		&& Object.TryGetStringArrayField(TEXT("libraries"), Out.Libraries)
		&& Object.TryGetStringArrayField(TEXT("pcm"), Out.Modules) && !Out.Modules.IsEmpty()
		&& Object.TryGetStringField(TEXT("identity"), Out.Identity) && !Out.Identity.IsEmpty();
}

void PublishEnvironment(const FJsonObject& Result, const FReflection& Definitions)
{
	FNotebookEnvironment Next;
	const TSharedPtr<FJsonObject>* Env = nullptr;
	if (Result.TryGetObjectField(TEXT("notebook"), Env) && Env && Env->IsValid() && !ReadEnvironment(**Env, Next))
	{
		Next = {};
	}
	// Even a Core/CoreUObject-only asset needs its generated declarations in
	// an interactive Actor method. Accept only the active package's UHT output.
	FString Generated;
	if ((!Definitions.Classes.IsEmpty() || !Definitions.Structs.IsEmpty())
		&& Result.TryGetStringField(TEXT("script_generated_include"), Generated) && !FPaths::IsRelative(Generated))
	{
		const auto& First = Definitions.Classes.IsEmpty() ? Definitions.Structs[0] : Definitions.Classes[0];
		const FString Module = FPaths::GetBaseFilename(First.ClassPath);
		const FString Root = FPaths::ProjectSavedDir() / TEXT("UECling") / (TEXT("TypedActions-") + Module) / TEXT("typed-current");
		FPaths::NormalizeDirectoryName(Generated);
		if (!Module.IsEmpty() && FPaths::IsSamePath(FPaths::GetPath(Generated), Root))
		{
			const FString Define = TEXT("-D") + Module.ToUpper();
			Next.ScriptHeaderArguments = {TEXT("-iquote"), Generated, Define + TEXT("_API="), Define + TEXT("_NON_ATTRIBUTED_API=")};
		}
	}
	FScopeLock Lock(&EnvironmentLock);
	ActiveEnvironment = MoveTemp(Next);
}
TArray<FWatch> Watches;
bool bAwaitingFirstHeader = false;
TOptional<FJob> Job;
// Saves can be coalesced while an older job is still running. The two clocks
// must remain independent, including time spent waiting for safe adoption.
TUniquePtr<FClingCompileTrace> QueuedTrace, ActiveTrace;

static void CloseTrace(const FString& State)
{
	if (ActiveTrace) ActiveTrace->Finish(State);
	ActiveTrace.Reset();
}

static TUniquePtr<FClingCompileTrace> NewFileTrace()
{
	return MakeUnique<FClingCompileTrace>(TEXT("TypedScript"), FApp::GetProjectName(),
		TEXT("Profile  >  PCH  >  Generate  >  Modules  >  Compile (PCM as needed)  >  Link  >  Verify  >  Adopt"));
}
TOptional<FDeferredAdoption> DeferredAdoption;
FTSTicker::FDelegateHandle Ticker;
double NextBuildPoll = 0;
uint64 RequestedSerial = 0;
uint64 StartedSerial = 0;
bool bDebugReload = false;
bool bExplicitQueued = false;
double CompileAfter = 0;
FString ActiveCompatibility;
TSharedPtr<FJsonObject> ActiveNativeLayout;
struct FStructAppendProfile
{
	FString Base;
	TMap<FString, FString> Mirrors;
};
FStructAppendProfile ActiveAppend;
struct FClassAppendProfile
{
	FString Base;
	TMap<FString, FString> Units;
};
FClassAppendProfile ActiveClassAppend;
TMap<FName, int32> ActiveDefaults;
TOptional<FStructuralProfile> ActiveStructure;
TOptional<FStructuralProfile> ActivePropertyLayout;
TOptional<FStructuralProfile> ActiveSchemaLayout;
// Track the DLL which actually registered each class. Sibling and body
// updates may use other DLLs. AdoptedLibraries pins the registration records.
TMap<FString, const FClassRegistrationInfo*> PropertyOwners;
UClass* ActiveClass = nullptr;
// After partial native registration the old registry can no longer be used
// as a migration source. Fresh session packages remain independently usable.
bool bCanonicalBlocked = false;
FName StartupPackage;
bool bWaitingOnImport = false;
bool bWaitingForFactory = false;
TMap<FString, TArray<uint8>> PendingPublished;
// A synchronous factory can finish several builds before the directory
// watcher ticks. Match exact bytes only through the following frame.
TMap<FString, TArray<uint8>> FactoryPublished;
uint64 FactoryFrame = 0;
FReflection ActiveDefinitions;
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
	{
		FScopeLock Lock(&EnvironmentLock);
		EnvironmentPhase = Phase;
	}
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
		Result.Roots.Add(ProjectPath(SourceDirectory()));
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
			Error = TEXT("python must point to a Python 3.11 or newer executable.");
			return false;
		}
		Result.Python = ProjectPath(Python);
	}
	Json->TryGetBoolField(TEXT("watch"), Result.bWatch);
	return true;
}


bool Tick(float);

void QueueBuild(bool bExplicit = false)
{
	PendingPublished.Reset();
	if (!bExplicit || GFrameCounter > FactoryFrame + 1) FactoryPublished.Reset();
	// The first save can happen well after startup, from either the editor or an IDE.
	if (StartupPackage.IsNone()) StartupPackage = Startup::PackageName();
	bAwaitingFirstHeader = false;
	if (DeferredAdoption) CloseTrace(TEXT("superseded"));
	if (!QueuedTrace)
	{
		QueuedTrace = NewFileTrace();
		QueuedTrace->Step(TEXT("Queued"));
	}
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
		NextBuildPoll = 0;
		Ticker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateStatic(&Tick));
	}
	SetStatus(TEXT("queued"), Job ? TEXT("New changes queued. The current build will finish without being applied.") :
		TEXT("Script changes queued."));
}

bool MatchesPublishedSave(const FString& File)
{
	const FString Path = FPaths::ConvertRelativePathToFull(File);
	const TArray<uint8>* Written = Job && Job->Serial == RequestedSerial ? Job->Published.Find(Path) : nullptr;
	if (!Written) Written = PendingPublished.Find(Path);
	if (!Written && GFrameCounter <= FactoryFrame + 1) Written = FactoryPublished.Find(Path);
	TArray<uint8> Current;
	return Written && FFileHelper::LoadFileToArray(Current, *File) && Current == *Written;
}

bool IsScriptHeader(const FString& File)
{
	FString Text;
	return ReadScriptHeader(File, Text);
}

bool HasScriptHeader(const FString& Directory)
{
	TArray<FString> Headers;
	IFileManager::Get().FindFilesRecursive(Headers, *Directory, TEXT("*.h"), true, false);
	return Headers.ContainsByPredicate(&IsScriptHeader);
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
		bool bAllPublished = true;
		bool bCanBuild = !bAwaitingFirstHeader;
		for (const FString& File : Files)
		{
			OnSourceChanged().Broadcast(File);
			bCanBuild = bCanBuild || IsScriptHeader(File);
			bAllPublished = bAllPublished && MatchesPublishedSave(File);
		}
		if (!bCanBuild) return;
		if (!bAllPublished)
		{
			QueueBuild();
		}
		else
		{
			UE_LOG(LogCling, Log, TEXT("file_script watcher=published files=%d job=%s"), Files.Num(), *Status.JobId);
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

// Do not create a source directory or poll the file system for an unused plugin.
// Once the directory exists, subscribe before checking for files already written
// in the same IDE save or copied in with the directory.
bool WatchScriptFolder(const FString& Folder)
{
	if (!FPaths::DirectoryExists(Folder)) return false;
	FProfile Profile;
	Profile.Roots.Add(Folder);
	WatchProfile(Profile);
	return HasScriptHeader(Folder);
}

void WatchForFirstFolder(FString Folder)
{
	// Only subscribe to direct children of the nearest existing ancestor.
	// Follow a multi-level folder created one component at a time by an IDE.
	FString Child = Folder;
	FString Parent = FPaths::GetPath(Child);
	while (!Parent.IsEmpty() && !FPaths::DirectoryExists(Parent))
	{
		const FString Next = FPaths::GetPath(Parent);
		if (Parent == Next) return;
		Child = Parent;
		Parent = Next;
	}
	if (Parent.IsEmpty()) return;
	FDirectoryWatcherModule* Module = FModuleManager::LoadModulePtr<FDirectoryWatcherModule>(TEXT("DirectoryWatcher"));
	IDirectoryWatcher* Watcher = Module ? Module->Get() : nullptr;
	FDelegateHandle Handle;
	const auto Changed = IDirectoryWatcher::FDirectoryChanged::CreateLambda([Folder, Child](const TArray<FFileChangeData>& Changes)
	{
		for (const FFileChangeData& Change : Changes)
		{
			if (FPaths::IsSamePath(Change.Filename, Child) && FPaths::DirectoryExists(Child))
			{
				const FString Destination = Folder;
				ClearWatches();
				if (!FPaths::DirectoryExists(Destination)) WatchForFirstFolder(Destination);
				if (WatchScriptFolder(Destination)) QueueBuild();
				break;
			}
		}
	});
	if (Watcher && Watcher->RegisterDirectoryChangedCallback_Handle(Parent, Changed, Handle,
		IDirectoryWatcher::WatchOptions::IncludeDirectoryChanges | IDirectoryWatcher::WatchOptions::IgnoreChangesInSubtree))
	{
		Watches.Add({Parent, Handle});
		// An intermediate directory may have appeared before we subscribed.
		// The caller rechecks the final directory after this returns.
		if (Child != Folder && FPaths::DirectoryExists(Child))
		{
			ClearWatches();
			WatchForFirstFolder(Folder);
		}
	}
	else
	{
		UE_LOG(LogCling, Warning, TEXT("file_script cannot watch for %s. Use Build Scripts after creating it."), *Folder);
	}
}

FString BuildDriver()
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
	return Plugin ? FPaths::ConvertRelativePathToFull(Plugin->GetBaseDir() / TEXT("Tools/ScriptCompiler/TypedBuildService.py")) : FString();
}

using ClingNativePcm::UseFastDebugInfo;

bool LaunchBuild(TMap<FString, TArray<uint8>> Published = {})
{
	auto Trace = QueuedTrace ? MoveTemp(QueuedTrace) : NewFileTrace();
	Trace->Step(TEXT("Prepare request"));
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
	const FString Python = ClingPython::ConfiguredPath(Profile.Python);
	const FString Driver = BuildDriver();
	if (!FPaths::FileExists(Driver))
	{
		SetStatus(TEXT("configuration_required"), TEXT("The UECling plugin is missing Tools/ScriptCompiler/TypedBuildService.py."));
		return false;
	}
	Status.JobId = Trace->GetId();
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
	// Capture the setting for this job before notifying the long-lived compiler.
	// Plugin-managed profiles default to lazy lookup. A custom profile owns its map policy.
	if (!GetDefault<UClingSetting>()->bLazyModuleHeaderLookup &&
		!FPaths::FileExists(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json")) &&
		!FFileHelper::SaveStringToFile(Status.JobId, *(Directory / TEXT("plain-module-headers"))))
	{
		SetStatus(TEXT("build_failed"), TEXT("Could not set the module header lookup mode."));
		return false;
	}
	const bool bFast = UseFastDebugInfo();
	if (!bDebugReload && !Status.ActiveGeneration.IsEmpty() && !Service.CanReuse(Python, Driver, bFast))
	{
		// A working class has already been restored. This is an optional
		// scheduling hint for its background validation, never a cache key.
		FFileHelper::SaveStringToFile(Status.JobId, *(Directory / TEXT("restored-generation")));
	}
	Status.DebugInfo = FPaths::FileExists(FPaths::ProjectConfigDir() / TEXT("UEClingTypedScripts.json")) ?
		TEXT("Custom") : (bFast ? TEXT("Fast PDB") : TEXT("Full PDB"));
	auto Watch = MakeUnique<FResultWatch>(Directory);
	Trace->Step(TEXT("Build service"));
	if (!Service.Submit(Python, Driver, JobRoot(), Status.JobId, bFast, Error))
	{
		Status.BuildStage = TEXT("service");
		SetStatus(TEXT("configuration_required"), MoveTemp(Error));
		return false;
	}
	ActiveTrace = MoveTemp(Trace);
	Job.Emplace(FJob{StartedSerial, Status.JobId, Result, FPlatformTime::Seconds(), 0, 0, MoveTemp(Published), MoveTemp(Watch)});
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

bool ReadTypes(const FJsonObject& Result, const TCHAR* Key, TArray<FSourceClass>& Classes, TSet<FName>& Paths)
{
	const TArray<TSharedPtr<FJsonValue>>* Entries = nullptr;
	if (!Result.TryGetArrayField(Key, Entries))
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

FClassAppendProfile ReadClassAppend(const FJsonObject& Result)
{
	const TSharedPtr<FJsonObject>* Object = nullptr;
	const TSharedPtr<FJsonObject>* Units = nullptr;
	FClassAppendProfile Profile;
	if (!Result.TryGetObjectField(TEXT("class_append"), Object) || !Object->IsValid() ||
		!(*Object)->TryGetStringField(TEXT("base"), Profile.Base) || Profile.Base.Len() != 64 ||
		!(*Object)->TryGetObjectField(TEXT("units"), Units) || !Units->IsValid()) return {};
	for (const auto& Entry : (*Units)->Values)
	{
		const FString File = ProjectPath(FString(Entry.Key));
		FString Digest;
		if (!Entry.Value || !Entry.Value->TryGetString(Digest) || Digest.Len() != 64 ||
			Profile.Units.Contains(File)) return {};
		Profile.Units.Add(File, MoveTemp(Digest));
	}
	return Profile;
}

FString FindClassAddition(const FClassAppendProfile& Next, const FReflection& Types)
{
	// A factory creates one header and its .cpp. Keep the existing declaration
	// identities and all the old translation units, including their inputs.
	if (Next.Base.IsEmpty() || Next.Base != ActiveClassAppend.Base || ActiveClassAppend.Units.IsEmpty() ||
		Types.Classes.Num() != ActiveDefinitions.Classes.Num() + 1 || Types.Structs != ActiveDefinitions.Structs ||
		Next.Units.Num() != ActiveClassAppend.Units.Num() + 2) return {};
	for (const auto& Unit : ActiveClassAppend.Units)
	{
		if (Next.Units.FindRef(Unit.Key) != Unit.Value) return {};
	}
	for (const FSourceClass& Old : ActiveDefinitions.Classes)
	{
		if (!Types.Classes.Contains(Old)) return {};
	}
	for (const FSourceClass& Added : Types.Classes)
	{
		if (ActiveDefinitions.Classes.Contains(Added)) continue;
		const FString& File = Added.SourceFile;
		const FString Body = FPaths::ChangeExtension(File, TEXT("cpp"));
		if (FPaths::GetPath(File) != ProjectPath(SourceDirectory() / TEXT("ScriptBlueprints")) ||
			Added.ClassPath != StartupPackage.ToString() + TEXT(".") + FPaths::GetBaseFilename(File) ||
			ActiveClassAppend.Units.Contains(File) || ActiveClassAppend.Units.Contains(Body) ||
			!Next.Units.Contains(File) || !Next.Units.Contains(Body)) return {};
		return Added.ClassPath;
	}
	return {};
}

FStructAppendProfile ReadStructAppend(const FJsonObject& Result, const FReflection& Types)
{
	const TSharedPtr<FJsonObject>* Object = nullptr;
	const TSharedPtr<FJsonObject>* Mirrors = nullptr;
	FStructAppendProfile Profile;
	if (!Result.TryGetObjectField(TEXT("struct_append"), Object) || !Object->IsValid()
		|| !(*Object)->TryGetStringField(TEXT("base"), Profile.Base) || Profile.Base.Len() != 64
		|| !(*Object)->TryGetObjectField(TEXT("mirrors"), Mirrors) || !Mirrors->IsValid()) return {};
	for (const auto& Entry : (*Mirrors)->Values)
	{
		const FString Path(Entry.Key);
		FString Key;
		if (!Entry.Value || !Entry.Value->TryGetString(Key) || Key.Len() != 64
			|| !Types.Structs.ContainsByPredicate([&](const FSourceClass& S) { return S.ClassPath == Path; })) return {};
		Profile.Mirrors.Add(Path, MoveTemp(Key));
	}
	return Profile;
}

TArray<FString> FindStructAdditions(const FStructAppendProfile& Next, const FReflection& Types)
{
	// Old declarations, generated headers, methods, inputs and class identities
	// must all agree. Only extra, independently owned data mirrors are eligible.
	if (Next.Base.IsEmpty() || Next.Base != ActiveAppend.Base || Types.Classes != ActiveDefinitions.Classes
		|| Types.Structs.Num() <= ActiveDefinitions.Structs.Num()) return {};
	for (const auto& Pair : ActiveAppend.Mirrors)
	{
		if (Next.Mirrors.FindRef(Pair.Key) != Pair.Value) return {};
	}
	for (const FSourceClass& Old : ActiveDefinitions.Structs)
	{
		if (!Types.Structs.Contains(Old)) return {};
	}
	TArray<FString> Names;
	for (const FSourceClass& Item : Types.Structs)
	{
		if (ActiveDefinitions.Structs.Contains(Item)) continue;
		FString Package, Name;
		if (!Next.Mirrors.Contains(Item.ClassPath) || !Item.ClassPath.Split(TEXT("."), &Package, &Name)
			|| Name.IsEmpty()) return {};
		Names.Add(MoveTemp(Name));
	}
	return Names;
}

TOptional<FStructuralProfile> ReadStructure(const FJsonObject& Result, const TCHAR* Layout = nullptr)
{
	const bool bProperties = Layout != nullptr;
	const TSharedPtr<FJsonObject>* Object = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* Fields = nullptr;
	FStructuralProfile Structure;
	if (!Result.TryGetObjectField(Layout ? Layout : TEXT("structural"), Object) || !Object->IsValid() ||
		!(*Object)->TryGetStringField(TEXT("base"), Structure.Base) || Structure.Base.IsEmpty() ||
		!(*Object)->TryGetArrayField(TEXT("fields"), Fields))
	{
		return {};
	}
	if (bProperties && (!(*Object)->TryGetStringArrayField(TEXT("targets"), Structure.Targets) || Structure.Targets.IsEmpty()))
	{
		return {};
	}
	(*Object)->TryGetStringField(TEXT("default_base"), Structure.DefaultBase);
	if ((*Object)->TryGetStringField(TEXT("method_base"), Structure.MethodBase))
	{
		const TSharedPtr<FJsonObject>* Owners = nullptr;
		if (Structure.MethodBase.Len() != 64 || !(*Object)->TryGetObjectField(TEXT("methods"), Owners) ||
			!Owners->IsValid()) return {};
		for (const auto& Owner : (*Owners)->Values)
		{
			const FString Path(Owner.Key);
			const TSharedPtr<FJsonObject>* Entries = nullptr;
			if (!Structure.Targets.Contains(Path) || !Owner.Value || !Owner.Value->TryGetObject(Entries) ||
				!Entries->IsValid()) return {};
			auto& Functions = Structure.Methods.Add(Path);
			for (const auto& Entry : (*Entries)->Values)
			{
				const FString Method(Entry.Key);
				FString Signature;
				if (Method.IsEmpty() || Method.Len() >= NAME_SIZE || !Entry.Value ||
					!Entry.Value->TryGetString(Signature) || Signature.Len() != 64) return {};
				const FName Name(*Method);
				if (Name.IsNone() || Functions.Contains(Name)) return {};
				Functions.Add(Name, MoveTemp(Signature));
			}
		}
	}
	TSet<FName> Names;
	for (const TSharedPtr<FJsonValue>& Value : *Fields)
	{
		const TSharedPtr<FJsonObject>* Field = nullptr;
		FStructuralField Record;
		if (!Value || !Value->TryGetObject(Field) || !Field->IsValid() || !(*Field)->TryGetStringField(TEXT("name"), Record.Name) ||
			Record.Name.IsEmpty() || !(*Field)->TryGetStringField(TEXT("declaration_sha256"), Record.Declaration) ||
			Record.Declaration.IsEmpty() ||
			(bProperties && (!(*Field)->TryGetStringField(TEXT("cpp_type"), Record.CppType) || Record.CppType.IsEmpty() ||
				!(*Field)->TryGetStringField(TEXT("owner"), Record.Owner) || !Structure.Targets.Contains(Record.Owner))))
		{
			return {};
		}
		int32 Literal;
		if (!Structure.DefaultBase.IsEmpty() && (*Field)->TryGetNumberField(TEXT("literal"), Literal))
		{
			Record.Literal = Literal;
		}
		const FName ScopedName(Record.Owner + TEXT(".") + Record.Name);
		if (Names.Contains(ScopedName))
		{
			return {};
		}
		Names.Add(ScopedName);
		Structure.Fields.Add(MoveTemp(Record));
	}
	return Structure;
}

// This proof is intentionally narrower than "same size". Both compiles
// must cover every registered type. Only a literal include edge to a local
// declaration header may change. All other inputs and actual layouts agree.
bool SameNativeDeclarations(const TSharedPtr<FJsonObject>& A, const TSharedPtr<FJsonObject>& B)
{
	if (!A || !B) return false;
	int32 OldVersion = 0, NewVersion = 0, OldCount = 0, NewCount = 0;
	if (!A->TryGetNumberField(TEXT("version"), OldVersion) || OldVersion != 1 ||
		!B->TryGetNumberField(TEXT("version"), NewVersion) || NewVersion != 1 ||
		!A->TryGetNumberField(TEXT("count"), OldCount) || OldCount < 1 ||
		!B->TryGetNumberField(TEXT("count"), NewCount) || OldCount != NewCount) return false;
	for (const TCHAR* Key : {TEXT("abi"), TEXT("stable")})
	{
		FString X, Y;
		if (!A->TryGetStringField(Key, X) || !B->TryGetStringField(Key, Y) || X.Len() != 64 || X != Y) return false;
	}
	const TSharedPtr<FJsonObject>* Before = nullptr;
	const TSharedPtr<FJsonObject>* After = nullptr;
	if (!A->TryGetObjectField(TEXT("helpers"), Before) || !B->TryGetObjectField(TEXT("helpers"), After)) return false;
	bool bEdgeChanged = false;
	for (const auto& Item : (*Before)->Values)
	{
		FString OldHash, NewHash;
		if (!Item.Value || !Item.Value->TryGetString(OldHash) || OldHash.Len() != 64) return false;
		if (!(*After)->HasField(Item.Key)) bEdgeChanged = true;
		else if (!(*After)->TryGetStringField(Item.Key, NewHash) || NewHash != OldHash) return false;
	}
	for (const auto& Item : (*After)->Values)
	{
		FString NewHash;
		if (!Item.Value || !Item.Value->TryGetString(NewHash) || NewHash.Len() != 64) return false;
		if (!(*Before)->HasField(Item.Key)) bEdgeChanged = true;
	}
	return bEdgeChanged;
}

// A newly created file-backed Blueprint starts empty. Let UHT register
// additional native methods by rebuilding one class with the existing
// property migration path. Never change an existing call signature here.
FString FindMethodAddition(const FStructuralProfile& Old, const FStructuralProfile& Next)
{
	if (Old.MethodBase.IsEmpty() || Next.MethodBase != Old.MethodBase ||
		Next.Methods.Num() != Old.Methods.Num()) return {};
	FString Owner;
	for (const auto& Pair : Old.Methods)
	{
		const auto* NewMethods = Next.Methods.Find(Pair.Key);
		if (!NewMethods) return {};
		for (const auto& Previous : Pair.Value)
		{
			if (NewMethods->FindRef(Previous.Key) != Previous.Value) return {};
		}
		if (NewMethods->Num() == Pair.Value.Num()) continue;
		if (!Owner.IsEmpty()) return {};
		UClass* Target = FindObjectSafe<UClass>(nullptr, *Pair.Key);
		if (!Target) return {};
		TArray<UClass*> Classes;
		GetDerivedClasses(Target, Classes);
		Classes.AddUnique(Target);
		for (const auto& Method : *NewMethods)
		{
			if (Pair.Value.Contains(Method.Key)) continue;
			for (UClass* Class : Classes)
			{
				if (Class->FindFunctionByName(Method.Key) || Class->FindPropertyByName(Method.Key)) return {};
			}
		}
		Owner = Pair.Key;
	}
	return Owner;
}

// A class-only reinstance is separate from the old one-field additive protocol.
UClass* FindPropertyEdit(const TOptional<FStructuralProfile>& Candidate, const TArray<FSourceClass>& Classes)
{
	if (!ActiveClass || !ActivePropertyLayout || !Candidate || Classes.Num() != Status.Classes.Num() ||
		ActivePropertyLayout->Targets != Candidate->Targets)
	{
		return nullptr;
	}
	FString MethodOwner;
	if (ActivePropertyLayout->Base != Candidate->Base)
	{
		MethodOwner = FindMethodAddition(ActivePropertyLayout.GetValue(), Candidate.GetValue());
		if (MethodOwner.IsEmpty()) return nullptr;
	}
	for (int32 Index = 0; Index < Classes.Num(); ++Index)
	{
		if (Classes[Index].ClassPath != Status.Classes[Index].ClassPath)
		{
			return nullptr;
		}
	}
	UClass* Edited = nullptr;
	for (const FString& Path : Candidate->Targets)
	{
		const auto IsOwner = [&Path](const FStructuralField& Field) { return Field.Owner == Path; };
		if (MethodOwner != Path && ActivePropertyLayout->Fields.FilterByPredicate(IsOwner) == Candidate->Fields.FilterByPredicate(IsOwner))
		{
			continue;
		}
		const FClassRegistrationInfo* Registration = PropertyOwners.FindRef(Path);
		UClass* Class = FindObjectSafe<UClass>(nullptr, *Path);
		if (Edited || !Class || !Registration || Registration->OuterSingleton != Class)
		{
			return nullptr;
		}
		Edited = Class;
	}
	return Edited;
}

// Explicit schema-only contract: no persistent C++ values, including opaque
// FInstancedStructs. A loaded reflected use by value vetoes even an opted-in type.
UScriptStruct* FindSchemaExtension(const TOptional<FStructuralProfile>& Candidate)
{
	if (!ActiveClass || !ActiveSchemaLayout || !Candidate || Candidate->Targets.Num() != 1 ||
		Candidate->Base != ActiveSchemaLayout->Base || Candidate->Targets != ActiveSchemaLayout->Targets ||
		Candidate->Fields.Num() <= ActiveSchemaLayout->Fields.Num())
	{
		return nullptr;
	}
	UScriptStruct* Type = FindObjectSafe<UScriptStruct>(nullptr, *Candidate->Targets[0]);
	if (!Type || Type->GetOutermost() != ActiveClass->GetOutermost() || !Type->HasMetaData(TEXT("UEClingSchemaOnly")) ||
		!(Type->StructFlags & STRUCT_Native) || (Type->StructFlags & STRUCT_NewerVersionExists))
	{
		return nullptr;
	}
	int32 Index = 0;
	for (const FStructuralField& Field : Candidate->Fields)
	{
		if (ActiveSchemaLayout->Fields.IsValidIndex(Index) && ActiveSchemaLayout->Fields[Index] == Field)
		{
			++Index;
			continue;
		}
		if ((Field.CppType != TEXT("double") && Field.CppType != TEXT("float") &&
			Field.CppType != TEXT("int32") && Field.CppType != TEXT("bool")) ||
			FindFProperty<FProperty>(Type, FName(*Field.Name)))
		{
			return nullptr;
		}
	}
	return Index == ActiveSchemaLayout->Fields.Num() ? Type : nullptr;
}

bool SchemaHasValueUsers(UScriptStruct* Schema, FString& Reason)
{
	TArray<FField*> Fields;
	for (TObjectIterator<UStruct> It; It; ++It)
	{
		UStruct* Owner = *It;
		if (Owner->GetSuperStruct() == Schema)
		{
			Reason = FString::Printf(TEXT("%s derives from the edited schema. The current script remains active."), *Owner->GetPathName());
			return true;
		}
		Fields.Reset();
		for (TFieldIterator<FProperty> Field(Owner, EFieldIterationFlags::None); Field; ++Field)
		{
			Fields.Add(*Field);
			Field->GetInnerFields(Fields);
		}
		for (FField* Field : Fields)
		{
			const FStructProperty* Value = CastField<FStructProperty>(Field);
			if (Value && Value->Struct == Schema)
			{
				Reason = FString::Printf(TEXT("%s stores this schema by value. Migrate its instances first. The current script remains active."),
					*Value->GetPathName());
				return true;
			}
		}
	}
	return false;
}

bool HasNativeDescendants(UClass* Target)
{
	TArray<UClass*> Descendants;
	GetDerivedClasses(Target, Descendants);
	return Descendants.ContainsByPredicate([](const UClass* Class)
	{
		return Class->HasAnyClassFlags(CLASS_Native) && !Class->HasAnyClassFlags(CLASS_NewerVersionExists);
	});
}

bool CanMigratePropertyValues(UClass* Target, const FStructuralProfile& Candidate, FString& Reason)
{
	// This check runs at the game-thread safe point, before loading the DLL or
	// entering the compiled-in registry. Never silently discard an override.
	if (HasNativeDescendants(Target))
	{
		Reason = TEXT("The script has a native subclass. Its layout must be migrated together with the parent.");
		return false;
	}
	const FString Path = Target->GetPathName();
	const auto Owned = [&Path](const FStructuralField& Record) { return Record.Owner == Path; };
	const TArray<FStructuralField> OldFields = ActivePropertyLayout->Fields.FilterByPredicate(Owned);
	const TArray<FStructuralField> NewFields = Candidate.Fields.FilterByPredicate(Owned);
	TArray<FName> Added, RemovedOrRetyped;
	for (const FStructuralField& Field : NewFields)
	{
		const FName Name(Field.Name);
		if (!OldFields.ContainsByPredicate([Name](const FStructuralField& Old) { return FName(Old.Name) == Name; }))
		{
			Added.Add(Name);
		}
	}
	const UObject* Defaults = Target->GetDefaultObject();
	TArray<UObject*> Instances;
	bool bCollected = false;
	int32 FieldCount = 0;
	for (TFieldIterator<FProperty> It(Target, EFieldIterationFlags::None); It; ++It)
	{
		++FieldCount;
		const FProperty* Property = *It;
		const FName Name = Property->GetFName();
		const auto Match = [Name](const FStructuralField& Record) { return FName(Record.Name) == Name; };
		const FStructuralField* Old = OldFields.FindByPredicate(Match);
		const FStructuralField* Next = NewFields.FindByPredicate(Match);
		if (!Old || Old->CppType.IsEmpty())
		{
			Reason = FString::Printf(TEXT("The installed field %s does not match the active script layout."), *Name.ToString());
			return false;
		}
		if (Next && Next->CppType == Old->CppType)
		{
			continue;
		}
		RemovedOrRetyped.Add(Name);
		if (!bCollected)
		{
			GetObjectsOfClass(Target, Instances, true, RF_NoFlags);
			bCollected = true;
		}
		const FIntProperty* Int = CastField<FIntProperty>(Property);
		const FFloatProperty* Float = CastField<FFloatProperty>(Property);
		for (const UObject* Object : Instances)
		{
			if (!IsValid(Object) || Object == Defaults || Object->GetClass()->HasAnyClassFlags(CLASS_NewerVersionExists)
				|| Property->Identical_InContainer(Object, Defaults))
			{
				continue;
			}
			if (Next && Int && Next->CppType == TEXT("float"))
			{
				const int32 Value = Int->GetPropertyValue_InContainer(Object);
				if (double(float(Value)) == double(Value))
				{
					continue;
				}
			}
			if (Next && Float && Next->CppType == TEXT("int32"))
			{
				const double Value = Float->GetPropertyValue_InContainer(Object);
				if (Value >= double(MIN_int32) && Value <= double(MAX_int32) && double(int32(Value)) == Value)
				{
					continue;
				}
			}
			Reason = FString::Printf(TEXT("Migrate or reset the custom value of %s on %s before %s. The current script remains active."),
				*Name.ToString(), *Object->GetPathName(), Next ? TEXT("changing its type") : TEXT("removing this property"));
			return false;
		}
	}
	if (FieldCount != OldFields.Num())
	{
		Reason = TEXT("The installed property count differs from the script layout. The current script remains active.");
		return false;
	}
	if (!OnCheckScriptPropertyUsers().IsBound())
	{
		Reason = TEXT("Blueprint dependency checks are unavailable. The current script remains active.");
		return false;
	}
	return OnCheckScriptPropertyUsers().Execute(Target, Added, RemovedOrRetyped, Reason);
}

// Only for generated UHT classes. The normal migration checks have already
// validated the field list and excluded native descendants. Collect the entire
// old archetype chain before changing any value or binding a new constructor.
struct FNativeDefaultPlan
{
	struct FUpdate
	{
		const FIntProperty* Property;
		int32 Value;
		TArray<UObject*> Objects;
	};

	UClass::ClassConstructorType Constructor = nullptr;
	TArray<UClass*> Classes;
	TArray<FUpdate> Updates;

	void Apply() const
	{
		for (UClass* Class : Classes)
		{
			Class->ClassConstructor = Constructor;
		}
		for (const FUpdate& Update : Updates)
		{
			for (UObject* Object : Update.Objects)
			{
				Update.Property->SetPropertyValue_InContainer(Object, Update.Value);
			}
		}
	}
};

TOptional<FNativeDefaultPlan> PlanNativeDefaults(void* Library, UClass* Target, const FStructuralProfile& Candidate)
{
	const FStructuralProfile& Previous = ActivePropertyLayout.GetValue();
	if (Candidate.DefaultBase.IsEmpty() || Candidate.DefaultBase != Previous.DefaultBase ||
		Candidate.Fields.Num() != Previous.Fields.Num() || !Target->ClassConstructor || IsLoading() ||
		FParse::Param(FCommandLine::Get(), TEXT("UEClingReinstanceDefaults")))
	{
		return {};
	}
	const auto Ready = [](const UObject* Object)
	{
		return IsValid(Object) && !Object->HasAnyFlags(RF_NeedLoad | RF_NeedPostLoad | RF_NeedPostLoadSubobjects |
			RF_BeginDestroyed | RF_FinishDestroyed);
	};
	UObject* CDO = Target->GetDefaultObject(false);
	const FString Path = Target->GetPathName();
	using FConstructorForClass = UClass::ClassConstructorType (*)(const TCHAR*);
	const auto GetConstructor = reinterpret_cast<FConstructorForClass>(
		FPlatformProcess::GetDllExport(Library, TEXT("UEClingDefaultConstructorForClass")));
	FNativeDefaultPlan Plan;
	Plan.Constructor = GetConstructor ? GetConstructor(*Path) : nullptr;
	if (!Ready(CDO) || !Plan.Constructor)
	{
		return {};
	}
	Plan.Classes.Add(Target);
	TArray<UClass*> Derived;
	GetDerivedClasses(Target, Derived);
	for (UClass* Child : Derived)
	{
		if (Child->HasAnyClassFlags(CLASS_NewerVersionExists)) continue;
		if (!Ready(Child) || Child->HasAnyClassFlags(CLASS_Native) ||
			(Child->ClassConstructor && Child->ClassConstructor != Target->ClassConstructor))
		{
			return {};
		}
		if (Child->ClassConstructor) Plan.Classes.Add(Child);
	}
	for (int32 I = 0; I < Candidate.Fields.Num(); ++I)
	{
		const FStructuralField& Old = Previous.Fields[I];
		const FStructuralField& Next = Candidate.Fields[I];
		if (Old == Next) continue;
		if (Next.Owner != Path || Next.Owner != Old.Owner || Next.Name != Old.Name || Old.CppType != TEXT("int32") ||
			Next.CppType != Old.CppType || !Old.Literal || !Next.Literal || Old.Literal == Next.Literal)
		{
			return {};
		}
		const auto* Property = FindFProperty<FIntProperty>(Target, FName(Next.Name), EFieldIterationFlags::None);
		if (!Property || Property->ArrayDim != 1 || Property->HasAnyPropertyFlags(CPF_Config | CPF_GlobalConfig) ||
			Property->GetPropertyValue_InContainer(CDO) != Old.Literal.GetValue())
		{
			return {};
		}
		auto& Update = Plan.Updates.Add_GetRef({Property, Next.Literal.GetValue(), {}});
		if (!PropertyAccessUtil::GetArchetypeInstancesInheritingPropertyValue(Property, CDO, Update.Objects))
		{
			return {};
		}
		for (const UObject* Object : Update.Objects)
		{
			if (!Ready(Object) || !Object->IsA(Target)) return {};
		}
		Update.Objects.RemoveAll([](const UObject* Object)
		{
			return Object->GetClass()->HasAnyClassFlags(CLASS_NewerVersionExists);
		});
		Update.Objects.Add(CDO);
	}
	if (Plan.Updates.IsEmpty()) return {};
	return Plan;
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
	return !HasNativeDescendants(ActiveClass);
}

void Adopt(const TSharedRef<FJsonObject>& Candidate, const FString& ProfileText, const FString& ResultText)
{
	const double AdoptionStart = FPlatformTime::Seconds();
	const bool bFirstInstall = Status.ActiveGeneration.IsEmpty();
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
		SetStatus(TEXT("build_failed"), TEXT("This script build did not select the UE allocator. Check the script tools and rebuild with the matching UE allocation library."));
		return;
	}
	Status.CandidateGeneration = Generation;
	if (!bCanonicalBlocked && Generation == Status.ActiveGeneration)
	{
		Reflection::Publish(FReflection(ActiveDefinitions));
		PublishEnvironment(Result, ActiveDefinitions);
		SetStatus(TEXT("active"), TEXT("The current generation already matches the sources."));
		return;
	}
	TArray<FSourceClass> Classes, Structs;
	TSet<FName> Paths;
	if (!ReadTypes(Result, TEXT("classes"), Classes, Paths) ||
		(Result.HasField(TEXT("structs")) && !ReadTypes(Result, TEXT("structs"), Structs, Paths)) ||
		(Classes.IsEmpty() && Structs.IsEmpty()))
	{
		SetStatus(TEXT("build_failed"), TEXT("The builder did not supply valid script type definitions."));
		return;
	}
	const FReflection Definitions{Generation, FString(), Classes, Structs};
	FStructAppendProfile Append = ReadStructAppend(Result, Definitions);
	const TArray<FString> NewStructs = !bFirstInstall && !bCanonicalBlocked && CanReinstanceTypedScript().IsBound()
		? FindStructAdditions(Append, Definitions) : TArray<FString>();
	FClassAppendProfile ClassAppend = ReadClassAppend(Result);
	const FString NewClass = !bFirstInstall && !bCanonicalBlocked && CanReinstanceTypedScript().IsBound()
		? FindClassAddition(ClassAppend, Definitions) : FString();
	const bool bAppending = !NewStructs.IsEmpty() || !NewClass.IsEmpty();
	auto Separate = [&](FString Reason)
	{
		if (!CanApplyDefaults() || (CanReinstanceTypedScript().IsBound() && !CanReinstanceTypedScript().Execute()))
		{
			DeferredAdoption.Emplace(FDeferredAdoption{Candidate, ProfileText, ResultText, true});
			SetStatus(TEXT("waiting_for_safe_update"), TEXT("Waiting for a safe editor state to register session types."));
			return;
		}
		FString Detail;
		const bool bReady = Reflection::InstallSession(Dll, Definitions, Detail, &Result);
		SetStatus(bReady ? TEXT("migration_required") : TEXT("load_failed"), Detail + TEXT(" ") + Reason);
		UE_LOG(LogCling, Display, TEXT("file_script adoption=session generation=%s game_thread_ms=%.3f"),
			*Generation, (FPlatformTime::Seconds() - AdoptionStart) * 1000.);
	};
	const bool bStructPackage = !bFirstInstall && !ActiveClass && Classes.IsEmpty() &&
		!ActiveDefinitions.Structs.IsEmpty() && !Structs.IsEmpty();
	if (bCanonicalBlocked || (!bFirstInstall && !bAppending && !bStructPackage && (!ActiveClass || Classes.IsEmpty())))
	{
		Separate(bCanonicalBlocked ? TEXT("Canonical registration is incomplete. Only session types can be installed.")
			: TEXT("Existing native types retain their previous layouts."));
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
	TOptional<FStructuralProfile> PropertyLayout = ReadStructure(Result, TEXT("property_reload"));
	TOptional<FStructuralProfile> SchemaLayout = ReadStructure(Result, TEXT("schema_reload"));
	const TSharedPtr<FJsonObject>* LayoutField = nullptr;
	const TSharedPtr<FJsonObject> NativeLayout = Result.TryGetObjectField(TEXT("native_layout"), LayoutField) ?
		*LayoutField : nullptr;
	const bool bIncludeOnly = !bAppending && ActiveClass && Compatibility != ActiveCompatibility &&
		SameNativeDeclarations(ActiveNativeLayout, NativeLayout);
	const bool bStructural = !bAppending && (ActiveClass || bStructPackage) &&
		Compatibility != ActiveCompatibility && !bIncludeOnly;
	if (bIncludeOnly)
	{
		UE_LOG(LogCling, Display, TEXT("file_script checked Clang layout and registration for changed include, types=%d"),
			Classes.Num() + Structs.Num());
	}
	UClass* EditedClass = bStructural ? FindPropertyEdit(PropertyLayout, Classes) : nullptr;
	const bool bPropertyEdit = EditedClass != nullptr;
	UScriptStruct* Schema = bStructural && !bPropertyEdit ? FindSchemaExtension(SchemaLayout) : nullptr;
	Migration::FPlan MigrationPlan;
	const bool bBatch = bStructural && !bPropertyEdit && !Schema && OnReinstanceNativeBatch().IsBound() &&
		MigrationPlan.Prepare(Result, Definitions);
	if (!bAppending && bStructPackage && (!bBatch || MigrationPlan.Batch.Structs.IsEmpty()))
	{
		Separate(MigrationPlan.Rejection.IsEmpty() ? FString(TEXT("No verified struct replacement matches this package. Existing native types retain their previous layouts.")) :
			MoveTemp(MigrationPlan.Rejection));
		return;
	}
	if (bStructural && (!CanReinstanceTypedScript().IsBound() ||
		(!bBatch && (Schema ? !OnExtendScriptSchema().IsBound() : !OnReinstanceTypedScript().IsBound())) ||
		(!bBatch && !Schema && !bPropertyEdit && (Classes.Num() != 1 || Status.Classes.Num() != 1 ||
			ActivePropertyLayout || PropertyLayout || ActiveSchemaLayout || SchemaLayout || !IsAdditiveStructure(Structure, Defaults)))))
	{
		const bool bSchemaChanged = ActiveSchemaLayout && SchemaLayout && ActiveSchemaLayout->Fields != SchemaLayout->Fields;
		if (bSchemaChanged)
			Separate(TEXT("Only add scalar columns to the marked schema. Keep existing columns, classes and other inputs unchanged. The previous script remains active."));
		else if (!MigrationPlan.Rejection.IsEmpty())
			Separate(MigrationPlan.Rejection + TEXT(" The previous script remains active."));
		else
			Separate(TEXT("No verified migration covers all changed native layouts, declarations and build inputs. The previous script remains active."));
		return;
	}
	TArray<FName> ChangedDefaults;
	if (ActiveClass && !bStructural)
	{
		if (Defaults.Num() != ActiveDefaults.Num())
		{
			Separate(TEXT("The candidate has a different set of script defaults. The previous version is still active."));
			return;
		}
		for (const auto& Entry : ActiveDefaults)
		{
			const int32* NewValue = Defaults.Find(Entry.Key);
			if (!NewValue)
			{
				Separate(TEXT("The candidate has a different set of script defaults. The previous version is still active."));
				return;
			}
			if (*NewValue != Entry.Value)
			{
				ChangedDefaults.Add(Entry.Key);
			}
		}
	}
	if ((Classes.Num() > 1 || bAppending) && !ChangedDefaults.IsEmpty())
	{
		Separate(TEXT("These defaults belong to a multi-class module. The previous version is still active."));
		return;
	}
	Functions::FPlan Routes;
	FString RouteError;
	if (!Routes.Read(Result, Dll, !bFirstInstall && !bAppending && !bStructural && ChangedDefaults.IsEmpty(), RouteError))
	{
		SetStatus(TEXT("load_failed"), MoveTemp(RouteError));
		return;
	}
	// OnImportScriptPackage is specifically allowed to install a module
	// during load. Never run a migration or change existing defaults there.
	TArray<FString> RestartedServices;
	if (!Routes.bFunctionsOnly && !bFirstInstall && !IsRunningCommandlet())
	{
		RestartedServices = Lifecycle::ServicesToRestart(Status.Classes);
	}
	const bool bNeedsSafePoint = bStructural || bAppending ||
		(!Routes.bFunctionsOnly && (Lifecycle::HasModule() || !RestartedServices.IsEmpty()) && CanReinstanceTypedScript().IsBound());
	// Replacing executable code alone can coexist with pinned calls. Rebuilding
	// their objects or deactivating their services must wait. Yield to the next
	// tick so a reader that needs the game thread can still complete.
	if (bNeedsSafePoint && Functions::HasReaders())
	{
		DeferredAdoption.Emplace(FDeferredAdoption{Candidate, ProfileText, ResultText, true});
		SetStatus(TEXT("waiting_for_safe_update"), TEXT("Waiting for active script calls before rebuilding objects or restarting services."));
		return;
	}
	if (((Classes.IsEmpty() && !(bFirstInstall && bWaitingOnImport)) || !ChangedDefaults.IsEmpty() || bNeedsSafePoint) &&
		(!CanApplyDefaults() || (bNeedsSafePoint && !CanReinstanceTypedScript().Execute())))
	{
		DeferredAdoption.Emplace(FDeferredAdoption{Candidate, ProfileText, ResultText, bNeedsSafePoint});
		SetStatus(TEXT("waiting_for_safe_update"), TEXT("Waiting for a safe editor state before adopting the script generation."));
		return;
	}
	if (bPropertyEdit)
	{
		FString Reason;
		if (!CanMigratePropertyValues(EditedClass, PropertyLayout.GetValue(), Reason))
		{
			Separate(MoveTemp(Reason));
			return;
		}
	}
	if (Schema)
	{
		FString Reason;
		if (SchemaHasValueUsers(Schema, Reason))
		{
			Separate(MoveTemp(Reason));
			return;
		}
	}
	if (bBatch)
	{
		FString Reason;
		if (!MigrationPlan.CanMigrate(Reason))
		{
			Separate(Reason.IsEmpty() ? TEXT("The native property users could not be verified.") : MoveTemp(Reason));
			return;
		}
	}
	void* Handle = nullptr;
	if (!Routes.Load(Handle))
	{
		SetStatus(TEXT("load_failed"), TEXT("Could not load the candidate DLL. See the Output Log for missing dependencies."));
		return;
	}
	if (!Routes.Bind(Handle, RouteError))
	{
		if (Handle) FPlatformProcess::FreeDllHandle(Handle);
		SetStatus(TEXT("load_failed"), MoveTemp(RouteError));
		return;
	}
	bool bBlueprintErrors = false;
	TOptional<FNativeDefaultPlan> NativeDefaults;
	if (bPropertyEdit)
	{
		NativeDefaults = PlanNativeDefaults(Handle, EditedClass, PropertyLayout.GetValue());
	}
	const bool bReinstance = bStructural && !NativeDefaults;
	const bool bInstallClass = !NewClass.IsEmpty() || (!bAppending && (!ActiveClass || (bReinstance && !Schema)));
	TMap<FString, const FClassRegistrationInfo*> NewOwners;
	if (bInstallClass && PropertyLayout)
	{
		using FGetOwner = const FClassRegistrationInfo* (*)(const TCHAR*);
		const FGetOwner GetOwner = reinterpret_cast<FGetOwner>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingPropertyOwnerForClass")));
		for (const FString& Path : PropertyLayout->Targets)
		{
			if ((!NewClass.IsEmpty() && Path != NewClass) ||
				(bPropertyEdit && Path != EditedClass->GetPathName()) || (bBatch && !MigrationPlan.Contains(Path)))
			{
				continue;
			}
			const FClassRegistrationInfo* Owner = GetOwner ? GetOwner(*Path) : nullptr;
			if (!Owner || Owner->InnerSingleton || Owner->OuterSingleton || NewOwners.Contains(Path))
			{
				FPlatformProcess::FreeDllHandle(Handle);
				SetStatus(TEXT("load_failed"), TEXT("The script needs a fresh class registration. Recompile the current script."));
				return;
			}
			NewOwners.Add(Path, Owner);
		}
	}
	// Staged extension objects must be destroyed before their DLL can be
	// released. An irreversible UE registration retains its image on failure.
	const bool bAlreadyPinned = Handle && AdoptedLibraries.Contains(Handle);
	bool bImageTransferred = false;
	ON_SCOPE_EXIT
	{
		if (Handle && !bImageTransferred)
		{
			if (bAlreadyPinned || !AdoptedLibraries.Contains(Handle))
			{
				FPlatformProcess::FreeDllHandle(Handle);
			}
			else if (Routes.Pending && !Routes.bFunctionsOnly)
			{
				// UE has consumed a registrar. Its private domain, just like
				// its DLL, must survive even if later checks failed.
				Routes.Commit(false);
			}
		}
	};
	Lifecycle::FUpdate Transition(bCanonicalBlocked);
	Transition.Change.PreviousGeneration = Status.ActiveGeneration;
	Transition.Change.NextGeneration = Generation;
	Transition.Change.Edit = bFirstInstall ? EPackageEdit::Initial : Routes.bFunctionsOnly ? EPackageEdit::Functions :
		(bReinstance || bAppending) ? EPackageEdit::Types :
		(NativeDefaults || !ChangedDefaults.IsEmpty()) ? EPackageEdit::Defaults : EPackageEdit::Implementation;
	Transition.Change.AddedTypes = NewStructs;
	using FAppendClass = bool (*)(const TCHAR*, bool);
	FAppendClass RegisterClassInPackage = nullptr;
	if (!NewClass.IsEmpty())
	{
		RegisterClassInPackage = reinterpret_cast<FAppendClass>(
			FPlatformProcess::GetDllExport(Handle, TEXT("UEClingAppendScriptClass")));
		if (!RegisterClassInPackage || !RegisterClassInPackage(*NewClass, false))
		{
			Separate(TEXT("The new class cannot be registered independently. Previous types remain active."));
			return;
		}
		Transition.Change.AddedTypes.Add(NewClass);
	}
	Transition.Change.RestartedServices = MoveTemp(RestartedServices);
	if (bFirstInstall)
	{
		for (const auto& Type : Definitions.Classes) Transition.Change.AddedTypes.Add(Type.ClassPath);
		for (const auto& Type : Definitions.Structs) Transition.Change.AddedTypes.Add(Type.ClassPath);
	}
	if (bBatch)
	{
		if (!MigrationPlan.Install(Handle, MigrationPlan.Package(), false))
		{
			Separate(TEXT("The staged DLL could not validate the whole script registration batch."));
			return;
		}
		for (const auto& Type : MigrationPlan.Batch.Structs) Transition.Change.ReplacedTypes.Add(Type.Path);
		for (const auto& Type : MigrationPlan.Batch.Classes) Transition.Change.ReplacedTypes.Add(Type.Path);
	}
	else if (bReinstance)
	{
		Transition.Change.ReplacedTypes.Add(Schema ? Schema->GetPathName() :
			(bPropertyEdit ? EditedClass : ActiveClass)->GetPathName());
	}
	if (!Transition.Begin(Handle, RouteError))
	{
		SetStatus(TEXT("update_rejected"), MoveTemp(RouteError));
		return;
	}
	if (Routes.bFunctionsOnly)
	{
		// The original registrar and all constructors stay installed. The
		// immutable call table is published at the common commit below.
		check(ActiveClass && !bInstallClass && !bReinstance);
	}
	else if (RegisterClassInPackage)
	{
		if (!RegisterClassInPackage(*NewClass, true) || !Reflection::Validate(Definitions))
		{
			AdoptedLibraries.Add(Handle);
			bCanonicalBlocked = true;
			SetStatus(TEXT("registration_incomplete"), TEXT("UE could not confirm the new class. Subsequent builds use session types."));
			return;
		}
		// UHT can now choose the new header as the primary one. Later method
		// updates pass the first class of this generation to the DLL.
		ActiveClass = FindObjectSafe<UClass>(nullptr, *Classes[0].ClassPath);
	}
	else if (bAppending)
	{
		using FAppend = bool (*)(const TCHAR* const*, int32, bool);
		const FAppend Register = reinterpret_cast<FAppend>(
			FPlatformProcess::GetDllExport(Handle, TEXT("UEClingAppendScriptStructs")));
		TArray<const TCHAR*> Names;
		for (const FString& Name : NewStructs) Names.Add(*Name);
		if (!Register || !Register(Names.GetData(), Names.Num(), false))
		{
			Separate(TEXT("Cannot register the new script structs in the active package. Previous types remain active."));
			return;
		}
		if (!Register(Names.GetData(), Names.Num(), true) || !Reflection::Validate(Definitions))
		{
			AdoptedLibraries.Add(Handle);
			bCanonicalBlocked = true;
			SetStatus(TEXT("registration_incomplete"), TEXT("UE could not confirm the new structs. Subsequent builds use session types."));
			return;
		}
	}
	else if (Schema)
	{
		using FCheck = bool (*)(UClass*, UScriptStruct*);
		using FExtend = UScriptStruct* (*)(UClass*, UScriptStruct*);
		const FCheck Check = reinterpret_cast<FCheck>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingCanExtendSchema")));
		const FExtend Extend = reinterpret_cast<FExtend>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingExtendSchema")));
		bool bEnteredRegistration = false;
		if (!Check || !Extend || !Check(ActiveClass, Schema) || !OnExtendScriptSchema().Execute(Schema, [&]()
		{
			bEnteredRegistration = true;
			return Extend(ActiveClass, Schema);
		}))
		{
			if (bEnteredRegistration)
			{
				AdoptedLibraries.Add(Handle);
				bCanonicalBlocked = true;
				SetStatus(TEXT("registration_incomplete"), TEXT("UE did not confirm the registered schema. Subsequent builds use session types."));
			}
			else
			{
				Separate(TEXT("Cannot extend the schema safely. The previous script remains active."));
			}
			return;
		}
	}
	else if (bBatch)
	{
		UPackage* Package = MigrationPlan.Package();
		bool bEnteredRegistration = false;
		const EReinstanceResult Application = OnReinstanceNativeBatch().Execute(MigrationPlan.Batch, [&]()
		{
			bEnteredRegistration = true;
			return MigrationPlan.Install(Handle, Package, true);
		});
		if (Application == EReinstanceResult::Failed || !Reflection::Validate(Definitions))
		{
			if (bEnteredRegistration)
			{
				AdoptedLibraries.Add(Handle);
				bCanonicalBlocked = true;
				SetStatus(TEXT("registration_incomplete"), TEXT("UE could not confirm every type and value in this batch. Subsequent builds use session types."));
			}
			else
			{
				Separate(TEXT("The editor rejected the batch before native registration."));
			}
			return;
		}
		ActiveClass = Classes.IsEmpty() ? nullptr : FindObjectSafe<UClass>(nullptr, *Classes[0].ClassPath);
		bBlueprintErrors = Application == EReinstanceResult::BlueprintErrors;
	}
	else if (bReinstance)
	{
		using FValidate = bool (*)(UClass*);
		using FInstall = UClass* (*)(UClass*);
		using FInstallProperties = UClass* (*)(UClass*, const FClassRegistrationInfo*);
		const FValidate Validate = reinterpret_cast<FValidate>(FPlatformProcess::GetDllExport(Handle,
			bPropertyEdit ? TEXT("UEClingCanReplaceProperties") : TEXT("UEClingCanReinstanceTypedScript")));
		const FInstall Install = reinterpret_cast<FInstall>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingReinstanceTypedScript")));
		const FInstallProperties InstallProperties = reinterpret_cast<FInstallProperties>(
			FPlatformProcess::GetDllExport(Handle, TEXT("UEClingReplaceProperties")));
		UClass* Target = bPropertyEdit ? EditedClass : ActiveClass;
		const FClassRegistrationInfo* PropertyOwner = PropertyOwners.FindRef(Target->GetPathName());
		if (!Validate || !Validate(Target) || (bPropertyEdit
			? (!InstallProperties || !PropertyOwner || PropertyOwner->OuterSingleton != Target) : !Install))
		{
			Separate(TEXT("The candidate cannot safely replace the active native class. The previous version is still active."));
			return;
		}
		UClass* Replacement = nullptr;
		bool bEnteredRegistration = false;
		const EReinstanceResult Application = OnReinstanceTypedScript().Execute(Target, [&]()
		{
			bEnteredRegistration = true;
			Replacement = bPropertyEdit ? InstallProperties(Target, PropertyOwner) : Install(Target);
			return Replacement;
		});
		if (Application == EReinstanceResult::Failed || !Replacement)
		{
			if (bEnteredRegistration)
			{
				AdoptedLibraries.Add(Handle);
				bCanonicalBlocked = true;
				SetStatus(TEXT("registration_incomplete"), TEXT("UE could not confirm the replacement class. Subsequent builds use session types."));
			}
			else
			{
				Separate(TEXT("The Editor rejected the update before registration. The previous script remains active."));
			}
			return;
		}
		bBlueprintErrors = Application == EReinstanceResult::BlueprintErrors;
		if (Target == ActiveClass)
		{
			ActiveClass = Replacement;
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
			Separate(TEXT("The candidate did not match the active native class. The previous version is still active."));
			return;
		}
	}
	else
	{
		using FInstall = UClass* (*)();
		using FInstallStructs = bool (*)();
		const FInstall Install = reinterpret_cast<FInstall>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingInstallTypedScript")));
		const FInstallStructs InstallStructs = reinterpret_cast<FInstallStructs>(
			FPlatformProcess::GetDllExport(Handle, TEXT("UEClingInstallScriptStructs")));
		if (Classes.IsEmpty() ? !InstallStructs : !Install)
		{
			SetStatus(TEXT("load_failed"), TEXT("The DLL does not export a typed-script registration entry point."));
			return;
		}
		UClass* InstalledClass = Classes.IsEmpty() ? nullptr : Install();
		const bool bInstalled = Classes.IsEmpty() ? InstallStructs() : InstalledClass && InstalledClass->GetPathName() == Classes[0].ClassPath;
		if (!bInstalled || !Reflection::Validate(Definitions))
		{
			// Once called, the installer may have entered UE's compiled-in registry.
			AdoptedLibraries.Add(Handle);
			bCanonicalBlocked = true;
			SetStatus(TEXT("registration_incomplete"), TEXT("UE did not confirm all script types. Subsequent builds use session types."));
			return;
		}
		ActiveClass = InstalledClass;
	}
	if (NativeDefaults)
	{
		// All class bindings and UFunctions are now validated. Keep the
		// real registrar and existing object/vtable identities unchanged.
		NativeDefaults->Apply();
	}
	if (NativeDefaults || !ChangedDefaults.IsEmpty())
	{
		TArray<UClass*> DerivedClasses;
		GetDerivedClasses(NativeDefaults ? EditedClass : ActiveClass, DerivedClasses);
		for (UClass* DerivedClass : DerivedClasses)
		{
			if (UBlueprintGeneratedClass* BlueprintClass = Cast<UBlueprintGeneratedClass>(DerivedClass);
				BlueprintClass && !BlueprintClass->HasAnyClassFlags(CLASS_NewerVersionExists) && BlueprintClass->GetDefaultObject(false))
			{
				BlueprintClass->UpdateCustomPropertyListForPostConstruction();
			}
		}
	}
	if (!Routes.bFunctionsOnly && !bAlreadyPinned)
	{
		AdoptedLibraries.Add(Handle);
	}
	bImageTransferred = Routes.bFunctionsOnly;
	Routes.Commit();
	Migration::Remember(Result, Definitions, Routes.bFunctionsOnly ? nullptr : Handle);
	ActiveCompatibility = Compatibility;
	ActiveNativeLayout = NativeLayout;
	ActiveAppend = MoveTemp(Append);
	ActiveClassAppend = MoveTemp(ClassAppend);
	ActiveDefaults = MoveTemp(Defaults);
	ActiveStructure = MoveTemp(Structure);
	if (bInstallClass)
	{
		PropertyOwners.Append(MoveTemp(NewOwners));
	}
	ActivePropertyLayout = MoveTemp(PropertyLayout);
	ActiveSchemaLayout = MoveTemp(SchemaLayout);
	Status.ActiveGeneration = Generation;
	PublishEnvironment(Result, Definitions);
	const bool bEntryChanged = bStructural || Status.Classes != Classes;
	Status.Classes = MoveTemp(Classes);
	Status.ClassPath = Status.Classes.IsEmpty() ? FString() : Status.Classes[0].ClassPath;
	const FSourceClass& First = Status.Classes.IsEmpty() ? Structs[0] : Status.Classes[0];
	Status.SourceFile = First.SourceFile;
	Status.SourceLine = First.SourceLine;
	ActiveDefinitions = Definitions;
	Reflection::Publish(FReflection(Definitions));
	Transition.Commit();
	if (!ResultText.IsEmpty() && !bBlueprintErrors)
	{
		Startup::Remember(Status.JobId, ProfileText, ResultText, Result);
	}
	if (bBlueprintErrors)
	{
		SetStatus(TEXT("blueprint_errors"), TEXT("The new script class is installed. Fix the dependent Blueprints in the Output Log before saving them."));
	}
	else
	{
		SetStatus(TEXT("active"), Status.Classes.IsEmpty()
			? FString::Printf(TEXT("%d script structs are active."), Structs.Num())
			: Status.Classes.Num() == 1
			? FString::Printf(TEXT("%s is active."), *Status.ClassPath)
			: FString::Printf(TEXT("%d script classes are active."), Status.Classes.Num()));
	}
	if (bEntryChanged)
	{
		OnActiveClassChanged().Broadcast();
	}
	// Includes the game-thread checks and synchronous callbacks. The Worker
	// and any wait for a safe point finish before this invocation of Adopt.
	const TCHAR* Mode = bFirstInstall ? TEXT("initial") : Routes.bFunctionsOnly ? TEXT("functions") : bBatch ? TEXT("native_batch") : !NewClass.IsEmpty() ? TEXT("class_append") : bAppending ? TEXT("struct_append") : (Schema ? TEXT("schema") :
		(bReinstance ? TEXT("properties") : (NativeDefaults || !ChangedDefaults.IsEmpty() ? TEXT("defaults") : TEXT("body"))));
	UE_LOG(LogCling, Display, TEXT("file_script adoption=%s generation=%s game_thread_ms=%.3f"),
		Mode, *Generation, (FPlatformTime::Seconds() - AdoptionStart) * 1000.);
}

void FinishBuild(FJob& Finished, const FString& Text)
{
	if (Finished.Serial != RequestedSerial)
	{
		ClingNativePcm::FinishPreparation(ClingPcm::EQueue::Scripts, Finished.Id, ClingPcm::EPhase::Cancelled);
		UE_LOG(LogCling, Log, TEXT("file_script superseded=%s"), *Finished.Id);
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
		ClingNativePcm::FinishPreparation(ClingPcm::EQueue::Scripts, Finished.Id, ClingPcm::EPhase::Failed, 0, Status.Message);
		return;
	}
	Result->TryGetStringField(TEXT("stage"), Status.BuildStage);
	if (ActiveTrace)
	{
		ActiveTrace->ServiceResult(Result.ToSharedRef());
		ActiveTrace->Step(TEXT("Read result"));
	}
	Result->TryGetNumberField(TEXT("service_pid"), Status.ServicePid);
	RecordDiagnostics(*Result);
	bool bSucceeded = false;
	Result->TryGetBoolField(TEXT("ok"), bSucceeded);
	ClingNativePcm::RecoverStages(ClingPcm::EQueue::Scripts, Finished.Id, *Result, Finished.NextStage);
	// A later C++ or link error does not invalidate already published modules.
	// A failed second generation must not report success for the entire set.
	const auto Pcm = ClingPcm::GetActivity(ClingPcm::EQueue::Scripts);
	const bool bPcmReady = bSucceeded || (Status.NewPcms > 0 && Pcm.Phase == ClingPcm::EPhase::Verifying);
	ClingNativePcm::FinishPreparation(ClingPcm::EQueue::Scripts, Finished.Id,
		bPcmReady ? ClingPcm::EPhase::Ready : ClingPcm::EPhase::Failed, Status.NewPcms + Status.CachedPcms,
		bPcmReady ? FString() : Status.LogPath);
	if (bSucceeded)
	{
		FString InputProfile, CurrentProfile;
		if (!FFileHelper::LoadFileToString(InputProfile, *(Directory / TEXT("profile.json"))) ||
			!FFileHelper::LoadFileToString(CurrentProfile, *ProfilePath()) || CurrentProfile != InputProfile)
		{
			QueueBuild();
			return;
		}
		if (ActiveTrace) ActiveTrace->Step(TEXT("Validate and adopt"));
		Adopt(Result.ToSharedRef(), InputProfile, Text);
	}
	else
	{
		FString Stage;
		Result->TryGetStringField(TEXT("stage"), Stage);
		SetStatus(TEXT("build_failed"), Status.Diagnostics.Num() ? Status.Diagnostics[0].Message :
			FString::Printf(TEXT("Script build failed during %s. See %s."), *Stage, *Status.LogPath));
	}
}

static void ReadStages(FJob& Current, const FString& Directory, int32 Limit)
{
	// Read through the last stage even if result.ready beat the first tick.
	for (int32 N = 0; N < Limit; ++N)
	{
		const FString File = Directory / FString::Printf(TEXT("stage-%d.json"), Current.NextStage);
		FString Text, Name;
		TSharedPtr<FJsonObject> Stage;
		if (!FPaths::FileExists(File) || !FFileHelper::LoadFileToString(Text, *File) ||
			!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Stage) || !Stage.IsValid()) break;
		++Current.NextStage;
		if (!Stage->TryGetStringField(TEXT("stage"), Name)) continue;
		ClingNativePcm::ObserveStage(ClingPcm::EQueue::Scripts, Current.Id, *Stage);
		if (Current.Serial == RequestedSerial) Status.BuildStage = Name;
		double Ms;
		if (ActiveTrace && Stage->TryGetNumberField(TEXT("ms"), Ms)) ActiveTrace->ServiceStep(Name, Ms);
	}
}

static void AfterAdoption()
{
	if (!ActiveTrace) return;
	if (DeferredAdoption) ActiveTrace->Step(TEXT("Wait for safe update"));
	else if (StartedSerial != RequestedSerial) CloseTrace(TEXT("superseded"));
	else CloseTrace(Status.Phase);
}

bool AdvanceBuild()
{
	if (Job.IsSet())
	{
		FString Error;
		const auto StartupState = Service.PollStartup(Error);
		if (StartupState == FClingTypedBuildService::EStartup::Failed)
		{
			Status.ElapsedMs = (FPlatformTime::Seconds() - Job->Started) * 1000;
			const bool bCurrent = Job->Serial == RequestedSerial;
			Job.Reset();
			if (bCurrent)
			{
				Status.BuildStage = TEXT("service");
				SetStatus(TEXT("configuration_required"), MoveTemp(Error));
			}
			AfterAdoption();
			return StartedSerial != RequestedSerial;
		}
		if (StartupState == FClingTypedBuildService::EStartup::Pending)
		{
			Status.ElapsedMs = (FPlatformTime::Seconds() - Job->Started) * 1000;
			Status.BuildStage = TEXT("service");
			return true;
		}
		const double Now = FPlatformTime::Seconds();
		const double Elapsed = Now - Job->Started;
		const FString Directory = FPaths::GetPath(Job->ResultPath);
		const bool bReady = FPaths::FileExists(Directory / TEXT("result.ready"));
		if (!bReady && !FPaths::FileExists(Job->ResultPath) && Service.IsRunning() && Elapsed < 600.0)
		{
			Status.ElapsedMs = Elapsed * 1000;
			ReadStages(Job.GetValue(), Directory, 8);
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
		ReadStages(Job.GetValue(), Directory, 256);
		FJob Finished = MoveTemp(Job.GetValue());
		Job.Reset();
		FinishBuild(Finished, ResultText);
		if (bWaitingForFactory && Finished.Serial == RequestedSerial)
		{
			FactoryFrame = GFrameCounter;
			FactoryPublished.Append(MoveTemp(Finished.Published));
		}
		AfterAdoption();
	}
	if (DeferredAdoption.IsSet())
	{
		if (!CanApplyDefaults() || (DeferredAdoption->bStructural && (Functions::HasReaders() ||
			(CanReinstanceTypedScript().IsBound() && !CanReinstanceTypedScript().Execute()))))
		{
			return true;
		}
		FDeferredAdoption Pending = MoveTemp(DeferredAdoption.GetValue());
		DeferredAdoption.Reset();
		if (ActiveTrace) ActiveTrace->Step(TEXT("Adopt"));
		FString CurrentProfile;
		if (FFileHelper::LoadFileToString(CurrentProfile, *ProfilePath()) && CurrentProfile == Pending.ProfileText)
		{
			Adopt(Pending.Candidate, Pending.ProfileText, Pending.ResultText);
		}
		else
		{
			QueueBuild();
		}
		AfterAdoption();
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
		if (LaunchBuild(MoveTemp(PendingPublished)))
		{
			return true;
		}
	}
	return false;
}

bool Tick(float)
{
	if (!FactoryPublished.IsEmpty() && GFrameCounter > FactoryFrame + 1) FactoryPublished.Reset();
	// Poll only a waitable handle per frame. Keep the normal checks for a
	// dead service, a missed change or a legacy service without result.ready.
	const double Now = FPlatformTime::Seconds();
	const bool bChanged = Job && Job->ResultWatch->Changed();
	if (!bChanged && Now < NextBuildPoll) return true;
	NextBuildPoll = Now + 0.016;
	if (AdvanceBuild() || !FactoryPublished.IsEmpty()) return true;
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

// NativeEditorLock covers the request marker until Python acknowledges it.
// After that, the serialized service can receive a real job while warming.
static bool SubmitNativeJob(const FString& Python, const FString& Driver, const FString& Root, const FString& Id, FString& Error)
{
	if (!NativeEditorService.Submit(Python, Driver, Root, Id, UseFastDebugInfo(), Error)) return false;
	for (;;)
	{
		if (ClingNativePcm::IsStopping() || IsEngineExitRequested()) return false;
		const auto State = NativeEditorService.PollStartup(Error);
		if (State != FClingTypedBuildService::EStartup::Pending) return State == FClingTypedBuildService::EStartup::Ready;
		FPlatformProcess::Sleep(0.005f);
	}
}

void PrimeNativeEditorIndex()
{
	FScopeLock Lock(&NativeEditorLock);
	if (ClingNativePcm::IsStopping() || IsEngineExitRequested() || NativeEditorService.IsRunning()) return;
	const FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/NativeEditor"));
	const FString Driver = BuildDriver();
	if (!FPaths::FileExists(Driver) || !FPaths::FileExists(FindClingCompilerWorker())) return;
	FString Error;
	if (SubmitNativeJob(ClingPython::ConfiguredPath(), Driver, Root, TEXT("prime-editor-index"), Error))
	{
		UE_LOG(LogTemp, Display, TEXT("UECling native Editor index warmup requested (no build)"));
	}
	else if (!Error.IsEmpty())
	{
		UE_LOG(LogTemp, Verbose, TEXT("UECling index warmup skipped: %s"), *Error);
	}
}

bool PrepareNativeEditorEnvironment(FNotebookEnvironment& Out, FString& OutError, FClingCompileTrace* Trace,
	bool bExplicit, const FString& ScriptRequest, bool bAdopted)
{
	// Do not hold EnvironmentLock during compilation. The active file package
	// remains independent of this on-demand, native-only environment.
	FScopeLock Lock(&NativeEditorLock);
	if (ClingNativePcm::IsStopping() || IsEngineExitRequested()) return false;
	const FString Id = bExplicit && Trace ? Trace->GetId() : FGuid::NewGuid().ToString(EGuidFormats::Digits);
	ClingNativePcm::BeginPreparation(Id, bExplicit);
	bool bReady = false;
	ON_SCOPE_EXIT
	{
		const bool bCancelled = ClingNativePcm::IsStopping() || IsEngineExitRequested();
		ClingNativePcm::FinishPreparation(ClingPcm::EQueue::Editor, Id,
			bCancelled ? ClingPcm::EPhase::Cancelled : bReady ? ClingPcm::EPhase::Ready : ClingPcm::EPhase::Failed,
			bReady ? Out.Modules.Num() : 0, OutError);
	};
	const FString Python = ClingPython::ConfiguredPath();
	const FString Driver = BuildDriver();
	const FString Worker = FindClingCompilerWorker();
	if (!FPaths::FileExists(Driver) || !FPaths::FileExists(Worker) || !FPaths::IsProjectFilePathSet())
	{
		OutError = TEXT("Native Editor PCM requires a built Win64 Editor project, the UECling driver and the compiler Worker.");
		return false;
	}
	const FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/NativeEditor"));
	// Publish before the job id. A Python startup retry gets the same inputs
	// even if the service directory changes. Only this request owns the file.
	const FString Inputs = Root / (Id + TEXT(".imports.json"));
	ON_SCOPE_EXIT { if (!ScriptRequest.IsEmpty()) IFileManager::Get().Delete(*Inputs, false, false, true); };
	if (!ScriptRequest.IsEmpty() && (!IFileManager::Get().MakeDirectory(*Root, true) ||
		!FFileHelper::SaveStringToFile(ScriptRequest, *Inputs, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM)))
	{
		OutError = TEXT("Could not write Script Blueprint module inputs: ") + Inputs;
		return false;
	}
	if (!SubmitNativeJob(Python, Driver, Root, Id, OutError)) return false;
	const FString Path = NativeEditorService.GetDirectory() / (Id + TEXT(".json"));
	const double Deadline = FPlatformTime::Seconds() + 300.0;
	int32 NextStage = 0;
	double NextPoll = 0;
	auto ReadPreparation = [&]()
	{
		// Advisory markers are scoped to this service and this request.
		// Never wait on them or authorize adoption from them.
		for (int32 N = 0; N < 128; ++N)
		{
			const FString File = NativeEditorService.GetDirectory() / FString::Printf(TEXT("%s.stage-%d.json"), *Id, NextStage);
			FString Data, Name;
			TSharedPtr<FJsonObject> Stage;
			if (!FPaths::FileExists(File) || !FFileHelper::LoadFileToString(Data, *File) ||
				!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Data), Stage) || !Stage.IsValid()) break;
			++NextStage;
			IFileManager::Get().Delete(*File, false, false, true);
			ClingNativePcm::ObserveStage(ClingPcm::EQueue::Editor, Id, *Stage);
			if (Trace && Stage->TryGetStringField(TEXT("stage"), Name))
			{
				if (Name == TEXT("verify")) Trace->Step(TEXT("Verify Editor PCM"));
				else if (NextStage == 1) Trace->Step(TEXT("Build Editor PCM"));
			}
		}
	};
	FString Reply;
	while (!FPaths::FileExists(Path) || !FFileHelper::LoadFileToString(Reply, *Path))
	{
		if (ClingNativePcm::IsStopping() || IsEngineExitRequested()) return false;
		if (FPlatformTime::Seconds() >= NextPoll)
		{
			ReadPreparation();
			NextPoll = FPlatformTime::Seconds() + 0.2;
		}
		if (!NativeEditorService.IsRunning() || FPlatformTime::Seconds() >= Deadline)
		{
			OutError = TEXT("Native Editor PCM service stopped or timed out. See ") + NativeEditorService.GetDirectory();
			NativeEditorService.Stop();
			return false;
		}
		FPlatformProcess::Sleep(0.005f);
	}
	ReadPreparation();
	IFileManager::Get().Delete(*Path, false, false, true);
	TSharedPtr<FJsonObject> Result;
	FString ResponseId, Diagnostics;
	if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Reply), Result) || !Result ||
		!Result->TryGetStringField(TEXT("job"), ResponseId) || ResponseId != Id)
	{
		OutError = TEXT("Invalid native Editor PCM service reply.");
		return false;
	}
	ClingNativePcm::RecoverStages(ClingPcm::EQueue::Editor, Id, *Result, NextStage);
	if (Result->TryGetStringField(TEXT("error"), Diagnostics))
	{
		OutError = (ScriptRequest.IsEmpty() ? TEXT("Native Editor PCM preparation failed. ") :
			TEXT("Script Blueprint dependency preparation failed. ")) + Diagnostics;
		return false;
	}
	if (Result->TryGetStringField(TEXT("summary"), Diagnostics))
		UE_LOG(LogTemp, Display, TEXT("UECling native Editor PCM %s"), *Diagnostics);
	ClingNativePcm::TrackImports(NativeEditorService.GetDirectory(), *Result);
	FNotebookEnvironment Next;
	FString Missing;
	if (!ScriptRequest.IsEmpty() && !Result->HasField(TEXT("script_modules")))
	{
		OutError = TEXT("The Editor service did not resolve Script Blueprint dependencies. Update the UECling compiler tools.");
		return false;
	}
	if (!ReadEnvironment(*Result, Next) || !ClingNativePcm::IsUsable(Next, Missing, !bAdopted))
	{
		OutError = TEXT("Invalid native Editor PCM environment. ") + Missing;
		return false;
	}
	Result->TryGetStringField(TEXT("script_pcm"), Next.ImportStatus);
	Result->TryGetStringField(TEXT("script_pcm_modules"), Next.ImportModules);
	Result->TryGetBoolField(TEXT("editor_graph_fallback"), Next.bStandardGraphFallback);
	FString ImportId;
	FGuid ImportGuid;
	FString Templates;
	if (Result->TryGetStringField(TEXT("template_pcm"), Templates))
	{
		if (Templates == TEXT("hit")) Next.ImportModules += TEXT(",ContainerTemplates");
		else if ((Templates == TEXT("queued") || Templates == TEXT("pending")) &&
			Result->TryGetStringField(TEXT("template_job"), ImportId) &&
			FGuid::ParseExact(ImportId, EGuidFormats::Digits, ImportGuid))
		{
			Next.ImportResult = NativeEditorService.GetDirectory() / (ImportId + TEXT(".imports.result.json"));
			if (Templates == TEXT("queued"))
			{
				FJsonObject Notice;
				Notice.SetStringField(TEXT("script_pcm"), Templates);
				Notice.SetStringField(TEXT("script_pcm_job"), ImportId);
				Notice.SetStringField(TEXT("script_pcm_modules"), TEXT("ContainerTemplates"));
				ClingNativePcm::TrackImports(NativeEditorService.GetDirectory(), Notice);
			}
		}
	}
	if ((Next.ImportStatus == TEXT("queued") || Next.ImportStatus == TEXT("pending")) &&
		Result->TryGetStringField(TEXT("script_pcm_job"), ImportId) &&
		FGuid::ParseExact(ImportId, EGuidFormats::Digits, ImportGuid))
		Next.ImportResult = NativeEditorService.GetDirectory() / (ImportId + TEXT(".imports.result.json"));
	Out = MoveTemp(Next);
	bReady = true;
	return true;
}

bool GetNotebookEnvironment(FNotebookEnvironment& Out, FString* OutPhase)
{
	FScopeLock Lock(&EnvironmentLock);
	if (OutPhase) *OutPhase = EnvironmentPhase;
	if (ActiveEnvironment.Identity.IsEmpty())
	{
		Out = {};
		Out.ScriptHeaderArguments = ActiveEnvironment.ScriptHeaderArguments;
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
	RequestSavedBuild({});
}

void RequestSavedBuild(TMap<FString, TArray<uint8>> Published)
{
	FProfile Profile;
	FString Error;
	if (ReadProfile(Profile, Error))
	{
		// Build Scripts is also available before any draft has been saved.
		// Keep the project-root subscription intact until the directory exists.
		if (bAwaitingFirstHeader && Profile.Text.IsEmpty() && !HasScriptHeader(ProjectPath(SourceDirectory())))
		{
			if (StartupPackage.IsNone())
			{
				SetStatus(TEXT("waiting_for_sources"), FString::Printf(TEXT("Save a UObject or Actor draft, or add a reflected header under %s to start building."), *SourceDirectory()));
			}
			return;
		}
		WatchProfile(Profile);
		const bool bSubmitNow = !Published.IsEmpty() && !Job && StartedSerial == RequestedSerial &&
			!ClingSavedScriptCompiler::HasBuildWork() && Service.CanReuse(ClingPython::ConfiguredPath(Profile.Python), BuildDriver(), UseFastDebugInfo());
		QueueBuild(true);
		PendingPublished = MoveTemp(Published);
		// All editor writes are already visible. Only submit a request here. Adoption
		// still runs on the ticker, and external changes still supersede this job.
		if (bSubmitNow && LaunchBuild(MoveTemp(PendingPublished)))
		{
			UE_LOG(LogCling, Log, TEXT("file_script submitted=save job=%s"), *Status.JobId);
		}
	}
	else
	{
		SetStatus(TEXT("configuration_required"), MoveTemp(Error));
	}
}

bool WaitForSavedBuild(FString& Error)
{
	check(IsInGameThread());
	if (bWaitingOnImport || bWaitingForFactory || ClingSavedScriptCompiler::HasBuildWork() || !CanApplyDefaults())
	{
		Error = TEXT("The editor cannot wait for the build while loading, saving, collecting objects, or compiling another script. Check Script Build Status before retrying.");
		return false;
	}
	if (bCanonicalBlocked || (!Job && RequestedSerial == StartedSerial))
	{
		Error = !Status.Message.IsEmpty() ? Status.Message : TEXT("A canonical C++ script build is unavailable.");
		return false;
	}
	TGuardValue<bool> Waiting(bWaitingForFactory, true);
	const uint64 Requested = RequestedSerial;
	const double Start = FPlatformTime::Seconds();
	FScopedSlowTask Progress(0, NSLOCTEXT("UECling", "CreateNativeScript", "Building the C++ parent for this Script Blueprint…"));
	Progress.MakeDialogDelayed(0.3f, true);
	CompileAfter = 0;
	while (!IsEngineExitRequested() && FPlatformTime::Seconds() - Start < 600.0 &&
		Requested == RequestedSerial && !ClingSavedScriptCompiler::HasBuildWork())
	{
		// The normal ticker stays installed. Cancelling only stops the wait,
		// so an in-flight compiler can finish without a partially created asset.
		if (!AdvanceBuild())
		{
			if (Requested == RequestedSerial && Status.Phase == TEXT("active") && HasCanonicalTypes() &&
				Status.ActiveGeneration == Status.CandidateGeneration && GetLatestReflection().SessionPackage.IsEmpty())
				return true;
			Error = Status.Message;
			return false;
		}
		if (DeferredAdoption || bCanonicalBlocked) break;
		const auto Activity = ClingPcm::GetActivity(ClingPcm::EQueue::Scripts);
		Progress.EnterProgressFrame(0, Activity.IsActive()
			? Activity.Describe(ClingPcm::EQueue::Scripts, FPlatformTime::Seconds()) : FText::FromString(Status.Message));
		if (Progress.ShouldCancel()) break;
		FPlatformProcess::Sleep(0.02f);
	}
	Error = TEXT("The wait for a canonical C++ class ended before registration. Check the script build and retry.");
	return false;
}

void RequestDebugReload()
{
	if (!Status.ActiveGeneration.IsEmpty() || bCanonicalBlocked)
	{
		bDebugReload = true;
		RequestBuild();
	}
}

FName GetStartupPackage()
{
	return StartupPackage;
}

bool HasCanonicalTypes()
{
	return !Status.ActiveGeneration.IsEmpty() && !bCanonicalBlocked;
}

bool EnsureStartupTypes()
{
	check(IsInGameThread());
	if (HasCanonicalTypes()) return true;
	if (StartupPackage.IsNone() || bCanonicalBlocked || bWaitingOnImport || bWaitingForFactory ||
		IsGarbageCollecting() || UE::IsSavingPackage() || GIsTransacting ||
		ClingSavedScriptCompiler::HasBuildWork() || (!Job && RequestedSerial == StartedSerial))
	{
		return false;
	}
	// The map or package loader needs native types now. No recursive engine
	// tick, no waiting on unrelated work and no retry of a failed generation.
	TGuardValue<bool> Waiting(bWaitingOnImport, true);
	const double Start = FPlatformTime::Seconds();
	FScopedSlowTask Progress(0, NSLOCTEXT("UECling", "WaitingForStartupScripts", "Preparing C++ script types for asset loading…"));
	Progress.MakeDialogDelayed(1.0f, true);
	UE_LOG(LogCling, Display, TEXT("file_script startup=waiting package=%s"), *StartupPackage.ToString());
	CompileAfter = 0;
	while (!IsEngineExitRequested() && FPlatformTime::Seconds() - Start < 600.0 &&
		!HasCanonicalTypes() && !bCanonicalBlocked && !ClingSavedScriptCompiler::HasBuildWork())
	{
		if (!AdvanceBuild() || DeferredAdoption.IsSet() || HasCanonicalTypes()) break;
		const auto Activity = ClingPcm::GetActivity(ClingPcm::EQueue::Scripts);
		Progress.EnterProgressFrame(0, Activity.IsActive()
			? Activity.Describe(ClingPcm::EQueue::Scripts, FPlatformTime::Seconds()) : FText::GetEmpty());
		if (Progress.ShouldCancel()) break;
		FPlatformProcess::Sleep(0.02f);
	}
	UE_LOG(LogCling, Display, TEXT("file_script startup=%s wait_ms=%.3f"),
		HasCanonicalTypes() ? TEXT("ready") : TEXT("unavailable"), (FPlatformTime::Seconds() - Start) * 1000.);
	return HasCanonicalTypes();
}

static void StartFileScripts()
{
	StartupPackage = Startup::PackageName();
	const double Start = FPlatformTime::Seconds();
	FString Profile;
	if (const auto Installed = Startup::Restore(JobRoot(), Profile))
	{
		Adopt(Installed.ToSharedRef(), Profile, {}); // Restoring an existing receipt.
	}
	UE_LOG(LogCling, Display, TEXT("file_script startup=%s package=%s elapsed_ms=%.3f"),
		HasCanonicalTypes() ? TEXT("restored") : TEXT("miss"), *StartupPackage.ToString(),
		(FPlatformTime::Seconds() - Start) * 1000.);
	// Always validate the current sources, also when the last build restored.
	RequestBuild();
	// Overlap a cold build with the remainder of editor initialization.
	// Only a hard dependency will need to wait for its result.
	if (!HasCanonicalTypes() && RequestedSerial != StartedSerial && !Job && !ClingSavedScriptCompiler::HasBuildWork())
	{
		LaunchBuild();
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
		StartFileScripts();
		return;
	}
	const FString Folder = ProjectPath(SourceDirectory());
	bAwaitingFirstHeader = true;
	if (!FPaths::DirectoryExists(Folder)) WatchForFirstFolder(Folder);
	// Check again after subscribing to close the directory-creation race.
	if (WatchScriptFolder(Folder))
	{
		bAwaitingFirstHeader = false;
		StartFileScripts();
		return;
	}
	// Do not resurrect removed scripts. A previously built project can
	// still have serialized imports if a source checkout is incomplete.
	if (Startup::HasReceipt() || FPaths::FileExists(ProfilePath()))
	{
		StartupPackage = Startup::PackageName();
		SetStatus(TEXT("configuration_required"), TEXT("No reflected script headers were found. Restore the script sources before opening dependent assets."));
	}
	else
	{
		FScopeLock Lock(&EnvironmentLock);
		EnvironmentPhase = TEXT("waiting_for_sources");
	}
}

void StopWatching()
{
	ClingNativePcm::StopPreparation();
	if (Job) ClingNativePcm::FinishPreparation(ClingPcm::EQueue::Scripts, Job->Id, ClingPcm::EPhase::Cancelled);
	{
		FScopeLock Lock(&NativeEditorLock);
		NativeEditorService.Stop();
	}
	if (QueuedTrace) QueuedTrace->Finish(TEXT("cancelled"));
	QueuedTrace.Reset();
	CloseTrace(TEXT("cancelled"));
	bAwaitingFirstHeader = false;
	StartupPackage = NAME_None;
	ClearWatches();
	DeferredAdoption.Reset();
	FTSTicker::RemoveTicker(Ticker);
	Ticker.Reset();
	Service.Stop();
	Job.Reset();
	PendingPublished.Reset();
	FactoryPublished.Reset();
}

bool HasBuildWork()
{
	return Job.IsSet();
}

bool HasInstalledClass()
{
	// A struct-only package owns native constructor/destructor callbacks too.
	// The runtime cannot be unloaded after registering either kind of type.
	return !AdoptedLibraries.IsEmpty() || !Status.ActiveGeneration.IsEmpty() || bCanonicalBlocked || ActiveClass != nullptr;
}
}

#else

bool ClingFileScripts::PrepareWorkspace(FString&, FString& OutError)
{
	OutError = TEXT("Typed file scripting is available in the Windows Editor.");
	return false;
}

ClingFileScripts::FStatus ClingFileScripts::GetStatus() { return {}; }
FName ClingFileScripts::GetStartupPackage() { return NAME_None; }
bool ClingFileScripts::HasCanonicalTypes() { return false; }
bool ClingFileScripts::EnsureStartupTypes() { return false; }
void ClingFileScripts::RequestBuild() {}
void ClingFileScripts::RequestSavedBuild(TMap<FString, TArray<uint8>>) {}
bool ClingFileScripts::WaitForSavedBuild(FString& Error) { Error = TEXT("Requires the Windows Editor."); return false; }
void ClingFileScripts::RequestDebugReload() {}
void ClingFileScripts::StartWatching() {}
void ClingFileScripts::StopWatching() {}
bool ClingFileScripts::HasBuildWork() { return false; }
bool ClingFileScripts::HasInstalledClass() { return false; }

#endif
