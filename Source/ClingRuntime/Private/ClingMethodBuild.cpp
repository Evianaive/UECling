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
		if (Job->Call.IsCancelled()) return {};
		Log->Step(TEXT("Prepare interpreter and Worker"));
		FString Error;
		Job->Session = FClingInterpreterSession::Create(EClingInterpreterBackend::ExternalWorker,
			TEXT("Default"), Error, false, TEXT("Script Blueprint"), Log, &Job->Source);
		if (!Job->Session.IsValid() || Job->Call.IsCancelled()) return Error;
		auto Result = Job->Session.ProcessTraced(Job->Source.Code, *Log, &Job->Call);
		if (Result.bSuccess)
		{
			Job->Diagnostics = MoveTemp(Result.Diagnostics);
			return {};
		}
		return Result.Diagnostics.IsEmpty() ? FString(TEXT("C++ compilation failed.")) : MoveTemp(Result.Diagnostics);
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
