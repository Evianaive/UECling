#include "ClingInterpreterSession.h"
#include "ClingScriptCompileOptions.h"
#include "ClingCompileTrace.h"

#include "Async/Future.h"
#include "Async/TaskGraphInterfaces.h"
#include "ClingCoroUtils.h"
#include "ClingConsoleCall.h"
#include "ClingRuntime.h"
#include "ClingSetting.h"
#include "Misc/ScopeLock.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "ClingInterpreterWorker.h"
#include "ClingScriptArtifact.h"
#include "Hash/Blake3.h"
#include "ClingFileScriptCompiler.h"
#include "ClingNativePcm.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Serialization/JsonSerializer.h"
#include "Misc/ScopedSlowTask.h"
#include "ClingFileScriptWorkspace.h"
#include "Dom/JsonObject.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#endif

#if WITH_EDITOR
#include "ClingMethodSignature.h"
namespace ClingNotebookSymbols
{
bool ExtractFunctionSignatures(CppImpl::CppInterpWrapper& Interp, const FString& Code, TArray<FClingFunctionSignature>& Signatures);
void ExecuteFunctionInProcess(CppImpl::CppInterpWrapper& Interp, const FClingFunctionSignature& Signature);
}
#endif

namespace
{
template <typename Work, typename Result>
ClingCoro::TClingTask<void> CompleteInterpreterCall(Work Operation, TPromise<Result> Promise)
{
	Promise.SetValue(Operation());
	co_return;
}

enum class EInterpreterWait { None, EditorPcm, ScriptPcm };

template <typename Work>
auto RunInterpreterCallOnBackground(Work Operation, EInterpreterWait WaitFor = EInterpreterWait::None)
{
	if (!IsInGameThread() || !FTaskGraphInterface::IsRunning())
	{
		return Operation();
	}

	// Only the caller waits. The coroutine can finish on the background thread.
	TPromise<decltype(Operation())> Promise;
	auto Future = Promise.GetFuture();
	CompleteInterpreterCall(MoveTemp(Operation), MoveTemp(Promise)).Launch(TEXT("NotebookInterpreterCall"));
#if WITH_EDITOR && PLATFORM_WINDOWS
	// Interactive requests normally yield to the editor. A synchronous caller
	// cannot tick Slate notifications while waiting for this future.
	if (WaitFor != EInterpreterWait::None && GIsEditor && !IsRunningCommandlet() && !FApp::IsUnattended() && !GIsSlowTask &&
		!Future.WaitFor(FTimespan::FromMilliseconds(250)))
	{
		const auto Queue = WaitFor == EInterpreterWait::ScriptPcm ? ClingPcm::EQueue::Imports : ClingPcm::EQueue::Editor;
		TUniquePtr<FScopedSlowTask> Wait;
		do
		{
			const auto Activity = ClingPcm::GetActivity(Queue);
			if (Activity.IsActive())
			{
				const auto Label = Activity.Describe(Queue, FPlatformTime::Seconds());
				if (!Wait)
				{
					Wait = MakeUnique<FScopedSlowTask>(0, Label);
					Wait->MakeDialogDelayed(0.75f, false, true);
				}
				Wait->EnterProgressFrame(0, Label);
			}
			else if (Wait) break;
		}
		while (!Future.WaitFor(FTimespan::FromMilliseconds(100)));
	}
#endif
	return Future.Get();
}

const TCHAR* NoInterpreter = TEXT("The interpreter session is unavailable.");

#if WITH_EDITOR && PLATFORM_WINDOWS
template <typename Work, typename Result>
ClingCoro::TClingTask<void> CompleteArtifactOnGameThread(Work Operation, TPromise<Result> Promise)
{
	co_await ClingCoro::MoveToGameThread();
	Promise.SetValue(Operation());
}

template <typename Work>
auto InvokeArtifactOnGameThread(Work Operation)
{
	if (IsInGameThread())
	{
		return Operation();
	}
	TPromise<decltype(Operation())> Promise;
	auto Future = Promise.GetFuture();
	CompleteArtifactOnGameThread(MoveTemp(Operation), MoveTemp(Promise)).Launch(TEXT("NotebookArtifactCall"));
	return Future.Get();
}
#endif
}

struct FClingInterpreterSession::FState
{
	FString CompilerLabel;
	FString CompilerDetail;
	FString OptionalPcm, PendingPcm;
	bool bCompilerExited = false;
	bool bContainerPcm = false;
	TSharedPtr<FClingScriptArtifact> ScriptArtifact;
	bool bFailedBeforeLoad = false;
	virtual ~FState() = default;
	FString ConsumerName;
	virtual FClingInterpreterExecutionResult Process(const FString& Code, FClingConsoleCall* Call, FClingCompileTrace& Trace) = 0;
	virtual bool EvaluateInteger(const FString& Expression, int64& OutValue, FString& OutError) = 0;
	virtual int32 GetScope(const FString& Name, FString& OutError) = 0;
	virtual FString GetName(int32 Token, FString& OutError) = 0;
	virtual FClingInterpreterExecutionResult CheckSource(const FString&) { return {false, {}, NoInterpreter}; }
	virtual void* GetArtifactExport(const TCHAR*) { return nullptr; }
	virtual void Refill() {}
	virtual void RefreshSemanticInfo(FClingSemanticInfoProvider& Provider) {}
#if WITH_EDITOR
	virtual bool ExtractFunctionSignatures(const FString& Code, TArray<FClingFunctionSignature>& Signatures) { return false; }
	virtual void ExecuteEditorFunction(const FClingFunctionSignature& Signature)
	{
		UE_LOG(LogTemp, Warning, TEXT("This interpreter cannot invoke Notebook functions with editor property bag arguments."));
	}
#endif

	const FGuid Id = FGuid::NewGuid();
};

struct FClingInterpreterSession::FEmbedded final : FState
{
	FEmbedded(CppImpl::CppInterpWrapper InInterpreter, FName InProfile) : Interpreter(InInterpreter), Profile(InProfile) {}

	~FEmbedded()
	{
		if (FClingRuntimeModule* Runtime = FModuleManager::GetModulePtr<FClingRuntimeModule>(TEXT("ClingRuntime")))
		{
			FScopeLock Lock(&Runtime->GetCppInterOpLock());
			Interpreter.DeleteInterpreter();
		}
	}

	FClingInterpreterExecutionResult Execute(const FString& Code, intptr_t* Value = nullptr)
	{
		FScopeLock Lock(&FClingRuntimeModule::Get().GetCppInterOpLock());
		FClingInterpreterExecutionResult Result;
		Interpreter.BeginStdStreamCapture(CppImpl::CaptureStreamKind::kStdOut);
		Interpreter.BeginStdStreamCapture(CppImpl::CaptureStreamKind::kStdErr);
		if (Value)
		{
			bool bHadError = false;
			*Value = Interpreter.Evaluate(TCHAR_TO_UTF8(*Code), &bHadError);
			Result.bSuccess = !bHadError;
		}
		else
		{
			Result.bSuccess = Interpreter.Process(TCHAR_TO_UTF8(*Code)) == 0;
		}
		Interpreter.EndStdStreamCapture([&Result](const char* Text) { Result.Diagnostics = UTF8_TO_TCHAR(Text); });
		Interpreter.EndStdStreamCapture([&Result](const char* Text) { Result.Output = UTF8_TO_TCHAR(Text); });
		return Result;
	}

