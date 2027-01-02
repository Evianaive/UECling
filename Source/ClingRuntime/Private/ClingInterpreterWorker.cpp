#include "ClingInterpreterWorker.h"
#include "ClingScriptCompileOptions.h"

#include "Interfaces/IPluginManager.h"
#include "Misc/Paths.h"

FString FindClingCompilerWorker()
{
	const TSharedPtr<IPlugin> Plugin = IPluginManager::Get().FindPlugin(TEXT("UECling"));
	return Plugin ? FPaths::ConvertRelativePathToFull(Plugin->GetBaseDir()) /
		TEXT("Source/ThirdParty/ClingLibrary/LLVM/bin/RelWithDebInfo/UEClingScriptCompiler.exe") : FString();
}

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformMemory.h"
#include "HAL/PlatformTime.h"
#include "ClingAllocationProvider.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Misc/ScopeLock.h"
#include "Misc/ScopeTryLock.h"
#include "Serialization/JsonSerializer.h"
#include "Windows/WindowsHWrapper.h"
#include "ClingInterpreterChannelWin.h"

namespace
{
TArray<TSharedPtr<FJsonValue>> ToJsonStrings(const TArray<FString>& Strings)
{
	TArray<TSharedPtr<FJsonValue>> Values;
	Values.Reserve(Strings.Num());
	for (const FString& String : Strings)
	{
		Values.Add(MakeShared<FJsonValueString>(String));
	}
	return Values;
}

// The interactive session may reference any of these modules in a later cell,
// even when the project's only file script is a minimal UObject.
constexpr const TCHAR* EditorImports[] = {TEXT("Core"), TEXT("CoreUObject"), TEXT("Engine"), TEXT("SlateCore"),
	TEXT("Slate"), TEXT("UMG"), TEXT("ApplicationCore"), TEXT("InputCore"), TEXT("RenderCore"), TEXT("RHI"),
	TEXT("UnrealEd"), TEXT("Projects"), TEXT("DeveloperSettings"), TEXT("Json")};
}

TArray<FString> FClingInterpreterWorker::ResolveLinkLibraries(TArray<FString> Libraries)
{
	const FString ImportDirectory = FPaths::ConvertRelativePathToFull(FPaths::EngineIntermediateDir() /
		TEXT("Build/Win64/x64/UnrealEditor/Development"));
	for (const TCHAR* Module : EditorImports)
	{
		const FString Import = ImportDirectory / Module / FString::Printf(TEXT("UnrealEditor-%s.lib"), Module);
		if (FPaths::FileExists(Import) &&
			!Libraries.ContainsByPredicate([&Import](const FString& File) { return FPaths::IsSamePath(File, Import); }))
		{
			Libraries.Add(Import);
		}
	}
	return Libraries;
}

TConstArrayView<const TCHAR*> FClingInterpreterWorker::GetEditorImports()
{
	return EditorImports;
}

const TCHAR* FClingInterpreterWorker::MissingEditorModule(const TArray<FString>& Arguments, FString* OutDetail)
{
	if (OutDetail) OutDetail->Reset();
	TSet<FString> PublicModules;
	for (int32 Index = 1; Index < Arguments.Num(); ++Index)
	{
		if (Arguments[Index - 1] != TEXT("-I")) continue;
		FString Root = Arguments[Index];
		FPaths::NormalizeDirectoryName(Root);
		if (Root.EndsWith(TEXT("/Public")))
		{
			PublicModules.Add(FPaths::GetCleanFilename(FPaths::GetPath(Root)));
		}
	}
	for (const TCHAR* Module : EditorImports)
	{
		const FString Macro = TEXT("-D") + FString(Module).ToUpper() + TEXT("_API=DLLIMPORT");
		const bool bPublic = PublicModules.Contains(Module);
		const bool bMacro = Arguments.ContainsByPredicate([&Macro](const FString& Arg)
			{ return Arg.Equals(Macro, ESearchCase::CaseSensitive); });
		if (!bPublic || !bMacro)
		{
			if (OutDetail)
			{
				*OutDetail = !bPublic ? FString(Module) + TEXT("/Public") : FString();
				if (!bMacro) *OutDetail += (bPublic ? FString() : FString(TEXT(" and "))) + Macro;
			}
			return Module;
		}
	}
	return nullptr;
}

