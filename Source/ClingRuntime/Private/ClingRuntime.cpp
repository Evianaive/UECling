// Copyright Epic Games, Inc. All Rights Reserved.

#include "ClingRuntime.h"
#include "Misc/MessageDialog.h"
#include "Misc/FileHelper.h"
#include "Modules/ModuleManager.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/CoreDelegates.h"
#include "Misc/Paths.h"
#include "HAL/PlatformProcess.h"
#include "Async/TaskGraphInterfaces.h"
#include <algorithm>
#include "Engine/Engine.h"
#include "CppInterOp/CppInterOp.h"
#include "ClingSetting.h"
#include "ClingIncludeUtils.h"
#include "ClingLog/ClingLog.h"
#include "ClingLog/LogRedirector.h"

#if PLATFORM_WINDOWS
#include <windows.h>
#endif
#define LOCTEXT_NAMESPACE "FClingRuntimeModule"

namespace
{
	std::atomic<bool> GClingRuntimeShuttingDown{false};
}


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
	GClingRuntimeShuttingDown.store(false);
	FCoreDelegates::OnPreExit.AddStatic(&FClingRuntimeModule::HandlePreExit);
	// This code will execute after your module is loaded into memory; the exact timing is specified in the .uplugin file per-module
	FString RelativePath = FPaths::ConvertRelativePathToFull(TEXT(".."));
	
	FLogRedirector::RedirectToUELog();	
	UClingSetting* Setting = GetMutableDefault<UClingSetting>();	
	// Load file contains all module build infos
	Setting->RefreshIncludePaths();
	Setting->GenerateAllPCHProfiles();	
	// Cpp::EnableDebugOutput();
	BaseInterp = StartInterpreterInternal();
	// Initial pool fill
	InterpreterPool.Refill();
	CppImpl::CppInterpWrapper::EnableDebugOutput();
	FString TempDllPDBPath = GetLLVMDir()/TEXT("Temp");
	// CppImpl::CppInterpWrapper* NullWrapper{nullptr};
	// NullWrapper->SetJITDebugOutputDir(StringCast<ANSICHAR>(*TempDllPDBPath).Get());
	CppImpl::CppInterpWrapper::SetJITDebugOutputDir(StringCast<ANSICHAR>(*TempDllPDBPath).Get());
}

void FClingRuntimeModule::ShutdownModule()
{
	GClingRuntimeShuttingDown.store(true);
	InterpreterPool.Shutdown();

	FScopeLock CppLock(&CppInterOpLock);

	SemanticInfoProviders.Empty();
	// CppInterpWrapper destructor will handle cleanup
}

CppImpl::CppInterpWrapper& FClingRuntimeModule::GetInterp(int Version)
{
	const int id = Interps.Num()-Version-1;
	if(Interps.IsValidIndex(id))
		return Interps[id];
	UE_LOG(LogCling,Log,TEXT("Invalid version of Interpreter!"));
	return Interps[Interps.Num()-1];
}

CppImpl::CppInterpWrapper FClingRuntimeModule::StartNewInterp(FName PCHProfile)
{
	return StartInterpreterInternal(PCHProfile);
}

CppImpl::CppInterpWrapper& FClingRuntimeModule::StartNewRecordInterp(FName PCHProfile)
{
	return Interps.Add_GetRef(StartInterpreterInternal(PCHProfile));
}

void FClingRuntimeModule::DeleteInterp(int32 Index)
{
	FScopeLock Lock(&CppInterOpLock);
	if (Interps.IsValidIndex(Index))
	{
		void* InterpreterPtr = Interps[Index].GetInterpreter();
		SemanticInfoProviders.Remove(InterpreterPtr);
		LoadedSearchPaths.Remove(InterpreterPtr);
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

bool FClingRuntimeModule::IsShuttingDown()
{
	return GClingRuntimeShuttingDown.load();
}

void FClingRuntimeModule::HandlePreExit()
{
	GClingRuntimeShuttingDown.store(true);
}

struct FClingSemanticInfoProvider* FClingRuntimeModule::GetDefaultSemanticInfoProvider()
{
	return GetSemanticInfoProvider(BaseInterp);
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
	TRACE_CPUPROFILER_EVENT_SCOPE(Cling::StartInterpreterInternal);
	UClingSetting* Setting = GetMutableDefault<UClingSetting>();
	// Start ClingInterpreter

	TArray<const char*> Argv;

	Setting->AppendCompileArgs(Argv);

	// 只添加核心路径（引擎源码根目录 + 生成的头文件路径）
	// 模块搜索路径将在编译时按需动态添加（参见 AddSearchPathsForCode）
	TArray<FAnsiString> Paths;
	auto AddCorePath = [&Paths, &Argv](const FString& Path)
	{
		if (Path.IsEmpty()) return;
		Paths.Add(StringCast<ANSICHAR>(*Path.Replace(TEXT("\\"), TEXT("/"))).Get());
		Argv.Add("-I");
		Argv.Add(*Paths.Last());
	};

	// 1. 引擎源码根目录（CoreMinimal.h 等必须有）
	AddCorePath(FPaths::ConvertRelativePathToFull(FPaths::EngineSourceDir()));

	// 2. 生成的头文件路径（*.generated.h 必须能找到）
	for (const FString& GenPath : Setting->GeneratedHeaderIncludePaths)
	{
		AddCorePath(GenPath);
	}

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
		Interp.CreateInterpreter(&Argv[0], Argv.Num(),nullptr,0);
		Interp.EnableDebug(true);
		UE_LOG(LogCling,Log,TEXT("CreateInterpreter %p"), Interp.GetInterpreter());
	}
	{
		SCOPED_NAMED_EVENT(DeclareOverride, FColor::Red);
		// Cling-safe UE_LOG wrapper (CLING_LOG macro and ClingLog:: namespace)
		Interp.Declare("#include \"ClingScript/Private/UEClingCoreScript/ClingLogWrapper.h\"");
	}
// #else
	// auto Interp = Cpp::CreateInterpreter(Argv, {});
// #endif

	// 解析 PCH 头文件中的 #include，自动添加对应模块路径
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(Cling::ParsePCHIncludes);
		FString PCHHeaderFilePath_FString = FString(Profile.GetPCHHeaderPath());
		FString PCHHeaderContent;
		if (FFileHelper::LoadFileToString(PCHHeaderContent, *PCHHeaderFilePath_FString))
		{
			int32 AddedPaths = FClingRuntimeModule::Get().AddSearchPathsForCode(Interp, PCHHeaderContent);
			UE_LOG(LogCling, Log, TEXT("[PCHParse] Added %d search path(s) from PCH header: %s"), 
				AddedPaths, *PCHHeaderFilePath_FString);
		}
		else
		{
			UE_LOG(LogCling, Warning, TEXT("[PCHParse] Failed to load PCH header file: %s"), *PCHHeaderFilePath_FString);
		}
	}

	return Interp;
}

