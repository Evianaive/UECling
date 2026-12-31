// Copyright Epic Games, Inc. All Rights Reserved.

#include "ClingInterpreterPool.h"
#include "ClingRuntime.h"
#include "ClingSetting.h"
#include "Async/Async.h"
#include "HAL/PlatformProcess.h"
#include "ClingLog/ClingLog.h"

namespace
{
void DeleteInterpreters(TArray<CppImpl::CppInterpWrapper>& Interpreters)
{
	for (CppImpl::CppInterpWrapper& Interpreter : Interpreters)
	{
		if (Interpreter.IsValid())
		{
			Interpreter.DeleteInterpreter();
		}
	}
}
}

FClingInterpreterPool::FClingInterpreterPool() = default;

FClingInterpreterPool::~FClingInterpreterPool()
{
	Shutdown();
}

FClingInterpreterPool::FProfilePool& FClingInterpreterPool::FindOrAddPool(FName PCHProfile)
{
	FProfilePool& Pool = Pools.FindOrAdd(PCHProfile);
	if (Pool.Generation == 0)
	{
		Pool.Generation = ++LastGeneration;
	}
	return Pool;
}

ClingCoro::TClingTask<CppImpl::CppInterpWrapper> FClingInterpreterPool::AcquireAsync(FName PCHProfile, bool bRefillOnHit)
{
	if (PCHProfile.IsNone())
	{
		PCHProfile = TEXT("Default");
	}

	CppImpl::CppInterpWrapper Found = TryAcquireImmediate(PCHProfile, bRefillOnHit);
	if (Found.IsValid())
	{
		co_return Found;
	}

	co_await ClingCoro::MoveToBackgroundTask();
	co_return Acquire(PCHProfile, bRefillOnHit);
}

CppImpl::CppInterpWrapper FClingInterpreterPool::Acquire(FName PCHProfile, bool bRefillOnHit)
{
	if (PCHProfile.IsNone())
	{
		PCHProfile = TEXT("Default");
	}

	CppImpl::CppInterpWrapper Found = TryAcquireImmediate(PCHProfile, bRefillOnHit);
	if (Found.IsValid())
	{
		return Found;
	}

	uint64 Generation;
	{
		FScopeLock Lock(&PoolLock);
		if (bShuttingDown.load())
		{
			return {};
		}
		FProfilePool& Pool = FindOrAddPool(PCHProfile);
		Generation = Pool.Generation;
		++Pool.InFlight;
		TotalInFlight.fetch_add(1);
	}

	const double StartTime = FPlatformTime::Seconds();
	UE_LOG(LogCling, Log, TEXT("[InterpPool] Pool miss for [%s], creating new interpreter..."), *PCHProfile.ToString());
	CppImpl::CppInterpWrapper NewInterp = CreateNew(PCHProfile);

	bool bCurrent;
	{
		FScopeLock Lock(&PoolLock);
		FProfilePool* Pool = Pools.Find(PCHProfile);
		const bool bSameGeneration = Pool && Pool->Generation == Generation;
		bCurrent = bSameGeneration && !bShuttingDown.load();
		if (bSameGeneration)
		{
			--Pool->InFlight;
		}
	}
	if (!bCurrent && NewInterp.IsValid())
	{
		NewInterp.DeleteInterpreter();
		NewInterp = {};
	}

	const double Duration = FPlatformTime::Seconds() - StartTime;
	if (NewInterp.IsValid())
	{
		UE_LOG(LogCling, Log, TEXT("[InterpPool] Created new interpreter for [%s] in %.2f seconds."), *PCHProfile.ToString(), Duration);
	}
	else
	{
		UE_LOG(LogCling, Warning, TEXT("[InterpPool] No interpreter available for [%s]."), *PCHProfile.ToString());
	}
	TotalInFlight.fetch_sub(1);
	return NewInterp;
}

CppImpl::CppInterpWrapper FClingInterpreterPool::TryAcquireImmediate(FName PCHProfile)
{
	return TryAcquireImmediate(PCHProfile, true);
}

CppImpl::CppInterpWrapper FClingInterpreterPool::TryAcquireImmediate(FName PCHProfile, bool bRefillOnHit)
{
	if (PCHProfile.IsNone())
	{
		PCHProfile = TEXT("Default");
	}

	CppImpl::CppInterpWrapper Interpreter;
	{
		FScopeLock Lock(&PoolLock);
		FProfilePool* Pool = Pools.Find(PCHProfile);
		if (!bShuttingDown.load() && Pool && !Pool->Available.IsEmpty())
		{
			Interpreter = Pool->Available.Pop();
		}
	}

	if (bRefillOnHit && Interpreter.IsValid())
	{
		Prewarm(PCHProfile);
	}
	return Interpreter;
}