struct FClingInterpreterWorker::FProcess
{
	static FCriticalSection TemplatesMutex;
	static TMap<FName, TSharedPtr<FProcess, ESPMode::ThreadSafe>> Templates;
	static FCriticalSection LinkerMutex;
	static TUniquePtr<FProcess> Linker;

	~FProcess() { Close(); }

	bool Prepare(FString& OutError)
	{
		ChannelName = TEXT("Local\\UEClingInterpreter-") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
		if (!Channel.Create(*ChannelName))
		{
			OutError = FString::Printf(TEXT("Could not allocate the interpreter shared channel (Win32 error %u)."), ::GetLastError());
			return false;
		}
		return true;
	}

	bool Start(const FString& Worker, const TCHAR* Mode, FString& OutError)
	{
		if (!Prepare(OutError))
		{
			return false;
		}
		const FString Command = FString::Printf(TEXT("%s \"%s\""), Mode, *ChannelName);
		const FString Directory = FPaths::ConvertRelativePathToFull(FPlatformProcess::BaseDir());
		Handle = FPlatformProcess::CreateProc(*Worker, *Command, false, true, true, &Pid, 0, *Directory, nullptr);
		if (!Handle.IsValid())
		{
			OutError = TEXT("Could not start the external interpreter Worker.");
			return false;
		}
		// The Editor owns the last handle to this job. Windows tears down its
		// Workers even when Editor shutdown callbacks never get a chance to run.
		LifetimeJob.Reset(::CreateJobObjectW(nullptr, nullptr));
		JOBOBJECT_EXTENDED_LIMIT_INFORMATION Limits = {};
		Limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE |
			JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
		if (!LifetimeJob || !::SetInformationJobObject(LifetimeJob.Get(), JobObjectExtendedLimitInformation,
			&Limits, sizeof(Limits)) || !::AssignProcessToJobObject(LifetimeJob.Get(), Handle.Get()))
		{
			OutError = FString::Printf(TEXT("Could not bind the interpreter Worker to the Editor lifetime (Win32 error %u)."),
				::GetLastError());
			Close();
			return false;
		}
		return true;
	}

	FClingWorkerReply Send(const TCHAR* Operation, const TSharedRef<FJsonObject>& Request, DWORD Timeout = 180000)
	{
		FScopeLock Lock(&WireMutex);
		const bool bCheck = CheckJobs >= 2 && (FCString::Strcmp(Operation, TEXT("check_script_inputs")) == 0 ||
			(FCString::Strcmp(Operation, TEXT("process")) == 0 && Request->HasField(TEXT("script_key"))));
		if (bCheck) Request->SetBoolField(TEXT("script_parallel_checks"), true);
		FClingWorkerReply Sent = Submit(Operation, Request);
		if (!Sent.Error.IsEmpty()) return Sent;
		auto Result = Receive(Channel.WaitForReply(Handle.Get(), Timeout), bCheck ? 8 : 0, Timeout);
		int32 Paths = 0;
		if (bCheck && Result.Fields && Result.Fields->TryGetNumberField(TEXT("script_parallel_paths"), Paths))
		{
			bool bFallback = false;
			Result.Fields->TryGetBoolField(TEXT("script_check_failed"), bFallback);
			UE_LOG(LogTemp, Display, TEXT("UECling SBP checked operation=%s parallel_paths=%d fallback=%d jobs=%d"),
				Operation, Paths, bFallback, CheckJobs);
		}
		return Result;
	}

	// The caller owns the wire until Receive. A spare template is private
	// during its asynchronous create and cannot be cloned until it replies.
	FClingWorkerReply Submit(const TCHAR* Operation, const TSharedRef<FJsonObject>& Request)
	{
		if (!Handle.IsValid())
		{
			return {nullptr, TEXT("The interpreter Worker has exited. Restart the session to restore its state.")};
		}
		Request->SetStringField(TEXT("operation"), Operation);
		FString Message;
		auto Writer = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Message);
		if (!FJsonSerializer::Serialize(Request, Writer))
		{
			return {nullptr, TEXT("Could not serialize the interpreter request.")};
		}
		const FTCHARToUTF8 Utf8(*Message);
		if (Utf8.Length() > UEClingIPC::MaxMessageBytes)
		{
			return {nullptr, TEXT("The interpreter request exceeded the 16 MiB shared channel capacity.")};
		}
		Sequence = Sequence == MAX_int32 ? 1 : Sequence + 1;
		if (!Channel.WriteRequest(Utf8.Get(), Utf8.Length(), Sequence))
		{
			Close();
			return {nullptr, TEXT("Could not write the interpreter request into the shared channel.")};
		}