#undef LOCTEXT_NAMESPACE

// ---------------------------------------------------------------------------
// 动态搜索路径管理
// ---------------------------------------------------------------------------

/** 将路径标准化为小写 / 分隔符，用于去重 Key */
static FString NormalizeSearchPath(const FString& InPath)
{
	FString Result = FPaths::ConvertRelativePathToFull(InPath);
	FPaths::NormalizeFilename(Result);
	return Result.ToLower();
}

int32 FClingRuntimeModule::AddSearchPathsForCode(CppImpl::CppInterpWrapper& Interp, const FString& CodeText)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Cling::AddSearchPathsForCode)
	if (!Interp.IsValid() || CodeText.IsEmpty())
	{
		return 0;
	}

	UClingSetting* Setting = GetMutableDefault<UClingSetting>();
	if (!Setting)
	{
		return 0;
	}

	TArray<FName> ModuleNames;
	TArray<FString> SearchPaths;
	FClingIncludeUtils::ResolveModulesFromCode(CodeText, Setting, ModuleNames, SearchPaths);

	void* InterpPtr = Interp.GetInterpreter();
	TSet<FString>& InterpPaths = LoadedSearchPaths.FindOrAdd(InterpPtr);

	int32 AddedCount = 0;
	for (const FString& RawPath : SearchPaths)
	{
		if (RawPath.IsEmpty()) continue;

		FString Key = NormalizeSearchPath(RawPath);
		bool bAlreadyLoaded = false;
		InterpPaths.Add(Key, &bAlreadyLoaded);
		if (!bAlreadyLoaded)
		{
			FString NormalizedPath = RawPath.Replace(TEXT("\\"), TEXT("/"));
			Interp.AddIncludePath(StringCast<ANSICHAR>(*NormalizedPath).Get());
			UE_LOG(LogCling, Verbose, TEXT("[DynamicPath] Added include path: %s"), *NormalizedPath);
			++AddedCount;
		}
	}

	if (AddedCount > 0)
	{
		UE_LOG(LogCling, Log, TEXT("[DynamicPath] Added %d new search path(s) for %d module(s)"),
			AddedCount, ModuleNames.Num());
	}

	return AddedCount;
}

void FClingRuntimeModule::AddAllSearchPaths(CppImpl::CppInterpWrapper& Interp)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Cling::AddAllSearchPaths)
	if (!Interp.IsValid())
	{
		return;
	}

	UClingSetting* Setting = GetMutableDefault<UClingSetting>();
	if (!Setting)
	{
		return;
	}

	void* InterpPtr = Interp.GetInterpreter();
	TSet<FString>& InterpPaths = LoadedSearchPaths.FindOrAdd(InterpPtr);

	int32 AddedCount = 0;
	Setting->IterThroughIncludePaths([&](const FString& RawPath)
	{
		if (RawPath.IsEmpty()) return;

		FString Key = NormalizeSearchPath(RawPath);
		bool bAlreadyLoaded = false;
		InterpPaths.Add(Key, &bAlreadyLoaded);
		if (!bAlreadyLoaded)
		{
			FString NormalizedPath = RawPath.Replace(TEXT("\\"), TEXT("/"));
			Interp.AddIncludePath(StringCast<ANSICHAR>(*NormalizedPath).Get());
			++AddedCount;
		}
	});

	UE_LOG(LogCling, Log, TEXT("[DynamicPath] Fallback: added all %d search paths"), AddedCount);
}

// ---------------------------------------------------------------------------
// Interpreter Pool (Forwarders for compatibility if needed, or remove)
// ---------------------------------------------------------------------------

// Removed old pool implementation. Logic moved to ClingInterpreterPool.cpp.
	
IMPLEMENT_MODULE(FClingRuntimeModule, ClingRuntime);