	FClingInterpreterExecutionResult Process(const FString& Code, FClingConsoleCall*, FClingCompileTrace& Trace) override
	{
		Trace.Step(TEXT("Embedded interpreter"));
		return Execute(Code);
	}

	bool EvaluateInteger(const FString& Expression, int64& OutValue, FString& OutError) override
	{
		intptr_t Value = 0;
		auto Result = Execute(TEXT("static_cast<long long>((") + Expression + TEXT("))"), &Value);
		OutError = MoveTemp(Result.Diagnostics);
		if (Result.bSuccess)
		{
			OutValue = Value;
		}
		return Result.bSuccess;
	}

	int32 GetScope(const FString& Name, FString& OutError) override
	{
		FScopeLock Lock(&FClingRuntimeModule::Get().GetCppInterOpLock());
		const auto Scope = Interpreter.GetScope(TCHAR_TO_UTF8(*Name));
		if (!Scope)
		{
			return 0;
		}
		if (const int32* Token = ScopeIds.Find(Scope))
		{
			return *Token;
		}
		const int32 Token = Scopes.Add(Scope) + 1;
		ScopeIds.Add(Scope, Token);
		return Token;
	}

	FString GetName(int32 Token, FString& OutError) override
	{
		FScopeLock Lock(&FClingRuntimeModule::Get().GetCppInterOpLock());
		FString Name;
		if (Scopes.IsValidIndex(Token - 1))
		{
			Interpreter.GetName(Scopes[Token - 1], [&Name](const char* Text) { Name = UTF8_TO_TCHAR(Text); });
		}
		return Name;
	}

	void Refill() override { FClingRuntimeModule::Get().GetPool().Prewarm(Profile); }

	void RefreshSemanticInfo(FClingSemanticInfoProvider& Provider) override
	{
		FScopeLock Lock(&FClingRuntimeModule::Get().GetCppInterOpLock());
		Provider.Refresh(Interpreter);
	}

#if WITH_EDITOR
	bool ExtractFunctionSignatures(const FString& Code, TArray<FClingFunctionSignature>& Signatures) override
	{
		return ClingNotebookSymbols::ExtractFunctionSignatures(Interpreter, Code, Signatures);
	}

	void ExecuteEditorFunction(const FClingFunctionSignature& Signature) override
	{
		ClingNotebookSymbols::ExecuteFunctionInProcess(Interpreter, Signature);
	}
#endif

	CppImpl::CppInterpWrapper Interpreter;
	const FName Profile;
	TArray<CppImpl::TCppScope_t> Scopes;
	TMap<CppImpl::TCppScope_t, int32> ScopeIds;
};

#if WITH_EDITOR && PLATFORM_WINDOWS
namespace
{
// Loaded exclusively for the experimental COFF mode. The default DLL path
// never loads the LLVM linker in the Editor.
struct FNotebookObjectLinker
{
	using FLink = int (*)(void**, unsigned, const void*, unsigned, const char*, int, void**, void**, char*, unsigned);
	using FFind = void* (*)(void*, const char*);
	FLink Link = nullptr;
	FFind Find = nullptr;

	FNotebookObjectLinker()
	{
		const FString Path = FPaths::GetPath(FindClingCompilerWorker()) / TEXT("UEClingMemoryLink.dll");
		if (FPaths::FileExists(Path))
		{
			if (void* Module = FPlatformProcess::GetDllHandle(*Path))
			{
				using FVersion = unsigned (*)();
				const auto Version = reinterpret_cast<FVersion>(FPlatformProcess::GetDllExport(Module, TEXT("UEClingMemoryLinkVersion")));
				if (!Version || Version() < 3)
				{
					// Older SDKs can place a cell's data outside its signed REL32 range.
					return;
				}
#if PLATFORM_CPU_ARM_FAMILY || FORCE_ANSI_ALLOCATOR
				Link = reinterpret_cast<FLink>(FPlatformProcess::GetDllExport(Module, TEXT("UEClingLinkObjectV1")));
#else
				Link = reinterpret_cast<FLink>(FPlatformProcess::GetDllExport(Module, TEXT("UEClingLinkObjectV2")));
#endif
				Find = reinterpret_cast<FFind>(FPlatformProcess::GetDllExport(Module, TEXT("UEClingFindObjectExportV1")));
			}
		}
	}
};
}

struct FClingInterpreterSession::FExternal final : FState
{
	using FReply = FClingWorkerReply;