		return {};
	}

	// Only the existing non-cloned link process may start verification
	// threads. A busy or missing linker must never block or disable a build.
	std::string CheckInputs(const std::string& Paths)
	{
		FScopeTryLock Try(&LinkerMutex);
		if (!Try.IsLocked() || !Linker || !Linker->IsRunning()) return "{}";
		auto Request = MakeShared<FJsonObject>();
		const FUTF8ToTCHAR Text(Paths.data(), static_cast<int32>(Paths.size()));
		Request->SetStringField(TEXT("paths"), FString(Text.Length(), Text.Get()));
		Request->SetNumberField(TEXT("jobs"), CheckJobs);
		auto Result = Linker->Send(TEXT("check_script_paths"), Request, 5000);
		FString Message;
		auto Writer = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Message);
		if (!Result.bSuccess || !Result.Fields || !FJsonSerializer::Serialize(Result.Fields.ToSharedRef(), Writer))
			return "{}";
		const FTCHARToUTF8 Utf8(*Message);
		return std::string(Utf8.Get(), Utf8.Length());
	}

	FClingWorkerReply Receive(DWORD Signal, int32 RemainingBatches = 0, DWORD Timeout = 0)
	{
		if (Signal == WAIT_OBJECT_0)
		{
			int32 Code = 0;
			FPlatformProcess::GetProcReturnCode(Handle, &Code);
			Close();
			FClingWorkerReply Exited;
			Exited.Error = FString::Printf(TEXT("The external interpreter exited (code %d)."), Code);
			Exited.bExited = true;
			return Exited;
		}
		if (Signal != WAIT_OBJECT_0 + 1)
		{
			Close();
			return {nullptr, Signal == WAIT_TIMEOUT ? TEXT("The external interpreter timed out.") :
				TEXT("Waiting for the external interpreter failed.")};
		}

		std::string Bytes;
		LONG ReplySequence = 0;
		FClingWorkerReply Reply;
		if (Channel.ReadReply(Bytes, ReplySequence) && ReplySequence == Sequence)
		{
			// Query frames are arrays. Ordinary replies are always objects.
			// Keep the original request sequence for all intermediate traffic.
			if (RemainingBatches > 0 && !Bytes.empty() && Bytes.front() == '[')
			{
				const auto Checked = CheckInputs(Bytes);
				if (!Channel.WriteRequest(Checked.data(), Checked.size(), Sequence))
				{
					Close();
					return {nullptr, TEXT("Cannot return the script input check to the compiler.")};
				}
				return Receive(Channel.WaitForReply(Handle.Get(), Timeout), RemainingBatches - 1, Timeout);
			}
			const auto Split = Bytes.find('\0');
			const auto JsonSize = Split == std::string::npos ? Bytes.size() : Split;
			const FUTF8ToTCHAR Text(Bytes.data(), static_cast<int32>(JsonSize));
			if (FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(FString(Text.Length(), Text.Get())), Reply.Fields) &&
				Reply.Fields && Reply.Fields->TryGetBoolField(TEXT("ok"), Reply.bSuccess))
			{
				Reply.Fields->TryGetStringField(TEXT("diagnostics"), Reply.Error);
				if (Split != std::string::npos || Reply.Fields->HasField(TEXT("object_bytes")))
				{
					int32 Length = 0;
					if (Split == std::string::npos || !Reply.bSuccess ||
						!Reply.Fields->TryGetNumberField(TEXT("object_bytes"), Length) || Length <= 0 ||
						static_cast<size_t>(Length) != Bytes.size() - Split - 1)
					{
						Close();
						return {nullptr, TEXT("The Notebook COFF reply has an invalid size.")};
					}
					Reply.Object.Append(reinterpret_cast<const uint8*>(Bytes.data() + Split + 1), Length);
				}
				return Reply;
			}
		}
		Close();
		return {nullptr, TEXT("The external interpreter sent an invalid reply.")};
	}

	// Called under TemplatesMutex. Keep the ordinary compiler available for
	// Notebook, unrelated assets, first use and all unverified deltas.
	bool ReadyForEdit()
	{
		FScopeLock Lock(&WireMutex);
		if (!Handle.IsValid()) return false;
		if (bWaitingForModules)
		{
			const DWORD Signal = Channel.WaitForReply(Handle.Get(), 0);
			if (Signal == WAIT_TIMEOUT)
			{
				if (FPlatformTime::Seconds() - QueuedAt > 90.0)
				{
					// Do not wait on a speculative process in the foreground.
					Channel.RequestStop();
					bWaitingForModules = false;
					UE_LOG(LogTemp, Display, TEXT("UECling SBP module prefetch timed out asset=%s"), *Owner);
				}
				return false;
			}
			bWaitingForModules = false;
			const FClingWorkerReply Reply = Receive(Signal);
			int32 Count = 0;
			bModulesReady = Reply.bSuccess && Reply.Fields &&
				Reply.Fields->TryGetNumberField(TEXT("script_warm_ready"), Count) && Count > 0;
			bool bSkipped = false;
			if (bModulesReady && Reply.Fields->TryGetBoolField(TEXT("script_template_skipped"), bSkipped) && bSkipped)
				UE_LOG(LogTemp, Display, TEXT("UECling SBP template prefetch skipped, using modules only asset=%s"), *Owner);
			UE_LOG(LogTemp, Display, TEXT("UECling SBP module prefetch PID %u ready=%d asset=%s %s"),
				Pid, Count, *Owner, *Reply.Error);
		}
		return bModulesReady && FPlatformProcess::IsProcRunning(Handle);
	}

	using FEditParents = TArray<TSharedPtr<FProcess, ESPMode::ThreadSafe>>;

	// Most recently edited first. Drop references outside TemplatesMutex:
	// an in-flight clone may still own a retired parent.
	int32 LimitEdits(FEditParents& Retired, const FString& Preferred)
	{
		const auto Memory = FPlatformMemory::GetStats();
		const int32 Limit = FClingScriptCompileOptions::EditParentLimit(Memory.AvailablePhysical, Memory.AvailableVirtual);
		const int32 Index = EditTemplates.IndexOfByPredicate([&](const auto& Parent)
		{
			return Parent->Owner == Preferred;
		});
		if (Index > 0)
		{
			// Promote before shrinking and preserve the relative order of
			// the other parents so that pressure evicts the oldest first.
			auto Recent = MoveTemp(EditTemplates[Index]);
			EditTemplates.RemoveAt(Index, 1, EAllowShrinking::No);
			EditTemplates.Insert(MoveTemp(Recent), 0);
		}
		while (EditTemplates.Num() > Limit)
			Retired.Add(EditTemplates.Pop(EAllowShrinking::No));
		return Limit;
	}

	void LearnModules(const TSharedPtr<FJsonObject>& Plan, bool bDelta)
	{
		FString Context;
		if (!Plan || !Plan->TryGetStringField(TEXT("context"), Context) || Context.Len() != 64) return;
		FEditParents Retired;
		FScopeLock Lock(&TemplatesMutex);
		const auto Primary = SourceTemplate.Pin();
		if (!Primary || !Primary->InitArguments || !Primary->IsRunning()) return;
		auto& Parents = Primary->EditTemplates;
		const int32 Limit = Primary->LimitEdits(Retired, Owner);
		if (!Limit)
		{
			UE_LOG(LogTemp, Display, TEXT("UECling SBP module prefetch skipped reason=memory asset=%s"), *Owner);
			return;
		}
		const auto Spare = !Parents.IsEmpty() && Parents[0]->Owner == Owner ? Parents[0] : nullptr;
		// Do not keep a parent for every script that was only opened once.
		// Beyond two slots, admit only scripts with a verified follow-up edit.
		if (!Spare && !bDelta && Parents.Num() >= FMath::Min(2, Limit)) return;
		if (!Spare && Parents.Num() >= Limit)
		{
			if (Parents.Last()->bWaitingForModules) Parents.Last()->ReadyForEdit();
			if (Parents.Last()->bWaitingForModules) return;
		}
		if (Spare)
		{
			if (Spare->bWaitingForModules)
			{
				Spare->ReadyForEdit();
				if (Spare->bWaitingForModules) return;
			}
			// A header can change without changing the class context. Only
			// the child that actually checked this parent may replace it.
			if (Spare->EditContext == Context)
			{
				if (Spare->bModulesReady && Spare->IsRunning())
				{
					if (!bStaleParent || Spare != ParentTemplate) return;
					// A partial input proof may never cover the full prefix.
					// Retry once immediately, then let regular edits proceed
					// without repeatedly launching the same incompatible plan.
					if (FPlatformTime::Seconds() < Spare->RecheckAfter) return;
				}
				else if (FPlatformTime::Seconds() - Spare->QueuedAt < 60.0) return;
			}
		}
		const auto Candidate = MakeShared<FProcess, ESPMode::ThreadSafe>();
		Candidate->QueuedAt = FPlatformTime::Seconds();
		if (Spare && Spare->EditContext == Context)
			Candidate->RecheckAfter = Candidate->QueuedAt + 60.0;
		Candidate->Owner = Owner;
		Candidate->EditContext = Context;
		const auto Init = MakeShared<FJsonObject>();
		Init->Values = Primary->InitArguments->Values;
		Init->SetObjectField(TEXT("script_warm_plan"), Plan);
		FString Error;
		if (Candidate->Start(Primary->Identity[0], TEXT("--notebook-interpreter-template"), Error))
		{
			Error = Candidate->Submit(TEXT("create"), Init).Error;
			Candidate->bWaitingForModules = Error.IsEmpty();
		}
		// Remember failed attempts too, so one unsupported input cannot
		// cause an unbounded sequence of Worker launches.
		if (Spare)
		{
			Retired.Add(MoveTemp(Parents[0]));
			Parents.RemoveAt(0, 1, EAllowShrinking::No);
		}
		else if (Parents.Num() == Limit) Retired.Add(Parents.Pop(EAllowShrinking::No));
		Parents.Insert(Candidate, 0);
		UE_LOG(LogTemp, Display, TEXT("UECling SBP module prefetch PID %u queued=%d asset=%s slots=%d/%d %s"),
			Candidate->Pid, Candidate->bWaitingForModules, *Owner, Parents.Num(), Limit, *Error);
	}

	bool IsRunning()
	{
		FScopeLock Lock(&WireMutex);
		return Handle.IsValid() && FPlatformProcess::IsProcRunning(Handle);
	}

	void Close()
	{
		if (Handle.IsValid())
		{
			Channel.RequestStop();
			if (::WaitForSingleObject(Handle.Get(), 1000) == WAIT_TIMEOUT)
			{
				FPlatformProcess::TerminateProc(Handle);
			}
			FPlatformProcess::CloseProc(Handle);
			Handle.Reset();
		}
		LifetimeJob.Reset();
		Channel.Reset();
	}

	FProcHandle Handle;
	UEClingIPC::FHandle LifetimeJob;
	UEClingIPC::FChannel Channel;
	FString ChannelName;
	TArray<FString> Identity;
	TSharedPtr<FProcess, ESPMode::ThreadSafe> ParentTemplate;
	TSharedPtr<FJsonObject> InitArguments;
	FEditParents EditTemplates;
	TWeakPtr<FProcess, ESPMode::ThreadSafe> SourceTemplate;
	FString Owner, EditContext;
	double QueuedAt = 0;
	double RecheckAfter = 0;
	bool bScriptEditProtocol = false;
	bool bStaleParent = false;
	bool bWaitingForModules = false;
	bool bModulesReady = false;
	FCriticalSection WireMutex;
	uint32 Pid = 0;
	LONG Sequence = 0;
	int32 CheckJobs = 0;
};

