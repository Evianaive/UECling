#include "ClingTypedBuildService.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "ClingPythonRuntime.h"
#include "ClingSetting.h"
#include "ClingScriptCompileOptions.h"
#include "HAL/PlatformMisc.h"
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
	CloseProcess();
	Startup.Reset();
}

void FClingTypedBuildService::CloseProcess()
{
	if (Handle.IsValid())
	{
		if (IsRunning() && Startup.IsSet())
		{
			// A failed startup must not block shutdown waiting for the request loop.
			FPlatformProcess::TerminateProc(Handle);
		}
		else if (IsRunning())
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
		Args += TEXT(" --native-editor-pcm --editor-pcm-graph=") + FClingScriptCompileOptions::Get().EditorGraph;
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
	const FString ServiceOptions = Options(bFast);
	const FString Key = BuildServiceKey(Python, Driver, ServiceOptions);
	if (IsRunning() && Key == Identity) return Enqueue(JobId, Error);
	Stop();
	Directory.Reset();

	FString Engine = FPaths::ConvertRelativePathToFull(FPaths::EngineDir());
	FPaths::NormalizeDirectoryName(Engine);
	auto& Setup = Startup.Emplace();
	Setup.Root = Root;
	Setup.JobId = JobId;
	Setup.Key = Key;
	Setup.Driver = Driver;
	Setup.Engine = Engine;
	Setup.Options = ServiceOptions;
	Setup.Candidates = ClingPython::Candidates(Python, Engine, FPlatformMisc::GetEnvironmentVariable(TEXT("PATH")));
	Setup.LastPython = Python;
	Setup.Deadline = FPlatformTime::Seconds() + ClingPython::SearchSeconds;
	return StartCandidate(Error);
}

bool FClingTypedBuildService::StartCandidate(FString& Error)
{
	auto& Setup = Startup.GetValue();
	while (Setup.Next < Setup.Candidates.Num() && FPlatformTime::Seconds() < Setup.Deadline)
	{
		const FString& Python = Setup.Candidates[Setup.Next++];
		if (!ClingPython::IsExecutable(Python)) continue;
		Setup.LastPython = Python;
		Directory = Setup.Root / (TEXT("service-") + FGuid::NewGuid().ToString(EGuidFormats::Digits));
		if (!IFileManager::Get().MakeDirectory(*Directory, true))
		{
			Error = FString::Printf(TEXT("Could not create %s"), *Directory);
			Stop();
			return false;
		}
		// Use only the bundled standard library and the directory containing the driver.
		// A user PYTHONHOME, PYTHONPATH or sitecustomize can break even a valid installation.
		const FString Args = FString::Printf(TEXT("-E -S -B -u -X utf8 \"%s\" \"%s\" \"%s\" %u --engine-dir \"%s\"%s"),
			*Setup.Driver, *FPaths::ConvertRelativePathToFull(FPaths::GetProjectFilePath()),
			*Directory, FPlatformProcess::GetCurrentProcessId(), *Setup.Engine, *Setup.Options);
		Handle = FPlatformProcess::CreateProc(*Python, *Args, false, true, true, nullptr, 0, *Directory, nullptr);
		if (!Handle.IsValid()) continue;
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
		Setup.AttemptDeadline = FMath::Min(Setup.Deadline, FPlatformTime::Seconds() + ClingPython::StartupSeconds);
		// Publish immediately so cold builds overlap Editor initialization.
		// _read_request must remove this exact marker before running the job.
		return Enqueue(Setup.JobId, Error);
	}
	Error = ClingPython::Failure(Setup.LastPython, Setup.bTimedOut, Directory.IsEmpty() ? FString() : Directory / TEXT("error.log"));
	Stop();
	return false;
}

FClingTypedBuildService::EStartup FClingTypedBuildService::PollStartup(FString& Error)
{
	if (!Startup) return EStartup::Ready;
	const bool bRunning = IsRunning();
	const FString Request = Directory / TEXT("request");
	if (!FPaths::FileExists(Request))
	{
		// Never replay an accepted job, even if the service subsequently exits.
		UE_LOG(LogTemp, Display, TEXT("UECling Python ready queue=%s executable=%s"),
			Queue == EQueue::NativeEditor ? TEXT("EditorPCM") : TEXT("FileScripts"), *Startup->LastPython);
		Identity = MoveTemp(Startup->Key);
		Startup.Reset();
		return EStartup::Ready;
	}
	if (bRunning && FPlatformTime::Seconds() < Startup->AttemptDeadline) return EStartup::Pending;
	// A same-directory rename competes with the driver's unlink. Only the
	// winner owns this job. A failed withdrawal must never cause a replay.
	if (!::MoveFileW(*Request, *(Directory / TEXT("withdrawn"))))
	{
		if (!FPaths::FileExists(Request))
		{
			Identity = MoveTemp(Startup->Key);
			Startup.Reset();
			return EStartup::Ready;
		}
		Error = FString::Printf(TEXT("Cannot withdraw unacknowledged Python request %s. No retry."), *Request);
		Stop();
		return EStartup::Failed;
	}
	Startup->bTimedOut |= bRunning;
	UE_LOG(LogTemp, Display, TEXT("UECling Python startup %s executable=%s session=%s"),
		bRunning ? TEXT("timed out") : TEXT("exited"), *Startup->LastPython, *Directory);
	CloseProcess();
	return StartCandidate(Error) ? EStartup::Pending : EStartup::Failed;
}

bool FClingTypedBuildService::Enqueue(const FString& JobId, FString& Error)
{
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