	bool Open(FName Profile, const TArray<FString>& Arguments, FString& OutError,
		const ClingFileScripts::FNotebookEnvironment& Environment, const TCHAR* Consumer, const FClingMethodSource* Script)
	{
		const FClingPCHProfile& Settings = GetDefault<UClingSetting>()->GetProfile(Profile);
		const FString PCH = Environment.Identity.IsEmpty() && Settings.bEnabled ? Settings.GetPCHBinaryPath(true) : FString();
		OutputDirectory = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/NotebookSessions") /
			Id.ToString(EGuidFormats::Digits));
		// The optional Notebook linker cannot publish or restore script DLLs.
		// This includes the short-lived verifiers without a source argument.
		if (!Script && FCString::Strcmp(Consumer, TEXT("Script Blueprint")) != 0 &&
			FParse::Param(FCommandLine::Get(), TEXT("UEClingExperimentalMemoryLink")))
		{
			static const FNotebookObjectLinker Bridge;
			if (!Bridge.Link || !Bridge.Find)
			{
				OutError = TEXT("UEClingMemoryLink.dll is missing or out of date. Update the UECling SDK and restart the Editor, or use the normal Notebook DLL linker.");
				return false;
			}
			ObjectLinker = &Bridge;
		}
		const bool bWarmEdit = Script && Script->Edit && !Script->bRestoreAccepted &&
			FClingScriptCompileOptions::Get().bPreloadModules &&
			Script->Edit->MayNeedCompiler(Script->Code);
		if (!Worker.Open(Settings.ProfileName, PCH, Arguments, OutputDirectory, OutError, Environment.Libraries,
			Environment.Identity, ObjectLinker != nullptr, Consumer,
			bWarmEdit ? Script->CacheOwner : FString())) return false;
		if (Script && !ObjectLinker && PCH.IsEmpty())
		{
			ScriptArtifact = FClingScriptArtifact::Create(*Script, Environment.Identity, Arguments, Worker.GetAllocationLibrary());
			if (ScriptArtifact) ScriptArtifact->bEditProtocol = Worker.SupportsScriptEdits();
			if (ScriptArtifact && Script->bRestoreAccepted && FClingScriptCompileOptions::Get().bBatchDLLs)
			{
				GroupEnvironment = MakeUnique<ClingFileScripts::FNotebookEnvironment>(Environment);
				GroupArguments = Arguments;
			}
		}
		return true;
	}

	FClingInterpreterExecutionResult Process(const FString& Code, FClingConsoleCall* Call, FClingCompileTrace& Trace) override
	{
		return BuildAndInvoke(TEXT("process"), Code, nullptr, Trace, Call);
	}

	FClingInterpreterExecutionResult CheckSource(const FString& Code) override
	{
		const auto Reply = SendString(TEXT("check_source"), TEXT("code"), Code);
		return {Reply.bSuccess, {}, Reply.Error};
	}

	void* GetArtifactExport(const TCHAR* Name) override
	{
		if (ObjectLinker)
		{
			return ObjectLinker->Find(ObjectSession, TCHAR_TO_UTF8(Name));
		}
		if (ScriptArtifact)
		{
			if (void* Image = ScriptArtifact->MethodImage(Name))
				return FPlatformProcess::GetDllExport(Image, Name);
		}
		if (!LatestArtifact) return nullptr;
		return ExportPrefix.IsEmpty() ? FPlatformProcess::GetDllExport(LatestArtifact, Name) :
			FPlatformProcess::GetDllExport(LatestArtifact, *(ExportPrefix + Name));
	}

	bool EvaluateInteger(const FString& Expression, int64& OutValue, FString& OutError) override
	{
		FClingCompileTrace Trace(ConsumerName, Id.ToString(), TEXT("Evaluate integer"));
		auto Result = BuildAndInvoke(TEXT("evaluate_integer"), Expression, &OutValue, Trace);
		Trace.Finish(Result.bSuccess ? TEXT("complete") : TEXT("failed"));
		OutError = MoveTemp(Result.Diagnostics);
		return Result.bSuccess;
	}

	int32 GetScope(const FString& Name, FString& OutError) override
	{
		FReply Reply = SendString(TEXT("get_scope"), TEXT("name"), Name);
		OutError = MoveTemp(Reply.Error);
		int32 Token = 0;
		if (Reply.bSuccess)
		{
			FString Resolved;
			if (!Reply.Fields->TryGetNumberField(TEXT("scope"), Token))
			{
				OutError = TEXT("The external interpreter did not return a scope handle.");
			}
			else if (Token > 0 && Reply.Fields->TryGetStringField(TEXT("name"), Resolved))
			{
				FScopeLock Lock(&SymbolMutex);
				SymbolNames.Add(Token, MoveTemp(Resolved));
			}
		}
		return Token;
	}

	FString GetName(int32 Token, FString& OutError) override
	{
		{
			FScopeLock Lock(&SymbolMutex);
			if (const FString* Name = SymbolNames.Find(Token))
			{
				return *Name;
			}
		}
		const auto Request = MakeShared<FJsonObject>();
		Request->SetNumberField(TEXT("scope"), Token);
		FReply Reply = Send(TEXT("get_name"), Request);
		OutError = MoveTemp(Reply.Error);
		FString Name;
		if (Reply.bSuccess && !Reply.Fields->TryGetStringField(TEXT("name"), Name))
		{
			OutError = TEXT("The external interpreter did not return a scope name.");
		}
		return Name;
	}

