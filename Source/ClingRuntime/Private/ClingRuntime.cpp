// Copyright Epic Games, Inc. All Rights Reserved.

#include "ClingRuntime.h"
#include "ClingCompileTrace.h"
#include "CoreGlobals.h"
#include "Misc/MessageDialog.h"
#include "Modules/ModuleManager.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/CommandLine.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Async/TaskGraphInterfaces.h"
#include <algorithm>
#include "Engine/Engine.h"
#include "CppInterOp/CppInterOp.h"
#include "ClingSetting.h"
#include "ClingScriptCompileOptions.h"
#include "ClingFileScriptCompiler.h"
#include "ClingScriptLifecycle.h"
#include "ClingInterpreterWorker.h"
#include "ClingNotebookWorker.h"
#include "ClingSavedScriptCompiler.h"
#include "ClingScriptCache.h"
#include "ClingLog/ClingLog.h"
#include "ClingLog/LogRedirector.h"

#if PLATFORM_WINDOWS
#include <windows.h>
#endif
#define LOCTEXT_NAMESPACE "FClingRuntimeModule"


FString GetLLVMDir()
{
	FString BaseDir = IPluginManager::Get().FindPlugin("UECling")->GetBaseDir();
	return FPaths::ConvertRelativePathToFull(BaseDir/TEXT("Source/ThirdParty/ClingLibrary/LLVM"));
}
FString GetLLVMInclude()
{
	return GetLLVMDir()/TEXT("include");
}

#if WITH_EDITOR && PLATFORM_WINDOWS
static FDelegateHandle ScriptStopHandle;
#endif

void FClingRuntimeModule::StartupModule()
{
	FLogRedirector::RedirectToUELog();
	UClingSetting* Setting = GetMutableDefault<UClingSetting>();
#if WITH_EDITOR && PLATFORM_WINDOWS
	const auto& ScriptOptions = FClingScriptCompileOptions::Get();
	UE_LOG(LogCling, Display, TEXT("SBP compiler policy check_jobs=%d modules=%d templates=%d containers=%d constructor=%d groups=%d editor_graph=%s"),
		ScriptOptions.CheckJobs, ScriptOptions.bPreloadModules, ScriptOptions.bPrewarmTemplates,
		ScriptOptions.bPrepareContainers, ScriptOptions.bReuseConstructor, ScriptOptions.bBatchDLLs, *ScriptOptions.EditorGraph);
#endif
	bScriptCacheConfigured = ClingScriptCache::HasActiveIndex();
	bDeferCompilerStartup = bScriptCacheConfigured || !FParse::Param(FCommandLine::Get(), TEXT("UEClingEagerEmbeddedCompiler")) ||
		FParse::Param(FCommandLine::Get(), TEXT("UEClingDeferStartup"));
	UE_LOG(LogCling, Display, TEXT("startup_compiler mode=%s"),
		bDeferCompilerStartup ? TEXT("deferred") : TEXT("eager"));
	StartupReadyHandle = FCoreDelegates::GetOnPostEngineInit().AddRaw(this, &FClingRuntimeModule::LogStartupReady);
	FCoreDelegates::OnEnginePreExit.AddRaw(this, &FClingRuntimeModule::StopConsole);
#if WITH_EDITOR && PLATFORM_WINDOWS
	ScriptStopHandle = FCoreDelegates::OnEnginePreExit.AddStatic(&ClingFileScripts::Lifecycle::Stop);
#endif
	if (!bDeferCompilerStartup)
	{
		const FName DefaultProfileName = Setting->DefaultPCHProfile.ProfileName;
		const bool bDefaultReady = PrepareCompilerProfile(DefaultProfileName);
		for (const FClingPCHProfile& Profile : Setting->PCHProfiles)
		{
			PrepareCompilerProfile(Profile.ProfileName);
		}
		if (bDefaultReady)
		{
			BaseInterp = StartInterpreterInternal(DefaultProfileName);
		}
		InterpreterPool.Refill();
	}
}

void FClingRuntimeModule::ShutdownModule()
{
	FCoreDelegates::OnEnginePreExit.RemoveAll(this);
#if WITH_EDITOR && PLATFORM_WINDOWS
	FCoreDelegates::OnEnginePreExit.Remove(ScriptStopHandle);
	ClingFileScripts::Lifecycle::Stop();
#endif
	StopConsole();
	ClingFileScripts::StopWatching();
#if WITH_EDITOR && PLATFORM_WINDOWS
	FClingInterpreterWorker::InvalidateTemplates();
#endif
	ClingNotebookWorker::Shutdown();
	ClingSavedScriptCompiler::Shutdown();
	FCoreDelegates::GetOnPostEngineInit().Remove(StartupReadyHandle);
	InterpreterPool.Shutdown();

	FScopeLock CppLock(&CppInterOpLock);

	SemanticInfoProviders.Empty();
	// CppInterpWrapper destructor will handle cleanup
}

