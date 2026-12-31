#include "ClingScriptLifecycle.h"

namespace ClingFileScripts
{
FPackageLifecycle& OnPackageLifecycle()
{
	static FPackageLifecycle Event;
	return Event;
}
}

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "ClingLog/ClingLog.h"
#include "CoreGlobals.h"
#include "HAL/PlatformProcess.h"
#include "Subsystems/Subsystem.h"
#include "UObject/UObjectGlobals.h"

namespace ClingFileScripts
{
namespace Lifecycle
{
static TUniquePtr<IModuleInterface> Active;
static bool bStarted = false;
static FString Generation;

static void Notify(EPackagePhase Phase, const FPackageChange& Change)
{
	TArray<FString> Errors;
	OnPackageLifecycle().Broadcast(Phase, Change, Errors);
	for (const auto& Error : Errors)
	{
		UE_LOG(LogCling, Warning, TEXT("Script package listener after preflight: %s"), *Error);
	}
}

static void Deactivate()
{
	if (Active && bStarted)
	{
		bStarted = false;
		Active->PreUnloadCallback();
		Active->ShutdownModule();
	}
}

bool HasModule()
{
	return Active.IsValid();
}

TArray<FString> ServicesToRestart(TConstArrayView<FSourceClass> Classes)
{
	TArray<FString> Services;
	for (const auto& Source : Classes)
	{
		auto* Class = FindObjectSafe<UClass>(nullptr, *Source.ClassPath);
		if (Class && Class->IsChildOf(USubsystem::StaticClass()) &&
			!Class->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists) &&
			Class->GetBoolMetaData(TEXT("UEClingAutoActivate")))
		{
			Services.Add(Source.ClassPath);
		}
	}
	return Services;
}

void Stop()
{
	if (!Generation.IsEmpty())
	{
		FPackageChange Change;
		Change.PreviousGeneration = MoveTemp(Generation);
		Notify(EPackagePhase::Shutdown, Change);
	}
	Deactivate();
	Active.Reset();
}

bool FUpdate::Begin(void* Handle, FString& Error)
{
	check(IsInGameThread() && !bBegan);
	TArray<FString> Errors;
	OnPackageLifecycle().Broadcast(EPackagePhase::Check, Change, Errors);
	if (!Errors.IsEmpty())
	{
		Error = FString::Join(Errors, TEXT("\n"));
		return false;
	}
	const bool bKeepModule = Change.Edit == EPackageEdit::Functions;
	if (!bKeepModule && Handle && !IsRunningCommandlet())
	{
		// Opt in with a plain exported factory. No fake UE module name,
		// ModuleLoaded broadcast or duplicate per-module allocator.
		using FCreate = IModuleInterface* (*)();
		if (const auto Create = reinterpret_cast<FCreate>(
			FPlatformProcess::GetDllExport(Handle, TEXT("UEClingCreateScriptModule"))))
		{
			IModuleInterface* Candidate = Create();
			if (!Candidate || Candidate == Active.Get())
			{
				Error = TEXT("UEClingCreateScriptModule must return a new, unstarted module.");
				return false;
			}
			Staged.Reset(Candidate);
		}
	}
	bBegan = true;
	Notify(EPackagePhase::BeforeReplace, Change);
	if (!bKeepModule)
	{
		Notify(EPackagePhase::Deactivating, Change);
		bWasStarted = bStarted;
		Deactivate();
	}
	return true;
}

FUpdate::~FUpdate()
{
	if (!bBegan) return;
	// A failed preflight never enters this branch. Once UE has consumed a
	// registrar it is unsafe to install old callbacks on a half-replaced class.
	if (!bIncomplete && bWasStarted)
	{
		ActivatePendingScriptModule();
	}
	Notify(bIncomplete ? EPackagePhase::Incomplete : EPackagePhase::Cancelled, Change);
}

void FUpdate::Commit()
{
	check(bBegan && IsInGameThread());
	if (Change.Edit != EPackageEdit::Functions)
	{
		// Destruction still dispatches to the vtable of the creating DLL.
		Active = MoveTemp(Staged);
	}
	Generation = Change.NextGeneration;
	bBegan = false;
	Notify(EPackagePhase::Committed, Change);
}
}

void ActivatePendingScriptModule()
{
	check(IsInGameThread());
	if (Lifecycle::Active && !Lifecycle::bStarted && !IsEngineExitRequested() && !IsRunningCommandlet())
	{
		Lifecycle::bStarted = true;
		Lifecycle::Active->StartupModule();
		Lifecycle::Active->PostLoadCallback();
		UE_LOG(LogCling, Display, TEXT("file_script startup_module generation=%s"), *Lifecycle::Generation);
	}
}
}
#endif
