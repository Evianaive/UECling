#pragma once

#include "CoreMinimal.h"
#include "ClingCompileTrace.h"
#include "ClingInterpreterSession.h"

#if WITH_EDITOR
/** One interactive Script Blueprint compile. The background task only sees
 *  generated C++. The game thread owns the draft, the asset and publication. */
class CLINGRUNTIME_API FClingMethodBuild
{
public:
	explicit FClingMethodBuild(const FString& Target);
	~FClingMethodBuild();
	FClingMethodBuild(const FClingMethodBuild&) = delete;
	FClingMethodBuild& operator=(const FClingMethodBuild&) = delete;

	void Launch(struct FClingMethodSource&& Source);
	// Opt-in pre-PIE restore of independent, already accepted scripts.
	static bool PrepareGroup(TArray<FClingMethodSource>&& Sources,
		TMap<FString, TUniquePtr<FClingMethodBuild>>& Prepared, FString& Error);
	bool HasStarted() const { return Work.IsValid(); }
	bool Poll(bool bCancel);
	bool WasCancelled() const;
	bool Take(const FString& Code, FClingInterpreterSession& Out, FString& Error, FString* OutDiagnostics = nullptr);

	FClingCompileTrace Trace;

private:
	struct FWork;
	TUniquePtr<FWork> Work;
};
#endif
