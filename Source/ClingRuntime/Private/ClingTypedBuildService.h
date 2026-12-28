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
	enum class EStartup { Pending, Ready, Failed };
	// Polled by the owning queue. Do not block the game thread waiting for Python.
	EStartup PollStartup(FString& Error);
	bool IsRunning();
	bool CanReuse(const FString& Python, const FString& Driver, bool bFast);
	void Stop();
	const FString& GetDirectory() const { return Directory; }
private:
	struct FStartup
	{
		FString Root, Driver, Engine, Options, JobId, LastPython, Key;
		TArray<FString> Candidates;
		int32 Next = 0;
		double Deadline = 0;
		double AttemptDeadline = 0;
		bool bTimedOut = false;
	};
	TOptional<FStartup> Startup;
	bool StartCandidate(FString& Error);
	bool Enqueue(const FString& JobId, FString& Error);
	void CloseProcess();
	FString Options(bool bFast) const;
	const EQueue Queue;
	FProcHandle Handle;
	void* Lifetime = nullptr;
	FString Directory;
	FString Identity;
};

#endif
