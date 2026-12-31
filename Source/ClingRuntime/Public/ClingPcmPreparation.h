#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
/** Advisory snapshots only. Never use these as permission to bind a PCM. */
namespace ClingPcm
{
enum class EQueue : uint8 { Editor, Scripts, Imports };
enum class EOffer : uint8 { None, Prebuild, BuildTarget, Python };
enum class EPhase : uint8 { Idle, Checking, Building, Verifying, Ready, Failed, Cancelled };

struct CLINGRUNTIME_API FActivity
{
	FString Job;
	FString Error;
	FString ActiveModules;
	EPhase Phase = EPhase::Idle;
	double Started = 0;
	double Ended = 0;
	int32 Batch = 0;
	int32 Written = 0;
	int32 Planned = 0;
	int32 Available = 0;
	bool bExplicit = false;
	bool bBuilt = false;

	bool IsActive() const { return Phase == EPhase::Checking || Phase == EPhase::Building || Phase == EPhase::Verifying; }
	bool ShouldShow(double Now) const;
	FText Describe(EQueue Queue, double Now) const;
};

CLINGRUNTIME_API FActivity GetActivity(EQueue Queue);
/** Single Slate consumer. A follow-up cache check must not erase a pending build result. */
CLINGRUNTIME_API FActivity PollNotification(EQueue Queue);
/** Game thread. Does not start a service or create any cache. */
CLINGRUNTIME_API EOffer StartupOffer();
/** Game thread. Prefetch only for local script users, without loading assets or building a missing surface. */
CLINGRUNTIME_API void PrimeEditorIndex();
CLINGRUNTIME_API bool CanPrebuild();
/** Request an explicit, asynchronous native Editor preparation. No script package or asset required. */
CLINGRUNTIME_API bool Prebuild();
}
#endif