bool FClingRuntimeModule::SupportsDynamicReloading()
{
	return !IsConsoleBusy() && !ClingScriptCache::HasInstalledTypes() && !ClingFileScripts::HasInstalledClass();
}

bool FClingRuntimeModule::IsConfiguredScriptCacheUnavailable() const
{
	return bScriptCacheConfigured && !ClingScriptCache::HasInstalledTypes();
}

bool FClingRuntimeModule::ReinstanceScriptCache(TFunctionRef<void(const TMap<UClass*, UClass*>&)> ReinstanceClasses)
{
	return ReinstanceScriptCache(FString(), [&ReinstanceClasses](const TMap<UClass*, UClass*>& Classes)
	{
		ReinstanceClasses(Classes);
		return true;
	});
}

bool FClingRuntimeModule::ReinstanceScriptCache(const FString& StagedGeneration,
	TFunctionRef<bool(const TMap<UClass*, UClass*>&)> ReinstanceClasses)
{
	return ClingScriptCache::ReinstanceCurrentGeneration(ReinstanceClasses, StagedGeneration);
}

void FClingRuntimeModule::SubmitSavedScriptAsset(const FString& PackageName, const FString& Source, const FString& SavedFilename)
{
	ClingSavedScriptCompiler::Submit(PackageName, Source, SavedFilename);
}

FClingInterpreterExecutionResult FClingRuntimeModule::ProcessConsoleInput(const FString& Source)
{
	if (IsConsoleBusy()) return {false, {}, TEXT("The Cling console is processing queued input.")};
	if (!ConsoleInterpreter.IsValid())
	{
		FString Error;
		ConsoleInterpreter = FClingInterpreterSession::Create(EClingInterpreterBackend::ExternalWorker, TEXT("Default"), Error, true, TEXT("Console"));
		if (!ConsoleInterpreter.IsValid())
		{
			return {false, {}, MoveTemp(Error)};
		}
	}
	auto Result = ConsoleInterpreter.Process(Source);
	if (Result.bSuccess && !Source.IsEmpty() && IsInGameThread()) OnConsoleCommitted.Broadcast(Source);
	return Result;
}

FString FClingRuntimeModule::DiagnoseCppSource(const FString& Source)
{
	FString Error;
	const auto Session = FClingInterpreterSession::Create(EClingInterpreterBackend::ExternalWorker, TEXT("Default"), Error, true, TEXT("Source check"));
	return Session.IsValid() ? Session.CheckSource(Source).Diagnostics : Error;
}

int64 FClingRuntimeModule::CompileCppNode(const FString& Source, const FString& LambdaName, FString& OutError)
{
	const auto Session = FClingInterpreterSession::Create(EClingInterpreterBackend::ExternalWorker, TEXT("Default"), OutError, true, TEXT("C++ node"));
	if (!Session.IsValid())
	{
		return 0;
	}
	const FString Code = Source + FString::Printf(TEXT("\nextern \"C\" __declspec(dllexport) void UEClingNodeRun(long long* Args) { %s(Args); }\n"), *LambdaName);
	auto Result = Session.Process(Code);
	OutError = MoveTemp(Result.Diagnostics);
	return Result.bSuccess ? reinterpret_cast<int64>(Session.GetArtifactExport(TEXT("UEClingNodeRun"))) : 0;
}

void FClingRuntimeModule::LogStartupReady()
{
	ClingScriptCache::Install();
#if WITH_DEV_AUTOMATION_TESTS
	// Run the asset-only test without building unrelated project file scripts.
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
#endif
	{
		ClingFileScripts::StartWatching();
	}
	UE_LOG(LogCling, Display, TEXT("startup_editor_ready mode=%s elapsed_ms=%.3f"),
		bDeferCompilerStartup ? TEXT("deferred") : TEXT("eager"), (FPlatformTime::Seconds() - GStartTime) * 1000.0);
}

CppImpl::CppInterpWrapper& FClingRuntimeModule::GetInterp(int Version)
{
	if (Interps.IsEmpty())
	{
		return BaseInterp;
	}
	const int id = Interps.Num()-Version-1;
	if(Interps.IsValidIndex(id))
		return Interps[id];
	UE_LOG(LogCling,Log,TEXT("Invalid version of Interpreter!"));
	return Interps[Interps.Num()-1];
}

