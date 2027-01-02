#pragma once

#include "CoreMinimal.h"
#include "ClingPcmPreparation.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
class FJsonObject;
struct FClingMethodSource;

namespace ClingPcm
{
// Startup scheduling hint only. Never use this to authorize a restore.
bool HasLocalScript(const FString& Receipts);
}

namespace ClingNativePcm
{
// Owned value. Consumers bind a single validated generation, never a writable module cache.
struct FEnvironment
{
	FString Identity;
	TArray<FString> Arguments;
	TArray<FString> Libraries;
	TArray<FString> Modules;
	// Optional, diagnostic only. The list of validated pins is authoritative.
	FString ImportStatus, ImportModules;
	bool bStandardGraphFallback = false;
	// Completion signal only. Always ask the service to revalidate before binding.
	FString ImportResult;
	// Only the currently adopted script package can supply these declarations.
	TArray<FString> ScriptHeaderArguments;
};

bool UseFastDebugInfo();

/** Describe only the dependencies of this SBP translation unit. An adopted
 *  environment is copied so resolving extra modules cannot mutate the package. */
FString ScriptRequest(const FClingMethodSource* Source, const FEnvironment& Adopted, bool bTextImports = false);
bool SameContainerHints(const FClingMethodSource& A, const FClingMethodSource& B);
void PreferTextFor(const FString& Identity);

// A preview never creates a file, takes the build lock or launches a Worker.
bool CanBuild(FString& Reason);
bool HasCachedSurface(const FString& Cache, bool bFast);

// Per-queue progress is written only by its owning request.
void BeginPreparation(const FString& Id, bool bExplicit);
void TrackImports(const FString& Directory, const FJsonObject& Result);
bool ExtendsFile(const FEnvironment& File, const FEnvironment& Candidate);
void ObserveStage(ClingPcm::EQueue Queue, const FString& Id, const FJsonObject& Stage);
void RecoverStages(ClingPcm::EQueue Queue, const FString& Id, const FJsonObject& Result, int32 Read);
void FinishPreparation(ClingPcm::EQueue Queue, const FString& Id, ClingPcm::EPhase Result,
	int32 Available = 0, const FString& Error = {});
void StopPreparation();
bool IsStopping();

enum class ESource : uint8 { Profile, File, Native };
// Called for the automatic profile only. Recheck after a native build because
// a file package can be adopted while that request is in flight.
ESource SelectDefault(const FEnvironment& File, FString& Reason, bool bNativeReady = false);

// Verify a single immutable binding set before creating a Worker. The file
// service and the on-demand service publish the same read-only representation.
bool IsUsable(const FEnvironment& Environment, FString& Reason, bool bNative = false);
}
#endif
