#include "ClingMethodBuild.h"

#if WITH_EDITOR
#include "Async/Async.h"
#include "ClingConsoleCall.h"
#include "ClingMethodSignature.h"

struct FClingMethodBuild::FWork
{
	FClingMethodSource Source;
	FString Diagnostics;
	FClingConsoleCall Call;
	TFuture<FString> Result;
	FClingInterpreterSession Session;
};

FClingMethodBuild::FClingMethodBuild(const FString& Target)
	: Trace(TEXT("Script Blueprint"), Target, TEXT("Parse  >  Generate  >  Worker if needed  >  K2  >  Publish"))
{
}

FClingMethodBuild::~FClingMethodBuild()
{
	if (Work && Work->Result.IsValid())
	{
		// Closing the editor must not strand an artifact waiting for a game-thread callback.
		Work->Call.Dispatch(true);
		Work->Result.Wait();
		Trace.Finish(TEXT("cancelled"));
	}
}

void FClingMethodBuild::Launch(FClingMethodSource&& Source)
{
	check(IsInGameThread() && !Work);
	Work = MakeUnique<FWork>();
	Work->Source = MoveTemp(Source);
	Trace.Step(TEXT("Queue Worker"));
	Work->Result = Async(EAsyncExecution::ThreadPool, [Job = Work.Get(), Log = &Trace]() -> FString
	{
		FString Error;
		Job->Session.CompileMethod(Job->Source, *Log, Error, Job->Diagnostics, &Job->Call);
		return Error;
	});
}

bool FClingMethodBuild::Poll(bool bCancel)
{
	check(IsInGameThread() && Work && Work->Result.IsValid());
	Work->Call.Dispatch(bCancel);
	return Work->Result.IsReady();
}

bool FClingMethodBuild::WasCancelled() const
{
	return Work && Work->Call.IsCancelled();
}

bool FClingMethodBuild::PrepareGroup(TArray<FClingMethodSource>&& Sources,
	TMap<FString, TUniquePtr<FClingMethodBuild>>& Prepared, FString& Error)
{
	check(IsInGameThread());
	if (Sources.Num() < 2 || Sources.Num() > 8) return false;
	FClingCompileTrace Batch(TEXT("Script Blueprint"), Sources[0].CacheOwner, TEXT("Restore accepted script group"));
	TArray<FClingInterpreterSession> Sessions;
	TArray<FString> Diagnostics;
	if (!FClingInterpreterSession::CompileGroup(Sources, Batch, Sessions, Diagnostics, Error))
	{
		Batch.Finish(TEXT("fallback"));
		return false;
	}
	for (int32 I = 0; I < Sources.Num(); ++I)
	{
		const FString Name = Sources[I].CacheOwner;
		auto Build = MakeUnique<FClingMethodBuild>(Name);
		Build->Work = MakeUnique<FWork>();
		Build->Work->Session = MoveTemp(Sessions[I]);
		Build->Work->Source = MoveTemp(Sources[I]);
		Build->Work->Diagnostics = MoveTemp(Diagnostics[I]);
		// Feed the same Take() input check as an interactive build.
		TPromise<FString> Ready;
		Build->Work->Result = Ready.GetFuture();
		Ready.SetValue(FString());
		Prepared.Add(Name, MoveTemp(Build));
	}
	Batch.Finish(TEXT("prepared"));
	return true;
}

bool FClingMethodBuild::Take(const FString& Code, FClingInterpreterSession& Out, FString& Error, FString* OutDiagnostics)
{
	check(IsInGameThread() && Work && Work->Result.IsReady());
	Error = Work->Result.Get();
	Work->Result = {};
	if (WasCancelled() || !Code.Equals(Work->Source.Code, ESearchCase::CaseSensitive))
	{
		Trace.Finish(TEXT("superseded"));
		Error = TEXT("The compile inputs changed. Compile the current draft again.");
		return false;
	}
	if (!Error.IsEmpty()) return false;
	if (!Work->Session.IsValid())
	{
		Error = TEXT("Could not start the Script Blueprint compiler.");
		return false;
	}
	Out = MoveTemp(Work->Session);
	if (OutDiagnostics) *OutDiagnostics = MoveTemp(Work->Diagnostics);
	return true;
}
#endif