CppImpl::CppInterpWrapper& FClingRuntimeModule::EnsureBaseInterpreter()
{
	FScopeLock Lock(&CppInterOpLock);
	if (!BaseInterp.IsValid())
	{
		BaseInterp = StartNewInterp();
	}
	return BaseInterp;
}

void FClingRuntimeModule::InvalidatePCHProfile(FName PCHProfile)
{
#if WITH_EDITOR && PLATFORM_WINDOWS
	FClingInterpreterWorker::InvalidateTemplates(PCHProfile);
#endif
	{
		FScopeLock Lock(&CompilerPreparationLock);
		if (PCHProfile.IsNone())
		{
			PreparedPCHProfiles.Reset();
			PreparedArtifactPCHProfiles.Reset();
			InterpreterPool.InvalidateAll();
		}
		else
		{
			PreparedPCHProfiles.Remove(PCHProfile);
			PreparedArtifactPCHProfiles.Remove(PCHProfile);
			InterpreterPool.Invalidate(PCHProfile);
		}
	}

	if (!bDeferCompilerStartup)
	{
		if (PCHProfile.IsNone())
		{
			InterpreterPool.Refill();
		}
		else
		{
			InterpreterPool.Prewarm(PCHProfile);
		}
	}
}

bool FClingRuntimeModule::PrepareCompilerProfile(FName PCHProfile, bool bForNativeArtifact, FString* OutAction, FClingCompileTrace* Trace)
{
	FScopeLock Lock(&CompilerPreparationLock);
	UClingSetting* Setting = GetMutableDefault<UClingSetting>();
	if (!bIncludePathsReady)
	{
		Setting->RefreshIncludePaths();
		bIncludePathsReady = true;
	}

	const FClingPCHProfile& Profile = Setting->GetProfile(PCHProfile);
	if (!Profile.bEnabled)
	{
		if (OutAction) *OutAction = TEXT("PCH disabled in this profile. Using text includes.");
		return true;
	}
	TSet<FName>& Prepared = bForNativeArtifact ? PreparedArtifactPCHProfiles : PreparedPCHProfiles;
	if (!Prepared.Contains(Profile.ProfileName) || !FPaths::FileExists(Profile.GetPCHBinaryPath(bForNativeArtifact)))
	{
		if (Trace) Trace->Step(TEXT("Check PCH inputs"));
		if (!Setting->TryGeneratePCHForProfile(Profile.ProfileName, false, bForNativeArtifact, OutAction, Trace))
		{
			return false;
		}
		Prepared.Add(Profile.ProfileName);
	}
	else
	{
		if (Trace) Trace->Step(TEXT("Reuse session PCH"));
		if (OutAction) *OutAction = TEXT("Reused the PCH already prepared in this Editor session.");
	}
	return true;
}

CppImpl::CppInterpWrapper FClingRuntimeModule::StartNewInterp(FName PCHProfile)
{
	if (!PrepareCompilerProfile(PCHProfile))
	{
		return {};
	}
	return StartInterpreterInternal(PCHProfile);
}

CppImpl::CppInterpWrapper& FClingRuntimeModule::StartNewRecordInterp(FName PCHProfile)
{
	return Interps.Add_GetRef(StartNewInterp(PCHProfile));
}

void FClingRuntimeModule::DeleteInterp(int32 Index)
{
	FScopeLock Lock(&CppInterOpLock);
	if (Interps.IsValidIndex(Index))
	{
		void* InterpreterPtr = Interps[Index].GetInterpreter();
		SemanticInfoProviders.Remove(InterpreterPtr);
		Interps.RemoveAt(Index);
	}
}

int32 FClingRuntimeModule::FindInterpIndex(CppImpl::CppInterpWrapper& InInterp)
{
	void* InterpreterPtr = InInterp.GetInterpreter();
	for (int32 i = 0; i < Interps.Num(); ++i)
	{
		if (Interps[i].GetInterpreter() == InterpreterPtr)
			return i;
	}
	return -1;
}

FClingRuntimeModule& FClingRuntimeModule::Get()
{
	return FModuleManager::LoadModuleChecked<FClingRuntimeModule>(TEXT("ClingRuntime"));
}

struct FClingSemanticInfoProvider* FClingRuntimeModule::GetDefaultSemanticInfoProvider()
{
	if (FClingSemanticInfoProvider* Provider = GetSemanticInfoProvider(BaseInterp))
	{
		return Provider;
	}
	return &EmptySemanticInfoProvider;
}

struct FClingSemanticInfoProvider* FClingRuntimeModule::GetSemanticInfoProvider(CppImpl::CppInterpWrapper& InInterp)
{
	void* InterpreterPtr = InInterp.GetInterpreter();
	if (!InInterp.IsValid()) return nullptr;