private:
	FString Activate(const FString& Dll, int32 Published, void* ObjectInit, void* ObjectValue, int64* OutValue,
		FClingCompileTrace& Trace, FClingConsoleCall* Call, bool bMeasurePhases, double& LoadMs, double& ExecuteMs)
	{
		Trace.Step(TEXT("Dispatch to editor"));
		const auto Work = [&]() -> FString
		{
			Trace.Step(TEXT("Load artifact"));
			const double LoadStart = bMeasurePhases ? FPlatformTime::Seconds() : 0.0;
			void* Handle = ObjectLinker ? nullptr : FPlatformProcess::GetDllHandle(*Dll);
			if (bMeasurePhases)
			{
				LoadMs = (FPlatformTime::Seconds() - LoadStart) * 1000.0;
			}
			if (!ObjectLinker && !Handle)
			{
				return FString::Printf(TEXT("Could not load Notebook artifact %s."), *Dll);
			}
			using FInitialize = void (*)();
			const auto Initialize = reinterpret_cast<FInitialize>(ObjectLinker ? ObjectInit :
				FPlatformProcess::GetDllExport(Handle, TEXT("UEClingNotebookInitialize")));
			using FEvaluate = int64 (*)();
			FEvaluate Evaluate = nullptr;
			if (OutValue)
			{
				const FString Name = FString::Printf(TEXT("UEClingNotebookValue%d"), Published);
				Evaluate = reinterpret_cast<FEvaluate>(ObjectLinker ? ObjectValue : FPlatformProcess::GetDllExport(Handle, *Name));
			}
			if (!Initialize || (OutValue && !Evaluate))
			{
				if (Handle)
				{
					FPlatformProcess::FreeDllHandle(Handle);
				}
				return TEXT("The Notebook artifact is missing its execution entry.");
			}
			// Script functions can escape through UE delegates and objects. Keep
			// activated modules mapped for the lifetime of the Editor process.
			Trace.Step(TEXT("Run entry point"));
			const double ExecuteStart = bMeasurePhases ? FPlatformTime::Seconds() : 0.0;
			Initialize();
			if (Evaluate)
			{
				*OutValue = Evaluate();
			}
			if (bMeasurePhases)
			{
				ExecuteMs = (FPlatformTime::Seconds() - ExecuteStart) * 1000.0;
			}
			LatestArtifact = Handle;
			return {};
		};
		return Call ? Call->Invoke(Work) : InvokeArtifactOnGameThread(Work);
	}

	bool TryRestoreScript(FClingCompileTrace& Trace, FClingConsoleCall* Call)
	{
		Trace.Step(TEXT("Check saved Script Blueprint DLL"));
		const double Start = FPlatformTime::Seconds();
		const auto Check = MakeShared<FJsonObject>();
		FString Dll;
		if (!ScriptArtifact->Read(Check, Dll))
		{
			UE_LOG(LogTemp, Display, TEXT("UECling SBP DLL miss asset=%s key=%s reason=receipt-or-image"),
				*ScriptArtifact->Owner, *ScriptArtifact->Key);
			return false;
		}
		const FReply Verified = Send(TEXT("check_script_inputs"), Check);
		bool bMatch = false;
		FString Reason;
		int32 Count = 0;
		if (Verified.bSuccess && Verified.Fields)
		{
			Verified.Fields->TryGetBoolField(TEXT("match"), bMatch);
			Verified.Fields->TryGetStringField(TEXT("reason"), Reason);
			Verified.Fields->TryGetNumberField(TEXT("input_count"), Count);
		}
		const double Ms = (FPlatformTime::Seconds() - Start) * 1000.;
		if (!bMatch || !FClingScriptArtifact::Reserve(Dll))
		{
			UE_LOG(LogTemp, Display, TEXT("UECling SBP DLL miss asset=%s reason=%s inputs=%d check_ms=%.2f"),
				*ScriptArtifact->Owner, bMatch ? TEXT("already-loaded") : *Reason, Count, Ms);
			return false;
		}
		Trace.Step(TEXT("Reuse saved Script Blueprint DLL"));
		double Load = 0., Run = 0.;
		const FString Error = Activate(Dll, 1, nullptr, nullptr, nullptr, Trace, Call, true, Load, Run);
		if (!Error.IsEmpty())
		{
			// Activate returns errors only before invoking the entry point.
			ScriptArtifact->Invalidate();
			UE_LOG(LogTemp, Display, TEXT("UECling SBP DLL could not restore %s: %s"), *ScriptArtifact->Owner, *Error);
			return false;
		}
		Generation = 1;
		ScriptArtifact->Capture(Check->GetStringField(TEXT("script_proof")), Check->GetStringField(TEXT("previous")), LatestArtifact);
		CompilerDetail += TEXT("\nReused a verified Script Blueprint DLL.");
		UE_LOG(LogTemp, Display, TEXT("UECling SBP DLL hit asset=%s inputs=%d check_ms=%.2f load_ms=%.2f run_ms=%.2f file=%s"),
			*ScriptArtifact->Owner, Count, Ms, Load, Run, *Dll);
		return true;
	}

	FClingInterpreterExecutionResult BuildAndInvoke(const TCHAR* Operation, const FString& Code, int64* OutValue,
		FClingCompileTrace& Trace, FClingConsoleCall* Call = nullptr)
	{
		if (!ExecutionLock.TryLock())
		{
			return {false, {}, TEXT("A Notebook cell is already compiling or running.")};
		}
		ON_SCOPE_EXIT { ExecutionLock.Unlock(); };
		if (bArtifactFailed)
		{
			return {false, {}, TEXT("The Notebook session needs to be replayed after a failed artifact load.")};
		}

		static const bool bTraceFrontend = FParse::Param(FCommandLine::Get(), TEXT("UEClingNotebookFrontendTrace"));
		static const bool bMeasurePhases = bTraceFrontend || FParse::Param(FCommandLine::Get(), TEXT("UEClingNotebookPhaseTiming"));
		const auto Request = MakeShared<FJsonObject>();
		Request->SetStringField(TEXT("code"), Code);
		if (ScriptArtifact && Generation == 0 && !OutValue)
		{
			if (ScriptArtifact->bRestore && TryRestoreScript(Trace, Call)) return {true, {}, {}};
			const auto Check = MakeShared<FJsonObject>();
			if (ScriptArtifact->Plan(Code, Check))
			{
				Trace.Step(TEXT("Validate unchanged script methods"));
				const FReply Verified = Send(TEXT("check_script_inputs"), Check);
				bool bMatch = false;
				if (Verified.bSuccess && Verified.Fields && Verified.Fields->TryGetBoolField(TEXT("match"), bMatch) && bMatch)
				{
					ScriptArtifact->AcceptPlan(Request, LatestArtifact);
					int32 Paths = 0;
					if (Verified.Fields->TryGetNumberField(TEXT("script_parallel_paths"), Paths) && Paths > 0)
						CompilerDetail += FString::Printf(TEXT("\nChecked %d input paths in parallel."), Paths);
					if (ScriptArtifact->ReusesConstructor())
						CompilerDetail += TEXT("\nReused the verified class constructor.");
					if (LatestArtifact)
					{
						Generation = 1;
						Trace.Step(TEXT("Reuse verified method images"));
						CompilerDetail += TEXT("\nReused all verified Script Blueprint methods.");
						return {true, {}, {}};
					}
					Trace.Step(TEXT("Compile changed script method"));
					CompilerDetail += ScriptArtifact->IsFragment()
						? TEXT("\nCompiled one method and reused verified Script Blueprint methods.")
						: TEXT("\nVerified previous inputs and compiled the single method with its constructor.");
				}
				else
				{
					FString Reason;
					if (Verified.Fields) Verified.Fields->TryGetStringField(TEXT("reason"), Reason);
					CompilerDetail += TEXT("\nBuilding the complete script. Input check: ") +
						(Reason.IsEmpty() ? FString(TEXT("unavailable")) : Reason);
					UE_LOG(LogTemp, Display, TEXT("UECling SBP method reuse miss asset=%s reason=%s"),
						*ScriptArtifact->Owner, *Reason);
				}
			}
			Request->SetStringField(TEXT("script_key"), ScriptArtifact->Key);
			ScriptArtifact->DescribeEdit(Request);
		}
		if (bMeasurePhases)
		{
			Request->SetBoolField(TEXT("measure_phases"), true);
			Request->SetBoolField(TEXT("trace_frontend"), bTraceFrontend);
		}
		Trace.Step(TEXT("Compile (Worker round trip)"));
		const double CompileStart = bMeasurePhases ? FPlatformTime::Seconds() : 0.0;
		const FReply Reply = Send(Operation, Request);
		const double CompileMs = bMeasurePhases ? (FPlatformTime::Seconds() - CompileStart) * 1000.0 : 0.0;
		FString TracePath;
		if (bTraceFrontend && Reply.Fields && !Reply.Fields->TryGetStringField(TEXT("trace_path"), TracePath))
		{
			FString Error;
			if (Reply.Fields->TryGetStringField(TEXT("trace_error"), Error))
			{
				UE_LOG(LogTemp, Warning, TEXT("Notebook frontend trace could not be saved: %s"), *Error);
			}
		}
		if (!Reply.bSuccess)
		{
			bool bReplay = false;
			bFailedBeforeLoad = true;
			bCompilerExited = Reply.bExited;
			bArtifactFailed = Reply.Fields && Reply.Fields->TryGetBoolField(TEXT("replay_required"), bReplay) && bReplay;
			return {false, {}, Reply.Error};
		}
		int32 Published = 0;
		if (!Reply.Fields->TryGetNumberField(TEXT("generation"), Published) || Published != Generation + 1)
		{
			bArtifactFailed = true;
			return {false, {}, TEXT("The Notebook compiler returned a mismatched artifact generation.")};
		}
		if (ScriptArtifact)
		{
			int32 Count = 0;
			bool bRetry = false;
			if (Reply.Fields->TryGetNumberField(TEXT("script_warm_hits"), Count) && Count > 0)
				CompilerDetail += FString::Printf(TEXT("\nReused %d preloaded modules."), Count);
			if (Reply.Fields->TryGetNumberField(TEXT("script_template_hits"), Count) && Count > 0)
				CompilerDetail += FString::Printf(TEXT("\nReused %d prewarmed definitions."), Count);
			if (Reply.Fields->TryGetBoolField(TEXT("script_template_fallback"), bRetry) && bRetry)
				CompilerDetail += TEXT("\nInitialization changed. Compiled with the regular frontend.");
		}
		// The timeline stamps the marker before appending it to Saved. Slow
		// storage can extend this interval without the linker being involved.
		const double MarkerStart = FPlatformTime::Seconds();
		Trace.Step(TEXT("Link"));
		const double LinkStart = FPlatformTime::Seconds();
		const auto OnGameThread = [Call](TFunctionRef<FString()> Work)
		{
			return Call ? Call->Invoke(Work) : InvokeArtifactOnGameThread(Work);
		};
		void* ObjectInit = nullptr;
		void* ObjectValue = nullptr;
		FReply Link;
		TSharedPtr<FJsonObject> LinkTiming;
		if (ObjectLinker)
		{
			FString Hash;
			if (Reply.Object.IsEmpty() || !Reply.Fields->TryGetStringField(TEXT("object_sha256"), Hash) || Hash.Len() != 64)
			{
				bArtifactFailed = true;
				return {false, {}, TEXT("Missing COFF data. Verify the paired UECling Worker and linker.")};
			}
			Link.Error = OnGameThread([&]() -> FString
			{
				char Message[4096]{};
				if (!ObjectLinker->Link(&ObjectSession, Published, Reply.Object.GetData(), Reply.Object.Num(),
					TCHAR_TO_UTF8(*Hash), OutValue != nullptr, &ObjectInit, &ObjectValue, Message, sizeof(Message)) ||
					!ObjectInit || (OutValue && !ObjectValue))
				{
					return FString::Printf(TEXT("COFF linking failed. Restart using the DLL linker. %s"), UTF8_TO_TCHAR(Message));
				}
				return {};
			});
			Link.bSuccess = Link.Error.IsEmpty();
			UE_LOG(LogTemp, Display, TEXT("Notebook memory_link session=%s generation=%d bytes=%d linked=%d"),
				*Id.ToString(EGuidFormats::Digits), Published, Reply.Object.Num(), Link.bSuccess);
		}
		else
		{
			LinkTiming = MakeShared<FJsonObject>();
			Link = RunInterpreterCallOnBackground([&]()
			{
				LinkTiming->SetNumberField(TEXT("dispatch_ms"), (FPlatformTime::Seconds() - LinkStart) * 1000.);
				return Worker.Link(Reply.Fields.ToSharedRef(), *LinkTiming);
			});
		}
		const double LinkRoundTripMs = (FPlatformTime::Seconds() - LinkStart) * 1000.0;
		if (LinkTiming)
		{
			const double MarkerMs = (LinkStart - MarkerStart) * 1000.;
			LinkTiming->SetNumberField(TEXT("marker_ms"), MarkerMs);
			double Lld = -1.;
			if (Link.Fields && Link.Fields->TryGetNumberField(TEXT("link_ms"), Lld) && FMath::IsFinite(Lld) && Lld >= 0.)
				LinkTiming->SetNumberField(TEXT("link_ms"), Lld);
			LinkTiming->SetNumberField(TEXT("link_roundtrip_ms"), LinkRoundTripMs);
			LinkTiming->SetStringField(TEXT("session"), Id.ToString(EGuidFormats::Digits));
			LinkTiming->SetNumberField(TEXT("generation"), Published);
			LinkTiming->SetBoolField(TEXT("ok"), Link.bSuccess);
			if (LinkRoundTripMs + MarkerMs >= 1000.)
			{
				UE_LOG(LogTemp, Display,
					TEXT("UECling slow link job=%s session=%s generation=%d marker_ms=%.2f link_roundtrip_ms=%.2f link_ms=%.2f"),
					*Trace.GetId(), *Id.ToString(EGuidFormats::Digits), Published, MarkerMs, LinkRoundTripMs, Lld);
			}
		}
		if (!Link.bSuccess)
		{
			Trace.Step(TEXT("Handle link failure"), LinkTiming);
			bFailedBeforeLoad = !ObjectLinker;
			bArtifactFailed = true;
			return {false, {}, Reply.Error + Link.Error};
		}
		Trace.Step(TEXT("Commit artifact"), LinkTiming);
		const auto Commit = MakeShared<FJsonObject>();
		Commit->SetNumberField(TEXT("generation"), Published);
		const FReply Accepted = Send(TEXT("commit"), Commit);
		if (!Accepted.bSuccess)
		{
			bArtifactFailed = true;
			return {false, {}, Accepted.Error};
		}
		// PE imports identify their dependency by basename. Include the session
		// GUID so a replay cannot bind an import to a previous session's image.
		const FString Dll = OutputDirectory /
			FString::Printf(TEXT("%s-Cell%d.dll"), *Id.ToString(EGuidFormats::Digits), Published);
		double LoadMs = 0.0;
		double ExecuteMs = 0.0;
		FString LoadError = Activate(Dll, Published, ObjectInit, ObjectValue, OutValue, Trace, Call,
			bMeasurePhases, LoadMs, ExecuteMs);
		if (bMeasurePhases)
		{
			double FrontendMs = -1.0;
			double CoffMs = -1.0;
			double LldMs = -1.0;
			Reply.Fields->TryGetNumberField(TEXT("frontend_ms"), FrontendMs);
			Reply.Fields->TryGetNumberField(TEXT("coff_ms"), CoffMs);
			if (Link.Fields)
			{
				Link.Fields->TryGetNumberField(TEXT("link_ms"), LldMs);
			}
			else
			{
				LldMs = LinkRoundTripMs;
			}
			FString PCH;
			Reply.Fields->TryGetStringField(TEXT("pch"), PCH);
			UE_LOG(LogTemp, Display,
				TEXT("Notebook artifact phases session=%s generation=%d frontend_ms=%.3f coff_ms=%.3f link_ms=%.3f dll_load_ms=%.3f execute_ms=%.3f compile_roundtrip_ms=%.3f link_roundtrip_ms=%.3f pch=\"%s\" trace=\"%s\""),
				*Id.ToString(EGuidFormats::Digits), Published, FrontendMs, CoffMs, LldMs, LoadMs, ExecuteMs, CompileMs,
				LinkRoundTripMs, *PCH, *TracePath);
		}
		if (!LoadError.IsEmpty())
		{
			bArtifactFailed = true;
			return {false, {}, MoveTemp(LoadError)};
		}
		if (ScriptArtifact && Published == 1)
		{
			FClingScriptArtifact::Reserve(Dll);
			ScriptArtifact->Record(Reply.Fields, Dll, Id, LatestArtifact);
		}
		Generation = Published;
		return {true, {}, Reply.Error};
	}

	FReply SendString(const TCHAR* Operation, const TCHAR* Field, const FString& Value)
	{
		const auto Request = MakeShared<FJsonObject>();
		Request->SetStringField(Field, Value);
		return Send(Operation, Request);
	}

	FReply Send(const TCHAR* Operation, const TSharedRef<FJsonObject>& Request)
	{
		return RunInterpreterCallOnBackground([this, Operation, Request]()
		{
			return Worker.Send(Operation, Request);
		});
	}

	FClingInterpreterWorker Worker;
	friend class FClingInterpreterSession;
	TUniquePtr<ClingFileScripts::FNotebookEnvironment> GroupEnvironment;
	TArray<FString> GroupArguments;
	FString ExportPrefix;
	FString OutputDirectory;
	FCriticalSection ExecutionLock, SymbolMutex;
	TMap<int32, FString> SymbolNames;
	void* LatestArtifact = nullptr;
	const FNotebookObjectLinker* ObjectLinker = nullptr;
	void* ObjectSession = nullptr;
	int32 Generation = 0;
	bool bArtifactFailed = false;
};
#endif