FCriticalSection FClingInterpreterWorker::FProcess::TemplatesMutex;
TMap<FName, TSharedPtr<FClingInterpreterWorker::FProcess, ESPMode::ThreadSafe>> FClingInterpreterWorker::FProcess::Templates;
FCriticalSection FClingInterpreterWorker::FProcess::LinkerMutex;
TUniquePtr<FClingInterpreterWorker::FProcess> FClingInterpreterWorker::FProcess::Linker;

FClingInterpreterWorker::FClingInterpreterWorker() = default;
FClingInterpreterWorker::~FClingInterpreterWorker() = default;

void FClingInterpreterWorker::InvalidateTemplates(FName Profile)
{
	FScopeLock Lock(&FProcess::TemplatesMutex);
	if (Profile.IsNone())
	{
		FProcess::Templates.Reset();
		FScopeLock LinkerLock(&FProcess::LinkerMutex);
		FProcess::Linker.Reset();
	}
	else
	{
		FProcess::Templates.Remove(Profile);
	}
}

FClingWorkerReply FClingInterpreterWorker::Link(const TSharedRef<FJsonObject>& Request, FJsonObject& Timing)
{
	TArray<FString> Arguments;
	if (!Request->TryGetStringArrayField(TEXT("arguments"), Arguments) || Arguments.IsEmpty())
	{
		return {nullptr, TEXT("Missing Notebook link arguments.")};
	}
	if (!AllocationLibrary.IsEmpty())
	{
		// The Worker appends CRT archives ahead of normal engine imports.
		// Supply the allocator before any archive can resolve operator new.
		ClingAllocation::Prepend(Arguments, AllocationLibrary, 1);
		Request->SetArrayField(TEXT("arguments"), ToJsonStrings(Arguments));
	}
	int32 Libraries = 0;
	for (const FString& Argument : Arguments)
	{
		if (Argument.EndsWith(TEXT(".lib")) && !Argument.StartsWith(TEXT("/implib:"))) ++Libraries;
	}
	Timing.SetNumberField(TEXT("library_count"), Libraries);
	// The shipped link worker can time lldMain without enabling any Clang
	// tracing. Never send the diagnostic object back as part of the request.
	Request->SetBoolField(TEXT("measure_phases"), true);
	const double Wait = FPlatformTime::Seconds();
	FScopeLock Lock(&FProcess::LinkerMutex);
	Timing.SetNumberField(TEXT("lock_ms"), (FPlatformTime::Seconds() - Wait) * 1000.);
	const bool bLaunch = !FProcess::Linker || !FProcess::Linker->IsRunning();
	Timing.SetBoolField(TEXT("launched"), bLaunch);
	if (bLaunch)
	{
		const double Start = FPlatformTime::Seconds();
		FString Error;
		FProcess::Linker = MakeUnique<FProcess>();
		const bool bStarted = FProcess::Linker->Start(FindClingCompilerWorker(), TEXT("--notebook-artifact-linker"), Error);
		Timing.SetNumberField(TEXT("launch_ms"), (FPlatformTime::Seconds() - Start) * 1000.);
		if (!bStarted)
		{
			FProcess::Linker.Reset();
			return {nullptr, MoveTemp(Error)};
		}
	}
	Timing.SetNumberField(TEXT("pid"), FProcess::Linker->Pid);
	const double Start = FPlatformTime::Seconds();
	auto Reply = FProcess::Linker->Send(TEXT("link"), Request);
	Timing.SetNumberField(TEXT("send_ms"), (FPlatformTime::Seconds() - Start) * 1000.);
	return Reply;
}

