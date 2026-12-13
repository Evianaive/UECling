// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "HAL/CriticalSection.h"
#include "CppInterOp/CppInterOp.h"
#include "ClingCoroUtils.h"
#include <atomic>

/**
 * Manages a pool of pre-warmed Cling interpreters for different PCH profiles.
 */
class CLINGRUNTIME_API FClingInterpreterPool
{
public:
	FClingInterpreterPool();
	~FClingInterpreterPool();

	/** 
	 * Acquire an interpreter. 
	 * This will first try the pool, and if empty, it will start a new creation task.
	 * Returns an invalid wrapper if creation fails or its profile is invalidated.
	 */
	ClingCoro::TClingTask<CppImpl::CppInterpWrapper> AcquireAsync(FName PCHProfile, bool bRefillOnHit = true);
	CppImpl::CppInterpWrapper Acquire(FName PCHProfile, bool bRefillOnHit);

	/** Non-blocking attempt to get from pool. Returns invalid wrapper if empty. */
	CppImpl::CppInterpWrapper TryAcquireImmediate(FName PCHProfile);

	/** Optionally leave the acquired slot empty to avoid scheduling a refill. */
	CppImpl::CppInterpWrapper TryAcquireImmediate(FName PCHProfile, bool bRefillOnHit);

	/** Ensure pools are filled according to settings */
	void Refill();

	/** Fill idle slots for this profile only. Active interpreters are owned by their callers. */
	void Prewarm(FName PCHProfile);

	/** Invalidate pool for a specific profile and optionally refill */
	void Invalidate(FName PCHProfile, bool bRefill = false);
	void InvalidateAll();

	/** Remove pools that are no longer defined in settings */
	void CleanOrphanedPools();

	/** Shutdown the pool, canceling in-flight tasks and deleting pooled interpreters */
	void Shutdown();

private:
	/** Internal creation function that also respects shutdown signals */
	CppImpl::CppInterpWrapper CreateNew(FName PCHProfile);

	struct FProfilePool
	{
		TArray<CppImpl::CppInterpWrapper> Available;
		uint64 Generation = 0;
		int32 InFlight = 0;
	};

	FProfilePool& FindOrAddPool(FName PCHProfile);
	void CreatePoolEntry(FName PCHProfile, uint64 Generation);

	TMap<FName, FProfilePool> Pools;
	uint64 LastGeneration = 0;
	FCriticalSection PoolLock;
	std::atomic<int32> TotalInFlight{0};
	std::atomic<bool> bShuttingDown{false};
};