void FClingInterpreterPool::Refill()
{
	const UClingSetting* Settings = GetDefault<UClingSetting>();
	Prewarm(Settings->DefaultPCHProfile.ProfileName);
	for (const FClingPCHProfile& Profile : Settings->PCHProfiles)
	{
		Prewarm(Profile.ProfileName);
	}
}

void FClingInterpreterPool::Prewarm(FName PCHProfile)
{
	const FClingPCHProfile& Profile = GetDefault<UClingSetting>()->GetProfile(PCHProfile);
	if (!Profile.bEnabled || Profile.PoolSize <= 0)
	{
		return;
	}

	PCHProfile = Profile.ProfileName;
	uint64 Generation;
	int32 ToCreate;
	{
		FScopeLock Lock(&PoolLock);
		if (bShuttingDown.load())
		{
			return;
		}

		FProfilePool& Pool = FindOrAddPool(PCHProfile);
		Generation = Pool.Generation;
		ToCreate = FMath::Max(0, Profile.PoolSize - Pool.Available.Num() - Pool.InFlight);
		Pool.InFlight += ToCreate;
		TotalInFlight.fetch_add(ToCreate);
	}

	for (int32 Index = 0; Index < ToCreate; ++Index)
	{
		AsyncTask(ENamedThreads::AnyBackgroundThreadNormalTask, [this, PCHProfile, Generation]()
		{
			CreatePoolEntry(PCHProfile, Generation);
		});
	}
}

void FClingInterpreterPool::Invalidate(FName PCHProfile, bool bRefill)
{
	if (PCHProfile.IsNone())
	{
		PCHProfile = TEXT("Default");
	}

	TArray<CppImpl::CppInterpWrapper> Discarded;
	{
		FScopeLock Lock(&PoolLock);
		if (FProfilePool* Pool = Pools.Find(PCHProfile))
		{
			Discarded = MoveTemp(Pool->Available);
			Pools.Remove(PCHProfile);
		}
	}
	DeleteInterpreters(Discarded);

	if (bRefill)
	{
		Prewarm(PCHProfile);
	}
}

void FClingInterpreterPool::InvalidateAll()
{
	TMap<FName, FProfilePool> Discarded;
	{
		FScopeLock Lock(&PoolLock);
		Discarded = MoveTemp(Pools);
	}
	for (auto& Pair : Discarded)
	{
		DeleteInterpreters(Pair.Value.Available);
	}
}

void FClingInterpreterPool::Shutdown()
{
	{
		FScopeLock Lock(&PoolLock);
		bShuttingDown.store(true);
	}

	while (TotalInFlight.load() > 0)
	{
		FPlatformProcess::Sleep(0.01f);
	}
	InvalidateAll();
}

void FClingInterpreterPool::CleanOrphanedPools()
{
	const UClingSetting* Settings = GetDefault<UClingSetting>();
	TSet<FName> ValidProfiles;
	if (Settings->DefaultPCHProfile.bEnabled && Settings->DefaultPCHProfile.PoolSize > 0)
	{
		ValidProfiles.Add(Settings->DefaultPCHProfile.ProfileName);
	}
	for (const FClingPCHProfile& Profile : Settings->PCHProfiles)
	{
		if (Profile.bEnabled && Profile.PoolSize > 0)
		{
			ValidProfiles.Add(Profile.ProfileName);
		}
	}

	TArray<CppImpl::CppInterpWrapper> Discarded;
	{
		FScopeLock Lock(&PoolLock);
		for (auto It = Pools.CreateIterator(); It; ++It)
		{
			if (!ValidProfiles.Contains(It.Key()))
			{
				Discarded.Append(MoveTemp(It.Value().Available));
				It.RemoveCurrent();
			}
		}
	}
	DeleteInterpreters(Discarded);
}

CppImpl::CppInterpWrapper FClingInterpreterPool::CreateNew(FName PCHProfile)
{
	return FClingRuntimeModule::Get().StartNewInterp(PCHProfile);
}

void FClingInterpreterPool::CreatePoolEntry(FName PCHProfile, uint64 Generation)
{
	{
		FScopeLock Lock(&PoolLock);
		const FProfilePool* Pool = Pools.Find(PCHProfile);
		if (bShuttingDown.load() || !Pool || Pool->Generation != Generation)
		{
			TotalInFlight.fetch_sub(1);
			return;
		}
	}

	CppImpl::CppInterpWrapper NewInterp = CreateNew(PCHProfile);
	{
		FScopeLock Lock(&PoolLock);
		if (FProfilePool* Pool = Pools.Find(PCHProfile); Pool && Pool->Generation == Generation)
		{
			--Pool->InFlight;
			if (!bShuttingDown.load() && NewInterp.IsValid())
			{
				Pool->Available.Add(NewInterp);
				NewInterp = {};
			}
		}
	}

	if (NewInterp.IsValid())
	{
		NewInterp.DeleteInterpreter();
	}
	TotalInFlight.fetch_sub(1);
}