bool FClingInterpreterWorker::Open(FName Profile, const FString& PCH, const TArray<FString>& Arguments,
	const FString& OutputDirectory, FString& OutError, const TArray<FString>& Imports, const FString& EnvironmentId, bool bMemoryLink,
	const TCHAR* Consumer, const FString& ScriptOwner)
{
	bScriptEdits = false;
	const auto& Options = FClingScriptCompileOptions::Get();
	const FString Worker = FindClingCompilerWorker();
	if (!FPaths::FileExists(Worker))
	{
		OutError = FString::Printf(TEXT("The external interpreter Worker is missing: %s"), *Worker);
		return false;
	}
	if (!ClingAllocation::Resolve(AllocationLibrary, OutError, bMemoryLink))
	{
		return false;
	}
	const auto Init = MakeShared<FJsonObject>();
	Init->SetArrayField(TEXT("arguments"), ToJsonStrings(Arguments));
	// PCM parents can be shared by Notebook and SBP. Only the SBP clone
	// continues recording after attach, regardless of who warmed the parent.
	Init->SetBoolField(TEXT("record_script_inputs"), !EnvironmentId.IsEmpty() && PCH.IsEmpty() &&
		!FParse::Param(FCommandLine::Get(), TEXT("UEClingNoScriptDLLCache")));
	Init->SetNumberField(TEXT("controller_pid"), FPlatformProcess::GetCurrentProcessId());
	const auto Attach = MakeShared<FJsonObject>();
	Attach->SetStringField(TEXT("directory"), OutputDirectory);
	Attach->SetBoolField(TEXT("memory_link"), bMemoryLink);
	Attach->SetBoolField(TEXT("script_blueprint"), FCString::Strcmp(Consumer, TEXT("Script Blueprint")) == 0);
	Attach->SetArrayField(TEXT("libraries"), ToJsonStrings(ResolveLinkLibraries(Imports)));
	TArray<FString> Identity{Worker, LexToString(IFileManager::Get().GetTimeStamp(*Worker).GetTicks()), PCH, EnvironmentId};
	if (!PCH.IsEmpty())
	{
		Identity.Add(LexToString(IFileManager::Get().GetTimeStamp(*PCH).GetTicks()));
		Identity.Add(LexToString(IFileManager::Get().FileSize(*PCH)));
	}
	Identity.Append(Arguments);
	FString CloneError;
	TSharedPtr<FProcess, ESPMode::ThreadSafe> Template, Primary;
	FProcess::FEditParents Retired;
	{
		FScopeLock Lock(&FProcess::TemplatesMutex);
		auto& Found = FProcess::Templates.FindOrAdd(Profile);
		if (!Found || Found->Identity != Identity || !Found->IsRunning())
		{
			const double WarmStart = FPlatformTime::Seconds();
			Found.Reset();
			const auto NewTemplate = MakeShared<FProcess, ESPMode::ThreadSafe>();
			if (NewTemplate->Start(Worker, TEXT("--notebook-interpreter-template"), CloneError))
			{
				auto Reply = NewTemplate->Send(TEXT("create"), Init);
				if (Reply.bSuccess)
				{
					NewTemplate->Identity = MoveTemp(Identity);
					int32 Revision = 0;
					NewTemplate->bScriptEditProtocol = Reply.Fields &&
						Reply.Fields->TryGetNumberField(TEXT("script_edit_revision"), Revision) &&
						Revision == UEClingIPC::ScriptEditRevision;
					if (Init->GetBoolField(TEXT("record_script_inputs")) && !NewTemplate->bScriptEditProtocol)
					{
						UE_LOG(LogTemp, Display, TEXT("UECling SBP edit extensions unavailable Worker revision=%d. Using normal method compilation and serial checks."), Revision);
					}
					if (Options.bPreloadModules && NewTemplate->bScriptEditProtocol && Init->GetBoolField(TEXT("record_script_inputs")))
					{
						NewTemplate->InitArguments = Init;
					}
					Found = NewTemplate;
					UE_LOG(LogTemp, Display, TEXT("%s compiler template profile=%s PID %u warm_ms=%.3f inputs=%s"),
						Consumer, *Profile.ToString(), Found->Pid, (FPlatformTime::Seconds() - WarmStart) * 1000.0,
						!EnvironmentId.IsEmpty() ? TEXT("PCM") : !PCH.IsEmpty() ? TEXT("PCH") : TEXT("text"));
				}
				else
				{
					CloneError = MoveTemp(Reply.Error);
				}
			}
		}
		Template = Found;
		if (Found && !bMemoryLink && Attach->GetBoolField(TEXT("script_blueprint")))
			bScriptEdits = Found->bScriptEditProtocol;
		if (Found && Found->InitArguments && !bMemoryLink && !ScriptOwner.IsEmpty() &&
			Attach->GetBoolField(TEXT("script_blueprint")))
		{
			Primary = Found;
			auto& Parents = Found->EditTemplates;
			if (!Parents.IsEmpty()) Found->LimitEdits(Retired, ScriptOwner);
			if (!Parents.IsEmpty() && Parents[0]->Owner == ScriptOwner && Parents[0]->ReadyForEdit())
			{
				Template = Parents[0];
			}
		}
	}
	if (Template)
	{
		const double CloneStart = FPlatformTime::Seconds();
		Process = MakeUnique<FProcess>();
		if (bScriptEdits && Init->GetBoolField(TEXT("record_script_inputs")))
			Process->CheckJobs = Options.CheckJobs;
		if (Process->Prepare(CloneError))
		{
			const auto Clone = MakeShared<FJsonObject>();
			Clone->SetStringField(TEXT("channel"), Process->ChannelName);
			const auto Spawned = Template->Send(TEXT("clone"), Clone, 15000);
			FString HandleString;
			uint64 RawHandle = 0;
			if (Spawned.bSuccess && Spawned.Fields->TryGetStringField(TEXT("process_handle"), HandleString) &&
				LexTryParseString(RawHandle, *HandleString) && RawHandle != 0 &&
				Spawned.Fields->TryGetNumberField(TEXT("pid"), Process->Pid))
			{
				const HANDLE Handle = reinterpret_cast<HANDLE>(static_cast<UPTRINT>(RawHandle));
				if (::GetProcessId(Handle) == Process->Pid && Process->Pid != 0 &&
					Process->Pid != Template->Pid && Process->Pid != FPlatformProcess::GetCurrentProcessId())
				{
					Process->Handle = FProcHandle(Handle);
					Process->ParentTemplate = Template;
					if (Primary)
					{
						Process->SourceTemplate = Primary;
						Process->Owner = ScriptOwner;
					}
					const auto ChildReady = Process->Send(TEXT("attach"), Attach, 5000);
					if (ChildReady.bSuccess)
					{
						UE_LOG(LogTemp, Display, TEXT("%s compiler transport=shared-memory mode=clone parent=%u Worker PID %u clone_ms=%.3f"),
							Consumer, Template->Pid, Process->Pid, (FPlatformTime::Seconds() - CloneStart) * 1000.0);
						return true;
					}
					CloneError = ChildReady.Error;
				}
			}
			if (CloneError.IsEmpty())
			{
				CloneError = Spawned.Error.IsEmpty() ? TEXT("Invalid clone process response.") : Spawned.Error;
			}
		}
	}
	UE_LOG(LogTemp, Display, TEXT("%s compiler starting an independent Worker after clone unavailable: %s"), Consumer, *CloneError);
	bScriptEdits = false;
	Process = MakeUnique<FProcess>();
	if (!Process->Start(Worker, TEXT("--notebook-shared-interpreter"), OutError))
	{
		return false;
	}
	FClingWorkerReply Reply = Process->Send(TEXT("create"), Init);
	if (Reply.bSuccess)
	{
		Reply = Process->Send(TEXT("attach"), Attach);
	}
	OutError = MoveTemp(Reply.Error);
	if (Reply.bSuccess)
	{
		UE_LOG(LogTemp, Display, TEXT("%s compiler transport=shared-memory mode=fresh Worker PID %u"), Consumer, Process->Pid);
	}
	return Reply.bSuccess;
}

