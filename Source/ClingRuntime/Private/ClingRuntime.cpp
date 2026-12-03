// Copyright Epic Games, Inc. All Rights Reserved.

#include "ClingRuntime.h"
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

void FClingRuntimeModule::StartupModule()
{
	FLogRedirector::RedirectToUELog();
	UClingSetting* Setting = GetMutableDefault<UClingSetting>();
	bScriptCacheConfigured = ClingScriptCache::HasActiveIndex();
	bDeferCompilerStartup = bScriptCacheConfigured ||
		FParse::Param(FCommandLine::Get(), TEXT("UEClingDeferStartup"));
	UE_LOG(LogCling, Display, TEXT("startup_compiler mode=%s"),
		bDeferCompilerStartup ? TEXT("deferred") : TEXT("eager"));
	StartupReadyHandle = FCoreDelegates::GetOnPostEngineInit().AddRaw(this, &FClingRuntimeModule::LogStartupReady);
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
	CppImpl::CppInterpWrapper::EnableDebugOutput();
	FString TempDllPDBPath = GetLLVMDir()/TEXT("Temp");
	// CppImpl::CppInterpWrapper* NullWrapper{nullptr};
	// NullWrapper->SetJITDebugOutputDir(StringCast<ANSICHAR>(*TempDllPDBPath).Get());
	CppImpl::CppInterpWrapper::SetJITDebugOutputDir(StringCast<ANSICHAR>(*TempDllPDBPath).Get());
}

void FClingRuntimeModule::ShutdownModule()
{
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
	return !ClingScriptCache::HasInstalledTypes();
}

bool FClingRuntimeModule::IsConfiguredScriptCacheUnavailable() const
{
	return bScriptCacheConfigured && !ClingScriptCache::HasInstalledTypes();
}

bool FClingRuntimeModule::ReinstanceScriptCache(TFunctionRef<void(const TMap<UClass*, UClass*>&)> ReinstanceClasses)
{
	return ClingScriptCache::ReinstanceCurrentGeneration(ReinstanceClasses);
}

void FClingRuntimeModule::SubmitSavedScriptAsset(const FString& PackageName, const FString& Source, const FString& SavedFilename)
{
	ClingSavedScriptCompiler::Submit(PackageName, Source, SavedFilename);
}

void FClingRuntimeModule::LogStartupReady()
{
	ClingScriptCache::Install();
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
	{
		FScopeLock Lock(&CompilerPreparationLock);
		if (PCHProfile.IsNone())
		{
			PreparedPCHProfiles.Reset();
			InterpreterPool.InvalidateAll();
		}
		else
		{
			PreparedPCHProfiles.Remove(PCHProfile);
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

bool FClingRuntimeModule::PrepareCompilerProfile(FName PCHProfile)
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
		return true;
	}
	if (!PreparedPCHProfiles.Contains(Profile.ProfileName) || !FPaths::FileExists(Profile.GetPCHBinaryPath()))
	{
		if (!Setting->TryGeneratePCHForProfile(Profile.ProfileName))
		{
			return false;
		}
		PreparedPCHProfiles.Add(Profile.ProfileName);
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

CppImpl::CppInterpWrapper FClingRuntimeModule::StartInterpreterInternal(FName PCHProfile)
{
	SCOPED_NAMED_EVENT(StartInterpreterInternal, FColor::Red);
	// FString LLVMDir = GetLLVMDir();
	// FString LLVMInclude = GetLLVMInclude();
	// FString UE_Exec = FPlatformProcess::ExecutablePath();
	UClingSetting* Setting = GetMutableDefault<UClingSetting>();
	// Start ClingInterpreter

	TArray<const char*> Argv;

	// Argv.PRIVATE_ADD("-I");
	// Argv.PRIVATE_ADD(StringCast<ANSICHAR>(*LLVMInclude).Get());
	Setting->AppendCompileArgs(Argv);
	// add all include paths even if we use PCH
	TArray<FAnsiString> Paths;
	auto AddIncludePath = [&Paths,&Argv](const FString& Path)
	{
		Paths.Add(StringCast<ANSICHAR>(*Path.Replace(TEXT("\\"),TEXT("/"))).Get());
		// Cpp::AddIncludePath(StringCast<ANSICHAR>(*Path.Replace(TEXT("\\"),TEXT("/"))).Get());
		Argv.Add("-I");
		Argv.Add(*Paths.Last());
	}; 
	Setting->IterThroughIncludePaths(AddIncludePath);
	
	// include PCH source file to use PCH automatically
	const FClingPCHProfile& Profile = Setting->GetProfile(PCHProfile);
	FAnsiString PCHHeaderFilePath{StringCast<ANSICHAR>(*Profile.GetPCHHeaderPath()).Get()};
	Argv.Add("-include");
	Argv.Add(*PCHHeaderFilePath);

	// Todo use if is debug build
// #if USING_CPPINTEROP_DEBUG
	// the abi of debug build of std::vector is different between unreal and clang! use raw input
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
