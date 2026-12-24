#pragma once

#include "CoreMinimal.h"
#include "Async/Future.h"
#include "Misc/ScopeLock.h"

// One in-flight Output Log command. A worker can request a link or a call on
// the game thread. Reset and shutdown must be able to decline it even when
// the Editor will never tick again. No lock is held while running user code.
struct FClingConsoleCall
{
	FString Invoke(TFunctionRef<FString()> Work)
	{
		TFuture<FString> Result;
		{
			FScopeLock Lock(&Mutex);
			if (bCancelled) return TEXT("Console reset.");
			check(!Pending);
			TPromise<FString> Promise;
			Result = Promise.GetFuture();
			Pending = [Work, Promise = MoveTemp(Promise)](bool bRun) mutable
			{
				Promise.SetValue(bRun ? Work() : FString(TEXT("Console reset.")));
			};
		}
		// Work may borrow the worker's stack only until this wait completes.
		return Result.Get();
	}

	void Dispatch(bool bCancel)
	{
		check(IsInGameThread());
		TUniqueFunction<void(bool)> Next;
		{
			FScopeLock Lock(&Mutex);
			if (bCancel) bCancelled = true;
			Next = MoveTemp(Pending);
		}
		if (Next) Next(!bCancelled);
	}

	bool IsCancelled() const { return bCancelled; }

private:
	FCriticalSection Mutex;
	TUniqueFunction<void(bool)> Pending;
	std::atomic<bool> bCancelled{false};
};