#if WITH_EDITOR && PLATFORM_WINDOWS
// Preview and compilation must agree. This selection has no disk writes, PCH
// generation or Worker startup, and never mutates a published PCM environment.
static FString SelectExternalInputs(FName Profile, ClingFileScripts::FNotebookEnvironment& Environment,
	FString& Reason, bool& bNative)
{
	bNative = false;
	FString Phase;
	const bool bAutomatic = Profile.IsNone() || Profile == TEXT("Default");
	if (!bAutomatic)
	{
		Reason = FString::Printf(TEXT("Explicit profile '%s' selected."), *Profile.ToString());
	}
	else
	{
		ClingFileScripts::GetNotebookEnvironment(Environment, &Phase);
		const auto Source = ClingNativePcm::SelectDefault(Environment, Reason);
		bNative = Source == ClingNativePcm::ESource::Native;
		if (Source != ClingNativePcm::ESource::File)
		{
			// Only the active package's declaration arguments can be shared.
			Environment.Identity.Reset();
			Environment.Arguments.Reset();
			Environment.Libraries.Reset();
			Environment.Modules.Reset();
		}
	}
	const bool bUseModules = !Environment.Identity.IsEmpty();
	if (!bUseModules && !Environment.ScriptHeaderArguments.IsEmpty())
	{
		if (Phase == TEXT("active")) Reason += TEXT(" Using the active script generated headers.");
		else Environment.ScriptHeaderArguments.Reset();
	}
	const auto& Settings = GetDefault<UClingSetting>()->GetProfile(Profile);
	if (bNative) return TEXT("PCM · Editor");
	return bUseModules ? FString::Printf(TEXT("PCM × %d"), Environment.Modules.Num()) :
		Settings.bEnabled ? TEXT("PCH · ") + Settings.ProfileName.ToString() : FString(TEXT("Text includes"));
}
#endif