FClingWorkerReply FClingInterpreterWorker::Send(const TCHAR* Operation, const TSharedRef<FJsonObject>& Request)
{
	FScopeLock Lock(&Mutex);
	if (!Process) return {nullptr, TEXT("The interpreter Worker is unavailable.")};
	auto Reply = Process->Send(Operation, Request);
	if (Reply.bSuccess && Reply.Fields && !Process->Owner.IsEmpty() && FCString::Strcmp(Operation, TEXT("check_script_inputs")) == 0)
	{
		bool bVerified = true;
		if (Reply.Fields->TryGetBoolField(TEXT("script_warm_verified"), bVerified))
			Process->bStaleParent = !bVerified;
	}
	if (!Process->Owner.IsEmpty() && Reply.bSuccess && Reply.Fields && Request->HasField(TEXT("script_context")))
	{
		const TSharedPtr<FJsonObject>* Plan = nullptr;
		if (Reply.Fields->TryGetObjectField(TEXT("script_warm_plan"), Plan))
		{
			Process->LearnModules(*Plan, Request->GetBoolField(TEXT("script_delta")));
		}
		int32 Methods = 0, Ranges = 0;
		bool bFallback = false;
		if (Reply.Fields->TryGetNumberField(TEXT("script_template_hits"), Methods))
		{
			Reply.Fields->TryGetNumberField(TEXT("script_range_hits"), Ranges);
			UE_LOG(LogTemp, Display, TEXT("UECling SBP prewarmed definitions=%d ranges=%d asset=%s"),
				Methods, Ranges, *Process->Owner);
		}
		else if (Reply.Fields->TryGetBoolField(TEXT("script_template_fallback"), bFallback) && bFallback)
		{
			UE_LOG(LogTemp, Display, TEXT("UECling SBP initialization changed, using unsplit input asset=%s"), *Process->Owner);
		}
		int32 Hits = 0, ViaDependency = 0;
		Reply.Fields->TryGetNumberField(TEXT("script_warm_hits"), Hits);
		Reply.Fields->TryGetNumberField(TEXT("script_warm_via_dependency"), ViaDependency);
		UE_LOG(LogTemp, Display, TEXT("UECling SBP module prefetch hits=%d via_dependency=%d mode=%s asset=%s"),
			Hits, ViaDependency, Hits ? TEXT("prefetched") :
				(Request->GetBoolField(TEXT("script_delta")) ? TEXT("regular-edit") : TEXT("full")), *Process->Owner);
	}
	return Reply;
}
#endif
