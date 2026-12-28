#pragma once

#include "CoreMinimal.h"
#include "HAL/PlatformProcess.h"

#if WITH_EDITOR && PLATFORM_WINDOWS

/** One serialized Python queue per Editor. No compiler or AST lives on the game thread. */
class FClingTypedBuildService
{
public:
	enum class EQueue { FileScripts, NativeEditor };
	explicit FClingTypedBuildService(EQueue InQueue = EQueue::FileScripts) : Queue(InQueue) {}
	bool Submit(const FString& Python, const FString& Driver, const FString& Root,
		const FString& JobId, bool bFast, FString& Error);
	bool IsRunning();
	bool CanReuse(const FString& Python, const FString& Driver, bool bFast);
	void Stop();
	const FString& GetDirectory() const { return Directory; }
private:
	FString Options(bool bFast) const;
	const EQueue Queue;
	FProcHandle Handle;
	void* Lifetime = nullptr;
	FString Directory;
	FString Identity;
};

#endif