FString FClingInterpreterSession::PreviewMethodCompiler()
{
#if WITH_EDITOR && PLATFORM_WINDOWS
	ClingFileScripts::FNotebookEnvironment Environment;
	FString Reason;
	bool bNative;
	const FString Label = SelectExternalInputs(TEXT("Default"), Environment, Reason, bNative);
	const auto& Settings = GetDefault<UClingSetting>()->GetProfile(TEXT("Default"));
	if (!bNative && Environment.Identity.IsEmpty() && Settings.bEnabled && !FPaths::FileExists(Settings.GetPCHBinaryPath(true)))
		Reason += TEXT("\nThe first compile will build a PCH and may take a while.");
	return Label + TEXT("\n") + Reason;
#else
	return {};
#endif
}

FClingInterpreterSession FClingInterpreterSession::Create(EClingInterpreterBackend Backend, FName Profile,
	FString& OutError, bool bRefillOnHit, const TCHAR* Consumer, FClingCompileTrace* Trace, const FClingMethodSource* Script)
{
	return CreateImpl(Backend, Profile, OutError, bRefillOnHit, Consumer, Trace, Script, false);
}

FClingInterpreterSession FClingInterpreterSession::CreateImpl(EClingInterpreterBackend Backend, FName Profile,
	FString& OutError, bool bRefillOnHit, const TCHAR* Consumer, FClingCompileTrace* Trace, const FClingMethodSource* Script,
	bool bTextImports)
{
	return RunInterpreterCallOnBackground([&]()
	{
		FClingInterpreterSession Session;
		OutError.Reset();
		FClingRuntimeModule& Runtime = FClingRuntimeModule::Get();
		switch (Backend)
		{
		case EClingInterpreterBackend::Embedded:
		{
			CppImpl::CppInterpWrapper Interpreter = Runtime.GetPool().Acquire(Profile, bRefillOnHit);
			if (Interpreter.IsValid())
			{
				Session.State = MakeShared<FEmbedded, ESPMode::ThreadSafe>(Interpreter, Profile);
				Session.State->CompilerLabel = TEXT("Embedded");
				Session.State->CompilerDetail = TEXT("Embedded interpreter profile: ") + Profile.ToString();
			}
			else
			{
				OutError = TEXT("Could not create the embedded interpreter.");
			}
			break;
		}
		case EClingInterpreterBackend::ExternalWorker:
#if WITH_EDITOR && PLATFORM_WINDOWS
		{
			ClingFileScripts::FNotebookEnvironment Environment;
			FString Reason, Action;
			bool bNative;
			FString Label = SelectExternalInputs(Profile, Environment, Reason, bNative);
			const FString Imports = ClingNativePcm::ScriptRequest(Script, Environment, bTextImports);
			const bool bExtendFile = !bNative && !Environment.Identity.IsEmpty() && !Imports.IsEmpty();
			if (bNative || bExtendFile)
			{
				if (Trace) Trace->Step(bExtendFile ? TEXT("Resolve script modules") : TEXT("Prepare native Editor PCM"));
				ClingFileScripts::FNotebookEnvironment Native;
				if (!ClingFileScripts::PrepareNativeEditorEnvironment(Native, OutError, Trace, false, Imports, bExtendFile)) return Session;
				// Do not retain stale script headers or splice maps across a concurrent file build.
				ClingFileScripts::FNotebookEnvironment Latest;
				FString Phase, Selection;
				ClingFileScripts::GetNotebookEnvironment(Latest, &Phase);
				if (bExtendFile)
				{
					if (Latest.Identity != Environment.Identity || Latest.ScriptHeaderArguments != Environment.ScriptHeaderArguments ||
						!ClingNativePcm::ExtendsFile(Environment, Native))
					{
						OutError = TEXT("File script environment changed while resolving Script Blueprint modules. Compile again.");
						return Session;
					}
					Environment = MoveTemp(Native);
				}
				else if (ClingNativePcm::SelectDefault(Latest, Selection, true) == ClingNativePcm::ESource::File && Imports.IsEmpty())
				{
					Environment = MoveTemp(Latest);
					bNative = false;
					Reason = TEXT("Using the newly adopted file script environment.");
				}
				else
				{
					const bool bActive = Phase == TEXT("active");
					if (Native.ImportStatus == TEXT("hit") && (bActive ?
						Latest.ScriptHeaderArguments != Environment.ScriptHeaderArguments : !Environment.ScriptHeaderArguments.IsEmpty()))
					{
						// A file build published a different include overlay while the
						// optional PCM was being checked. Never attach it to a stale map.
						const FString Text = ClingNativePcm::ScriptRequest(Script, Environment, true);
						if (!ClingFileScripts::PrepareNativeEditorEnvironment(Native, OutError, Trace, false, Text, false)) return Session;
					}
					Environment = MoveTemp(Native);
					if (bActive && Environment.ImportStatus != TEXT("hit")) Environment.Arguments.Append(Latest.ScriptHeaderArguments);
					Reason = TEXT("Using independently prepared native Editor PCM files.");
					if (!Selection.IsEmpty()) Reason += TEXT(" ") + Selection;
				}
				Label = FString::Printf(TEXT("PCM × %d"), Environment.Modules.Num());
				if (Environment.bStandardGraphFallback)
					Reason += TEXT(" The selected PCM layout was incompatible. Using the verified Standard layout for this service.");
				if (!Environment.ImportStatus.IsEmpty())
					Reason += FString::Printf(TEXT(" SBP PCM %s (%s)."), *Environment.ImportStatus, *Environment.ImportModules);
				else if (bTextImports)
					Reason += TEXT(" Retried optional module headers as text.");
			}
			const bool bUseModules = !Environment.Identity.IsEmpty();
			if (!bUseModules)
				UE_LOG(LogTemp, Display, TEXT("UECling compiler [%s] selected %s. %s"), Consumer, *Label, *Reason);
			if (Trace) Trace->Step(bUseModules ? TEXT("Validate shared PCM files") : TEXT("Prepare PCH profile"));
			if (bUseModules || Runtime.PrepareCompilerProfile(Profile, true, &Action, Trace))
			{
				TArray<FString> Arguments;
				if (bUseModules)
				{
					for (const FString& Module : Environment.Modules)
					{
						if (!FPaths::FileExists(Module))
						{
							OutError = TEXT("A shared PCM is missing: ") + Module +
								(bNative ? TEXT(". Retry to prepare native modules.") : TEXT(". Rebuild file scripts and retry."));
							return Session;
						}
					}
					Arguments = Environment.Arguments;
					UE_LOG(LogTemp, Display, TEXT("%s using %s environment %s modules=%d"),
						Consumer, bNative ? TEXT("native Editor") : TEXT("adopted file"), *Environment.Identity, Environment.Modules.Num());
				}
				else
				{
					Runtime.BuildInterpreterArguments(Profile, Arguments, true);
					Arguments.Append(Environment.ScriptHeaderArguments);
				}
				// An interactive source has no physical directory to search for
				// quoted includes. Share the project's script root with the editor.
				const FString ScriptRoot = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / ClingFileScripts::SourceDirectory());
				if (!Arguments.Contains(ScriptRoot))
				{
					Arguments.Add(TEXT("-I"));
					Arguments.Add(ScriptRoot);
				}
				if (Trace) Trace->Step(TEXT("Open Worker session"));
				const auto Worker = MakeShared<FExternal, ESPMode::ThreadSafe>();
				if (Worker->Open(Profile, Arguments, OutError, Environment, Consumer, Script))
				{
					Worker->CompilerLabel = Label;
					Worker->PendingPcm = Environment.ImportResult;
					Worker->bContainerPcm = Environment.Arguments.Contains(TEXT("-DUECLING_SBP_CONTAINER_PCM=1"));
					if (Environment.ImportStatus == TEXT("hit")) Worker->OptionalPcm = Environment.Identity;
					Worker->CompilerDetail = Action.IsEmpty() ? Reason : Reason + TEXT("\n") + Action;
					UE_LOG(LogTemp, Display, TEXT("UECling compiler [%s] ready: %s. %s %s"), Consumer, *Label, *Reason, *Action);
					Session.State = Worker;
				}
			}
			else
			{
				OutError = FString::Printf(TEXT("Could not prepare %s for %s. %s See the PCH log for details."), *Label, Consumer, *Reason);
			}
		}
#else
			OutError = TEXT("The external interpreter is available in the Windows Editor.");
#endif
			break;
		default:
			OutError = TEXT("Unknown interpreter backend.");
			break;
		}
		if (Session.State) Session.State->ConsumerName = Consumer;
		return Session;
	}, Backend == EClingInterpreterBackend::ExternalWorker ? EInterpreterWait::EditorPcm : EInterpreterWait::None);
}

