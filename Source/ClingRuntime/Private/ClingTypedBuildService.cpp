#include "ClingTypedBuildService.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "ClingSetting.h"
#include "ClingFileScriptWorkspace.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Windows/WindowsHWrapper.h"

bool FClingTypedBuildService::IsRunning()
{
	return Handle.IsValid() && FPlatformProcess::IsProcRunning(Handle);
}

void FClingTypedBuildService::Stop()
{
	if (Handle.IsValid())
	{
		if (IsRunning())
		{
			FFileHelper::SaveStringToFile(TEXT("stop"), *(Directory / TEXT("stop")));
			const double Deadline = FPlatformTime::Seconds() + 0.25;
			while (IsRunning() && FPlatformTime::Seconds() < Deadline)
			{
				FPlatformProcess::Sleep(0.01f);
			}
			if (IsRunning())
			{
				FPlatformProcess::TerminateProc(Handle);
			}
		}
		FPlatformProcess::CloseProc(Handle);
		Handle.Reset();
	}
	if (Lifetime)
	{
		::CloseHandle(Lifetime);
		Lifetime = nullptr;
	}
	Identity.Reset();
}

FString FClingTypedBuildService::Options(bool bFast) const
{
	const UClingSetting* Settings = GetDefault<UClingSetting>();
	FString Args = bFast ? TEXT(" --fast-debug") : TEXT(" --full-debug");
	if (Queue == EQueue::NativeEditor)
	{
		Args += TEXT(" --native-editor-pcm");
		if (Settings->bLazyModuleHeaderLookup) Args += TEXT(" --lazy-headers");
		return Args;
	}
	Args += FString::Printf(TEXT(" --scripts=\"%s\""), *ClingFileScripts::SourceDirectory());
	if (Settings->bReuseScriptUhtSession)
	{
		Args += TEXT(" --resident-uht");
	}
	if (Settings->bReuseScriptDependencies)
	{
		Args += TEXT(" --reuse-dependencies");
	}
	if (bFast && Settings->bReuseScriptPcmTypes)
	{
		Args += TEXT(" --pcm-types");
	}
	if (bFast && Settings->bReuseScriptPcmMethods)
	{
		Args += TEXT(" --pcm-methods");
	}
	if (Settings->bReloadScriptFunctions)
	{
		Args += TEXT(" --reload-functions");
	}
	else if (Settings->bReloadScriptStructMethods)
	{
		Args += TEXT(" --reload-struct-methods");
	}
	if (Settings->bPrewarmScriptDefinitions)
	{
		Args += TEXT(" --prewarm-definitions");
	}
	return Args;
}

static FString BuildServiceKey(const FString& Python, const FString& Driver, const FString& Options)
{
	const FString Project = FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath());
	return Python + TEXT("|") + Driver + TEXT("|") + Project + Options;
}

bool FClingTypedBuildService::CanReuse(const FString& Python, const FString& Driver, bool bFast)
{
	return IsRunning() && BuildServiceKey(Python, Driver, Options(bFast)) == Identity;
}

bool FClingTypedBuildService::Submit(const FString& Python, const FString& Driver, const FString& Root,
	const FString& JobId, bool bFast, FString& Error)
{
	const FString Project = FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath());
	const FString ServiceOptions = Options(bFast);
	const FString Key = BuildServiceKey(Python, Driver, ServiceOptions);
	if (!IsRunning() || Key != Identity)
	{
		Stop();
		Directory = Root / (TEXT("service-") + FGuid::NewGuid().ToString(EGuidFormats::Digits));
		if (!IFileManager::Get().MakeDirectory(*Directory, true))
		{
			Error = FString::Printf(TEXT("Could not create %s"), *Directory);
			return false;
		}
		FString Engine = FPaths::ConvertRelativePathToFull(FPaths::EngineDir());
		FPaths::NormalizeDirectoryName(Engine);
		const FString Args = FString::Printf(TEXT("-B -u \"%s\" \"%s\" \"%s\" %u --engine-dir \"%s\"%s"),
			*Driver, *Project, *Directory, FPlatformProcess::GetCurrentProcessId(), *Engine, *ServiceOptions);
		Handle = FPlatformProcess::CreateProc(*Python, *Args, false, true, true, nullptr, 0, *Directory, nullptr);
		if (!Handle.IsValid())
		{
			Error = FString::Printf(TEXT("Could not start the typed build service with %s."), *Python);
			return false;
		}
		// The lifetime job also owns any descendants still working when the Editor exits.
		Lifetime = ::CreateJobObjectW(nullptr, nullptr);
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION Limits = {};
		Limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
			JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
		if (!Lifetime || !::SetInformationJobObject(Lifetime, JobObjectExtendedLimitInformation, &Limits, sizeof(Limits)) ||
			!::AssignProcessToJobObject(Lifetime, Handle.Get()))
		{
			Error = FString::Printf(TEXT("Could not bind the build service to this Editor (Windows error %u)."), ::GetLastError());
			Stop();
			return false;
		}
		Identity = Key;
	}
	const FString Pending = Directory / TEXT("pending");
	const FString Request = Directory / TEXT("request");
	if (!FFileHelper::SaveStringToFile(JobId, *Pending, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM) ||
		!IFileManager::Get().Move(*Request, *Pending, false))
	{
		Error = FString::Printf(TEXT("Could not queue a build in %s."), *Directory);
		Stop();
		return false;
	}
	return true;
}
#endif
