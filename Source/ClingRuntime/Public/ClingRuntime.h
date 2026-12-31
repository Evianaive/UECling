// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include <atomic>
#include "Modules/ModuleManager.h"
#include "HAL/CriticalSection.h"
#include "Templates/Function.h"
#include "ClingSemanticInfoProvider.h"
#include "ClingInterpreterPool.h"
#include "ClingInterpreterSession.h"

#include "CppInterOp/CppInterOp.h"

namespace cling
{
	class Interpreter;
}

class UClass;

class CLINGRUNTIME_API FClingRuntimeModule : public IModuleInterface
{
public:

	/** IModuleInterface implementation */
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;
	virtual bool SupportsDynamicReloading() override;

	bool IsConfiguredScriptCacheUnavailable() const;
	bool ReinstanceScriptCache(TFunctionRef<void(const TMap<UClass*, UClass*>&)> ReinstanceClasses);
	bool ReinstanceScriptCache(const FString& StagedGeneration,
		TFunctionRef<bool(const TMap<UClass*, UClass*>&)> ReinstanceClasses);
	void SubmitSavedScriptAsset(const FString& PackageName, const FString& Source, const FString& SavedFilename);
	FClingInterpreterExecutionResult ProcessConsoleInput(const FString& Source);
	/** Output Log commands compile in submission order. Only the artifact runs on the game thread. */
	void QueueConsoleInput(FString Source);
	bool IsConsoleBusy() const;
	void RestartConsoleInterpreter();
	/** Game thread only. A successful console command, or an empty string on session reset. */
	DECLARE_MULTICAST_DELEGATE_OneParam(FConsoleCommitted, const FString&);
	FConsoleCommitted OnConsoleCommitted;
	FString DiagnoseCppSource(const FString& Source);
	int64 CompileCppNode(const FString& Source, const FString& LambdaName, FString& OutError);

	CppImpl::CppInterpWrapper BaseInterp;
	TArray<CppImpl::CppInterpWrapper> Interps;

	CppImpl::CppInterpWrapper& GetInterp(int Version=0);
	CppImpl::CppInterpWrapper& EnsureBaseInterpreter();
	CppImpl::CppInterpWrapper StartNewInterp(FName PCHProfile = TEXT("Default"));
	CppImpl::CppInterpWrapper& StartNewRecordInterp(FName PCHProfile = TEXT("Default"));
	void DeleteInterp(int32 Index);
	int32 FindInterpIndex(CppImpl::CppInterpWrapper& InInterp);
	static FClingRuntimeModule& Get();

	FClingInterpreterPool& GetPool() { return InterpreterPool; }
	void InvalidatePCHProfile(FName PCHProfile);

	FClingSemanticInfoProvider* GetSemanticInfoProvider(CppImpl::CppInterpWrapper& InInterp);
	FClingSemanticInfoProvider* GetDefaultSemanticInfoProvider();

	/** Get the global lock for CppInterOp calls */
	FCriticalSection& GetCppInterOpLock() { return CppInterOpLock; }

	static CppImpl::CppInterpWrapper StartInterpreterInternal(FName PCHProfile = TEXT("Default"));

private:
	friend class FClingInterpreterSession;
	static void BuildInterpreterArguments(FName PCHProfile, TArray<FString>& Args, bool bForNativeArtifact = false);
	bool PrepareCompilerProfile(FName PCHProfile, bool bForNativeArtifact = false, FString* OutAction = nullptr,
		class FClingCompileTrace* Trace = nullptr);
	void LogStartupReady();
	void StopConsole();

	FCriticalSection CppInterOpLock;
	FCriticalSection CompilerPreparationLock;
	FDelegateHandle StartupReadyHandle;
	bool bScriptCacheConfigured = false;
	bool bDeferCompilerStartup = false;
	bool bIncludePathsReady = false;
	TSet<FName> PreparedPCHProfiles;
	TSet<FName> PreparedArtifactPCHProfiles;
	FClingSemanticInfoProvider EmptySemanticInfoProvider;
	TMap<void*, FClingSemanticInfoProvider> SemanticInfoProviders;

	FClingInterpreterPool InterpreterPool;
	FClingInterpreterSession ConsoleInterpreter;
	TSharedPtr<struct FClingConsoleQueue> ConsoleQueue;
};
