#include "ClingNativePcm.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "ClingInterpreterWorker.h"
#include "ClingSetting.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformProcess.h"
#include "Interfaces/IPluginManager.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"

namespace ClingNativePcm
{
namespace
{
FString PluginPath(const TCHAR* Relative)
{
	const auto Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
	return Plugin ? FPaths::ConvertRelativePathToFull(Plugin->GetBaseDir() / Relative) : FString();
}

struct FStamp
{
	int64 Size;
	FDateTime Time;
};

// Only Native Editor preparation takes this lock. File adoption, preview, and existing
// sessions are independent, including while the first Worker is producing its PCMs.
FCriticalSection PrepareLock;
struct FGeneration
{
	FEnvironment Inputs;
	TMap<FString, FStamp> Files;

	bool Track(const FString& Name)
	{
		if (FPaths::IsRelative(Name)) return false;
		const auto Info = IFileManager::Get().GetStatData(*Name);
		if (!Info.bIsValid || Info.bIsDirectory || Info.FileSize <= 0) return false;
		Files.Add(Name, FStamp{Info.FileSize, Info.ModificationTime});
		return true;
	}

	bool Current() const
	{
		if (Inputs.Identity.IsEmpty()) return false;
		for (const auto& Pair : Files)
		{
			const auto Info = IFileManager::Get().GetStatData(*Pair.Key);
			if (!Info.bIsValid || Info.FileSize != Pair.Value.Size || Info.ModificationTime != Pair.Value.Time)
				return false;
		}
		return true;
	}
};

bool ReadGeneration(const FString& Path, FGeneration& Next, FString& Error)
{
	FString Text;
	TSharedPtr<FJsonObject> Result;
	TArray<FString> Watch;
	auto& Env = Next.Inputs;
	if (!FFileHelper::LoadFileToString(Text, *Path) ||
		!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Result) || !Result ||
		!Result->TryGetStringField(TEXT("identity"), Env.Identity) || Env.Identity.IsEmpty() ||
		!Result->TryGetStringArrayField(TEXT("arguments"), Env.Arguments) ||
		!Result->TryGetStringArrayField(TEXT("libraries"), Env.Libraries) || Env.Libraries.IsEmpty() ||
		!Result->TryGetStringArrayField(TEXT("pcm"), Env.Modules) || Env.Modules.IsEmpty() ||
		!Result->TryGetStringArrayField(TEXT("watch"), Watch) || Watch.IsEmpty() ||
		!Env.Arguments.Contains(TEXT("-fno-implicit-modules")) ||
		!Env.Arguments.Contains(TEXT("-fno-implicit-module-maps")) ||
		Env.Arguments.ContainsByPredicate([](const FString& Arg) {
			return Arg.StartsWith(TEXT("-include-pch")) || Arg.StartsWith(TEXT("-fmodules-cache-path=")) ||
				Arg.StartsWith(TEXT("-fimplicit-modules"));
		}))
	{
		Error = TEXT("Invalid native Editor PCM result. Check the installed UECling compiler tools.");
		return false;
	}
	FString Missing;
	if (FClingInterpreterWorker::MissingEditorModule(Env.Arguments, &Missing))
	{
		Error = TEXT("Native Editor PCM environment lacks ") + Missing;
		return false;
	}
	Watch.Append(Env.Libraries);
	Watch.Append(Env.Modules);
	for (const FString& File : Watch)
	{
		if (!Next.Track(File))
		{
			Error = TEXT("Native Editor PCM input unavailable: ") + File;
			return false;
		}
	}
	return true;
}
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

bool UseFastDebugInfo()
{
	// Changing the debug format invalidates the PCM configuration. Keep it stable for this session.
	static const bool bFast = !FParse::Param(FCommandLine::Get(), TEXT("UEClingFullDebug")) &&
		(FParse::Param(FCommandLine::Get(), TEXT("UEClingFastDebug")) || GetDefault<UClingSetting>()->bFastScriptDebugInfo);
	return bFast;
}

bool CanBuild(FString& Reason)
{
	if (FParse::Param(FCommandLine::Get(), TEXT("UEClingLegacyPCH")))
	{
		Reason = TEXT("Native Editor PCM disabled by -UEClingLegacyPCH.");
		return false;
	}
	if (!FPaths::IsProjectFilePathSet() || !FPaths::FileExists(PluginPath(TEXT("ModuleBuildInfos.json"))))
	{
		Reason = TEXT("No built project Editor target export. Build the C++ Editor target to enable native PCM.");
		return false;
	}
	Reason = TEXT("Native Editor PCM will be validated or built on demand. No file scripts required.");
	return true;
}

bool Acquire(FEnvironment& Out, FString& Detail, FString& Error)
{
	FScopeLock Lock(&PrepareLock);
	static FGeneration Active;
	if (Active.Current())
	{
		Out = Active.Inputs;
		Detail = TEXT("Reused native Editor PCM environment.");
		return true;
	}
	const FString Driver = PluginPath(TEXT("Tools/ScriptCompiler/NativeEditorPCM.py"));
	const FString Worker = FindClingCompilerWorker();
	const FString Python = FindPython(FString());
	if (Python.IsEmpty() || !FPaths::FileExists(Driver) || !FPaths::FileExists(Worker))
	{
		Error = TEXT("Native Editor PCM needs Python, NativeEditorPCM.py and UEClingScriptCompiler.exe.");
		return false;
	}
	const FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/NativeEditor"));
	if (!IFileManager::Get().MakeDirectory(*Root, true))
	{
		Error = TEXT("Cannot create native PCM directory: ") + Root;
		return false;
	}
	const FString Result = Root / (FGuid::NewGuid().ToString(EGuidFormats::Digits) + TEXT(".json"));
	FString Engine = FPaths::ConvertRelativePathToFull(FPaths::EngineDir());
	FPaths::NormalizeDirectoryName(Engine);
	FString Params = FString::Printf(
		TEXT("-B \"%s\" --project \"%s\" --engine \"%s\" --worker \"%s\" --root \"%s\" --result \"%s\""),
		*Driver, *FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath()), *Engine, *Worker, *Root, *Result);
	for (const TCHAR* Module : FClingInterpreterWorker::GetEditorImports())
		Params += FString(TEXT(" --module ")) + Module;
	if (UseFastDebugInfo()) Params += TEXT(" --fast");
	FString StdOut, StdErr;
	int32 Code = -1;
	UE_LOG(LogTemp, Display, TEXT("UECling native Editor PCM: preparing %s"), *Root);
	const bool bLaunched = FPlatformProcess::ExecProcess(*Python, *Params, &Code, &StdOut, &StdErr, nullptr, true);
	FGeneration Candidate;
	const bool bReady = bLaunched && Code == 0 && ReadGeneration(Result, Candidate, Error);
	IFileManager::Get().Delete(*Result, false, false, true);
	if (!bReady)
	{
		if (Error.IsEmpty())
			Error = FString::Printf(TEXT("Native Editor PCM preparation failed (%d). %s %s"), Code, *StdErr, *StdOut);
		return false;
	}
	UE_LOG(LogTemp, Display, TEXT("UECling native Editor PCM: %s %s"), *StdOut, *StdErr);
	Active = MoveTemp(Candidate);
	Out = Active.Inputs;
	Detail = TEXT("Prepared native Editor PCM environment.");
	return true;
}
}
#endif