	if (FClingSemanticInfoProvider* Found = SemanticInfoProviders.Find(InterpreterPtr))
	{
		return Found;
	}

	FClingSemanticInfoProvider& NewProvider = SemanticInfoProviders.Add(InterpreterPtr);
	NewProvider.Refresh(InInterp);
	return &NewProvider;
}

void FClingRuntimeModule::BuildInterpreterArguments(FName PCHProfile, TArray<FString>& Args, bool bForNativeArtifact)
{
	UClingSetting* Setting = GetMutableDefault<UClingSetting>();
	Setting->AppendCompileArgs(Args);
	if (bForNativeArtifact) Args.Add(TEXT("-fpch-validate-input-files-content"));
	Setting->IterThroughIncludePaths([&Args](const FString& Path)
	{
		Args.Add(TEXT("-I"));
		Args.Add(Path.Replace(TEXT("\\"), TEXT("/")));
	});
	Args.Add(TEXT("-include"));
	Args.Add(Setting->GetProfile(PCHProfile).GetPCHHeaderPath(bForNativeArtifact));
}

CppImpl::CppInterpWrapper FClingRuntimeModule::StartInterpreterInternal(FName PCHProfile)
{
	SCOPED_NAMED_EVENT(StartInterpreterInternal, FColor::Red);
#if PLATFORM_WINDOWS
	const FString EmbeddedLibrary = GetLLVMDir() / TEXT("bin/RelWithDebInfo/clangCppInterOp.dll");
	static void* EmbeddedLibraryHandle = FPlatformProcess::GetDllHandle(*EmbeddedLibrary);
	if (!EmbeddedLibraryHandle)
	{
		UE_LOG(LogCling, Error, TEXT("Could not load the embedded compiler library: %s"), *EmbeddedLibrary);
		return {};
	}
#endif
	CppImpl::CppInterpWrapper::EnableDebugOutput();
	const FString TempDllPDBPath = GetLLVMDir() / TEXT("Temp");
	CppImpl::CppInterpWrapper::SetJITDebugOutputDir(StringCast<ANSICHAR>(*TempDllPDBPath).Get());
	const FClingPCHProfile& Profile = GetDefault<UClingSetting>()->GetProfile(PCHProfile);
	TArray<FString> Arguments;
	BuildInterpreterArguments(PCHProfile, Arguments);
	TArray<FAnsiString> Utf8Arguments;
	TArray<const char*> Argv;
	Utf8Arguments.Reserve(Arguments.Num());
	Argv.Reserve(Arguments.Num());
	for (const FString& Argument : Arguments)
	{
		Argv.Add(*Utf8Arguments.Emplace_GetRef(TCHAR_TO_UTF8(*Argument)));
	}

	CppImpl::CppInterpWrapper Interp;
	{
		SCOPED_NAMED_EVENT(TrueStart, FColor::Red);
		const double StartSeconds = FPlatformTime::Seconds();
		const bool bCreated = Interp.CreateInterpreter(Argv.GetData(), Argv.Num(), nullptr, 0);
		const double ElapsedMs = (FPlatformTime::Seconds() - StartSeconds) * 1000.0;
		if (!bCreated || !Interp.IsValid())
		{
			UE_LOG(LogCling, Error, TEXT("CreateInterpreter failed for PCH profile [%s] in %.3f ms"), *Profile.ProfileName.ToString(), ElapsedMs);
			return Interp;
		}
		UE_LOG(LogCling, Log, TEXT("CreateInterpreter %p for PCH profile [%s] in %.3f ms"), Interp.GetInterpreter(), *Profile.ProfileName.ToString(), ElapsedMs);
		if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingNoJITPDB")))
		{
			Interp.EnableDebug(true);
		}
	}
	{
		SCOPED_NAMED_EVENT(DeclareOverride, FColor::Red);
		// Cling-safe UE_LOG wrapper (CLING_LOG macro and ClingLog:: namespace)
		Interp.Declare("#include \"ClingScript/Private/UEClingCoreScript/ClingLogWrapper.h\"");
	}
// #else
	// auto Interp = Cpp::CreateInterpreter(Argv, {});
// #endif
	return Interp;
}

#undef LOCTEXT_NAMESPACE

// ---------------------------------------------------------------------------
// Interpreter Pool (Forwarders for compatibility if needed, or remove)
// ---------------------------------------------------------------------------

// Removed old pool implementation. Logic moved to ClingInterpreterPool.cpp.
	
IMPLEMENT_MODULE(FClingRuntimeModule, ClingRuntime);
