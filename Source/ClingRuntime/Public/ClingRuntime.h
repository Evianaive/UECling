// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include <atomic>
#include "Modules/ModuleManager.h"
#include "HAL/CriticalSection.h"
#include "Templates/Function.h"
#include "ClingSemanticInfoProvider.h"
#include "ClingInterpreterPool.h"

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

	FClingSemanticInfoProvider* GetSemanticInfoProvider(CppImpl::CppInterpWrapper& InInterp);
	FClingSemanticInfoProvider* GetDefaultSemanticInfoProvider();

	/** Get the global lock for CppInterOp calls */
	FCriticalSection& GetCppInterOpLock() { return CppInterOpLock; }

	static CppImpl::CppInterpWrapper StartInterpreterInternal(FName PCHProfile = TEXT("Default"));

private:
	bool PrepareDeferredCompiler(FName PCHProfile);
	void LogStartupReady();

	FCriticalSection CppInterOpLock;
	FCriticalSection CompilerPreparationLock;
	FDelegateHandle StartupReadyHandle;
	bool bScriptCacheConfigured = false;
	bool bDeferCompilerStartup = false;
	bool bIncludePathsReady = false;
	TSet<FName> PreparedPCHProfiles;
	FClingSemanticInfoProvider EmptySemanticInfoProvider;
	TMap<void*, FClingSemanticInfoProvider> SemanticInfoProviders;

	FClingInterpreterPool InterpreterPool;
};