FString FClingInterpreterSession::GetCompilerLabel() const
{
	return State ? State->CompilerLabel : FString();
}

FString FClingInterpreterSession::GetCompilerDetail() const
{
	return State ? State->CompilerDetail : FString();
}

FGuid FClingInterpreterSession::GetId() const
{
	return State ? State->Id : FGuid();
}

FClingInterpreterExecutionResult FClingInterpreterSession::Process(const FString& Code) const
{
	FClingCompileTrace Trace(State ? State->ConsumerName : TEXT("Interpreter"), GetId().ToString(),
		TEXT("Compile  >  Link  >  Load  >  Run"));
	auto Result = ProcessTraced(Code, Trace);
	Trace.Finish(Result.bSuccess ? TEXT("complete") : TEXT("failed"));
	return Result;
}

#if WITH_EDITOR
#include "ClingScriptGroup.inl"

TSharedPtr<FClingScriptArtifact> FClingInterpreterSession::GetScriptArtifact() const
{
	return State ? State->ScriptArtifact : nullptr;
}

// A module failure can surface while processing a script include. Only
// suppress text retries for unambiguous diagnostics in generated method files.
static bool ClingIsScriptBodyError(const FClingMethodSource& Source, const FString& Diagnostics)
{
	FString Name;
	if (!Source.CacheOwner.Split(TEXT("."), nullptr, &Name, ESearchCase::CaseSensitive, ESearchDir::FromEnd) ||
		Diagnostics.Contains(TEXT("must be imported")) || Diagnostics.Contains(TEXT("could not build module")) ||
		Diagnostics.Contains(TEXT("not visible")) || Diagnostics.Contains(TEXT("fatal error:")) ||
		Diagnostics.Contains(TEXT(".pcm:"))) return false;
	TArray<FString> Lines;
	Diagnostics.ParseIntoArrayLines(Lines);
	bool bBody = false;
	for (const auto& Line : Lines)
	{
		FString Prefix, Detail;
		if (!Line.Split(TEXT(": error: "), &Prefix, &Detail)) continue;
		if (!Detail.StartsWith(TEXT("no member named '")) && !Detail.StartsWith(TEXT("expected ")) &&
			!Detail.StartsWith(TEXT("extraneous ")) && !Detail.StartsWith(TEXT("unterminated "))) return false;
		bool bFound = false;
		for (const auto& Body : Source.BodyOffsets)
		{
			if (Prefix.Contains(Name + TEXT(".") + Body.Key + TEXT(".cpp:"), ESearchCase::CaseSensitive))
			{
				bFound = true;
				break;
			}
		}
		if (!bFound) return false;
		bBody = true;
	}
	return bBody;
}

#if PLATFORM_WINDOWS
// The notification file is advisory. The caller creates a fresh session
// through the normal resolver after this signal and requires a real PCM hit.
static bool ClingAwaitScriptImports(const FString& ResultFile, FClingConsoleCall* Call, FClingCompileTrace& Trace)
{
	Trace.Step(TEXT("Wait for additional Script Blueprint PCM"));
	return RunInterpreterCallOnBackground([&]()
	{
		const double Start = FPlatformTime::Seconds();
		while (!ClingNativePcm::IsStopping() && !IsEngineExitRequested() && (!Call || !Call->IsCancelled()) &&
			FPlatformTime::Seconds() - Start < 120.)
		{
			if (FPaths::FileExists(ResultFile))
			{
				FString Json;
				TSharedPtr<FJsonObject> Result;
				bool bOK = false;
				if (!FFileHelper::LoadFileToString(Json, *ResultFile) ||
					!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Json), Result) || !Result ||
					!Result->TryGetBoolField(TEXT("ok"), bOK)) return false;
				UE_LOG(LogTemp, Display, TEXT("UECling SBP additional PCM ready=%d wait_ms=%.2f"),
					bOK, (FPlatformTime::Seconds() - Start) * 1000.);
				return bOK;
			}
			FPlatformProcess::SleepNoStats(.05f);
		}
		return false;
	}, EInterpreterWait::ScriptPcm);
}
#endif

