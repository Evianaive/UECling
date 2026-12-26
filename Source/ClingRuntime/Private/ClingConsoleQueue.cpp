#include "ClingConsoleCall.h"
#include "ClingCompileTrace.h"
#include "ClingRuntime.h"
#include "Async/Async.h"
#include "Containers/Ticker.h"
#include "CoreGlobals.h"
#include "UObject/UObjectGlobals.h"

// Keep one interpreter for the Output Log. The next command must see the
// previous cell's committed generation, even if the user pastes several lines.
struct FClingConsoleQueue : TSharedFromThis<FClingConsoleQueue>
{
	explicit FClingConsoleQueue(FClingRuntimeModule& Runtime, FClingInterpreterSession& InSession)
		: Committed(Runtime.OnConsoleCommitted), Session(InSession) {}

	void Submit(FString Source)
	{
		Commands.Add(MoveTemp(Source));
		if (!Ticker.IsValid())
		{
			Ticker = FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateSP(AsShared(), &FClingConsoleQueue::Tick));
			if (!Session.IsValid())
			{
				UE_LOG(LogTemp, Display, TEXT("Cling is preparing the console in the background. Enter .r to cancel pending commands."));
			}
		}
	}

	bool IsBusy() const { return Active.IsValid() || !Commands.IsEmpty(); }

	void Cancel()
	{
		Commands.Reset();
		if (Active) Active->Dispatch(true);
	}

	void Stop()
	{
		FTSTicker::RemoveTicker(Ticker);
		Ticker.Reset();
		Cancel();
		// No further game-thread work can be requested once cancelled.
		if (Compilation.IsValid()) Compilation.Wait();
	}

private:
	bool Tick(float)
	{
		if (IsEngineExitRequested()) Cancel();
		if (Active)
		{
			if (!IsGarbageCollecting() && !UE::IsSavingPackage() && !GIsTransacting)
			{
				Active->Dispatch(false);
			}
			if (!Compilation.IsReady()) return true;
			auto Response = Compilation.Get();
			Compilation = {};
			if (!Active->IsCancelled())
			{
				Session = MoveTemp(Response.Session);
				if (!Response.Result.bSuccess)
				{
					UE_LOG(LogTemp, Error, TEXT("%s"), *Response.Result.Diagnostics);
				}
				else if (!Response.Source.IsEmpty())
				{
					Committed.Broadcast(Response.Source);
				}
				if (!Response.Result.Output.IsEmpty())
				{
					UE_LOG(LogTemp, Log, TEXT("%s"), *Response.Result.Output);
				}
			}
			Active.Reset();
		}
		if (Commands.IsEmpty())
		{
			Ticker.Reset();
			return false;
		}
		Active = MakeShared<FClingConsoleCall>();
		Compilation = Async(EAsyncExecution::ThreadPool,
			[Call = Active, Code = MoveTemp(Commands[0]), Current = MoveTemp(Session)]() mutable -> FResponse
		{
			FClingCompileTrace Trace(TEXT("Console"), TEXT("C++ command"),
				TEXT("Prepare interpreter  >  Compile  >  Link  >  Load  >  Run"));
			Trace.Step(TEXT("Prepare interpreter"));
			FString Error;
			if (!Current.IsValid() && !Call->IsCancelled())
			{
				Current = FClingInterpreterSession::Create(EClingInterpreterBackend::ExternalWorker, TEXT("Default"), Error, true, TEXT("Console"), &Trace);
			}
			if (!Current.IsValid() || Call->IsCancelled())
			{
				Trace.Finish(Call->IsCancelled() ? TEXT("cancelled") : TEXT("failed"));
				return {{}, {false, {}, MoveTemp(Error)}, {}};
			}
			auto Result = Current.ProcessTraced(Code, Trace, Call.Get());
			Trace.Finish(Call->IsCancelled() ? TEXT("cancelled") : Result.bSuccess ? TEXT("complete") : TEXT("failed"));
			return {MoveTemp(Current), MoveTemp(Result), MoveTemp(Code)};
		});
		Commands.RemoveAt(0, 1, EAllowShrinking::No);
		return true;
	}

	struct FResponse
	{
		FClingInterpreterSession Session;
		FClingInterpreterExecutionResult Result;
		FString Source;
	};
	FClingRuntimeModule::FConsoleCommitted& Committed;
	FClingInterpreterSession& Session;
	FTSTicker::FDelegateHandle Ticker;
	TArray<FString> Commands;
	TSharedPtr<FClingConsoleCall> Active;
	TFuture<FResponse> Compilation;
};

void FClingRuntimeModule::QueueConsoleInput(FString Source)
{
	check(IsInGameThread());
	if (IsEngineExitRequested() || Source.IsEmpty()) return;
	if (!ConsoleQueue) ConsoleQueue = MakeShared<FClingConsoleQueue>(*this, ConsoleInterpreter);
	ConsoleQueue->Submit(MoveTemp(Source));
}

bool FClingRuntimeModule::IsConsoleBusy() const
{
	return ConsoleQueue && ConsoleQueue->IsBusy();
}

void FClingRuntimeModule::RestartConsoleInterpreter()
{
	if (ConsoleQueue) ConsoleQueue->Cancel();
	ConsoleInterpreter = {};
	OnConsoleCommitted.Broadcast(FString());
}

void FClingRuntimeModule::StopConsole()
{
	if (ConsoleQueue) ConsoleQueue->Stop();
	ConsoleQueue.Reset();
	ConsoleInterpreter = {};
}