bool FClingInterpreterSession::CompileMethod(const FClingMethodSource& Source, FClingCompileTrace& Trace,
	FString& Error, FString& Messages, FClingConsoleCall* Call)
{
	// Header probes cannot exercise every template use in the real TU.
	// Only retry before loading any code into UE, never after an initializer
	// or an in-process linker might have produced side effects.
	FString Rejected, RejectedTemplate;
	TOptional<FClingMethodSource> WithoutTemplates;
#if PLATFORM_WINDOWS
	FString FirstFailure;
	bool bWaited = false;
	TSet<FString> WaitedImports;
#endif
	for (;;)
	{
		if (Call && Call->IsCancelled()) return false;
		const bool bText = !Rejected.IsEmpty();
		Trace.Step(bText ? TEXT("Retry optional headers as text") : TEXT("Prepare interpreter and Worker"));
		*this = CreateImpl(EClingInterpreterBackend::ExternalWorker, TEXT("Default"), Error, false,
			TEXT("Script Blueprint"), &Trace, WithoutTemplates ? &WithoutTemplates.GetValue() : &Source, bText);
		if (!IsValid() || (Call && Call->IsCancelled())) return false;
#if PLATFORM_WINDOWS
		if (!FirstFailure.IsEmpty() && State->OptionalPcm.IsEmpty())
		{
			Error = FirstFailure;
			return false;
		}
		if (!State->PendingPcm.IsEmpty() && WaitedImports.Num() < 2 && !WaitedImports.Contains(State->PendingPcm) &&
			(FParse::Param(FCommandLine::Get(), TEXT("UEClingWaitForScriptPCM")) || !FirstFailure.IsEmpty()))
		{
			WaitedImports.Add(State->PendingPcm);
			bWaited = true;
			if (ClingAwaitScriptImports(State->PendingPcm, Call, Trace))
			{
				State.Reset();
				continue;
			}
			if (Call && Call->IsCancelled()) return false;
		}
#endif
		auto Result = ProcessTraced(Source.Code, Trace, Call);
		if (Result.bSuccess)
		{
#if PLATFORM_WINDOWS
			// An ordinary script error fails both ways and must not disable a
			// good PCM. Only exclude this exact generation after text succeeds.
			if (bText) ClingNativePcm::PreferTextFor(Rejected);
			else if (!RejectedTemplate.IsEmpty()) ClingNativePcm::PreferTextFor(RejectedTemplate);
#endif
			Messages = MoveTemp(Result.Diagnostics);
			return true;
		}
#if PLATFORM_WINDOWS
		// Keep fast first-use textual compilation. If that isolated compiler
		// exits, wait for this exact background job and try a verified import
		// once. Never run a failed textual input a second time.
		if (!bWaited && State->bCompilerExited && State->bFailedBeforeLoad && !State->PendingPcm.IsEmpty())
		{
			bWaited = true;
			UE_LOG(LogTemp, Display, TEXT("UECling SBP waiting for pending PCM after %s"), *Result.Diagnostics);
			if (ClingAwaitScriptImports(State->PendingPcm, Call, Trace))
			{
				FirstFailure = Result.Diagnostics;
				State.Reset();
				continue;
			}
		}
		if (State->bContainerPcm && State->bFailedBeforeLoad && !WithoutTemplates &&
			!ClingIsScriptBodyError(Source, Result.Diagnostics))
		{
			UE_LOG(LogTemp, Display, TEXT("UECling SBP retry without template PCM, retaining native imports. %s"),
				*Result.Diagnostics.Left(480));
			Trace.Step(TEXT("Retry without template PCM"));
			RejectedTemplate = State->OptionalPcm;
			WithoutTemplates.Emplace(Source);
			WithoutTemplates->Edit.Reset();
			State.Reset();
			continue;
		}
		if (!FirstFailure.IsEmpty())
		{
			Error = Result.Diagnostics;
			return false;
		}
#endif
		if (bText || State->OptionalPcm.IsEmpty() || !State->bFailedBeforeLoad || ClingIsScriptBodyError(Source, Result.Diagnostics))
		{
			Error = Result.Diagnostics.IsEmpty() ? FString(TEXT("C++ compilation failed.")) : MoveTemp(Result.Diagnostics);
			return false;
		}
		UE_LOG(LogTemp, Display, TEXT("UECling retrying SBP with textual imports. %s"), *Result.Diagnostics.Left(480));
		Rejected = State->OptionalPcm;
		State.Reset();
	}
}
#endif

FClingInterpreterExecutionResult FClingInterpreterSession::ProcessTraced(const FString& Code, FClingCompileTrace& Trace,
	FClingConsoleCall* Call) const
{
	return State ? State->Process(Code, Call, Trace) : FClingInterpreterExecutionResult{false, {}, NoInterpreter};
}

FClingInterpreterExecutionResult FClingInterpreterSession::CheckSource(const FString& Code) const
{
	FClingCompileTrace Trace(TEXT("Source check"), GetId().ToString(), TEXT("Check source"));
	Trace.Step(TEXT("Check source"));
	auto Result = State ? State->CheckSource(Code) : FClingInterpreterExecutionResult{false, {}, NoInterpreter};
	Trace.Finish(Result.bSuccess ? TEXT("complete") : TEXT("failed"));
	return Result;
}

void* FClingInterpreterSession::GetArtifactExport(const TCHAR* Name) const
{
	return State ? State->GetArtifactExport(Name) : nullptr;
}

bool FClingInterpreterSession::EvaluateInteger(const FString& Expression, int64& OutValue, FString& OutError) const
{
	OutError = State ? FString() : NoInterpreter;
	return State && State->EvaluateInteger(Expression, OutValue, OutError);
}

FClingInterpreterScope FClingInterpreterSession::GetScope(const FString& Name, FString& OutError) const
{
	OutError = State ? FString() : NoInterpreter;
	FClingInterpreterScope Result;
	if (State)
	{
		Result.Owner = State->Id;
		Result.Token = State->GetScope(Name, OutError);
	}
	return Result;
}

FString FClingInterpreterSession::GetName(const FClingInterpreterScope& Scope, FString& OutError) const
{
	if (!State || !Scope.IsValid() || State->Id != Scope.Owner)
	{
		OutError = TEXT("The scope handle does not belong to this interpreter session.");
		return {};
	}
	OutError.Reset();
	return State->GetName(Scope.Token, OutError);
}

void FClingInterpreterSession::Refill() const
{
	if (State)
	{
		State->Refill();
	}
}

void FClingInterpreterSession::RefreshSemanticInfo(FClingSemanticInfoProvider& Provider) const
{
	if (State)
	{
		State->RefreshSemanticInfo(Provider);
	}
}

#if WITH_EDITOR
bool FClingInterpreterSession::ExtractFunctionSignatures(const FString& Code, TArray<FClingFunctionSignature>& Signatures) const
{
	return State && State->ExtractFunctionSignatures(Code, Signatures);
}

void FClingInterpreterSession::ExecuteEditorFunction(const FClingFunctionSignature& Signature) const
{
	if (State)
	{
		State->ExecuteEditorFunction(Signature);
	}
}
#endif
