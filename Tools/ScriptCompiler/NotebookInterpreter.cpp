#include "CppInterOp/CppInterOp.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <iostream>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>
#include <windows.h>
#include "ClingInterpreterChannelWin.h"
#include "NotebookArtifactCompiler.h"
#include <type_traits>
#if defined(_M_X64) || defined(__x86_64__)
#include "NotebookProcessClone.h"
#endif

namespace
{
using llvm::json::Array;
using llvm::json::Object;

using File = std::unique_ptr<FILE, decltype(&std::fclose)>;

File OpenProtocolOutput()
{
    const int ReplyFd = _dup(_fileno(stdout));
    if (ReplyFd < 0)
        return {nullptr, std::fclose};
    File Reply(_fdopen(ReplyFd, "wb"), std::fclose);
    if (!Reply)
    {
        _close(ReplyFd);
        return Reply;
    }
    const int QuietFd = _open("NUL", _O_WRONLY);
    if (QuietFd < 0)
        return {nullptr, std::fclose};
    // User code and Clang diagnostics must stay out of the response pipe.
    const bool Redirected = _dup2(QuietFd, _fileno(stdout)) == 0 &&
        _dup2(QuietFd, _fileno(stderr)) == 0;
    _close(QuietFd);
    return Redirected ? std::move(Reply) : File(nullptr, std::fclose);
}

Object Failure(llvm::StringRef Error)
{
    return Object{{"ok", false}, {"diagnostics", Error.str()}};
}

void RedirectInterpreterStreams()
{
    FILE* Unused = nullptr;
    freopen_s(&Unused, "NUL", "w", stdout);
    freopen_s(&Unused, "NUL", "w", stderr);
}

class Session
{
public:
    ~Session() { Interpreter.DeleteInterpreter(); }

    Object Run(const Object& Request)
    {
        const auto Command = Request.getString("operation");
        if (!Command)
            return Failure("Missing interpreter operation.");
        if (*Command == "create")
            return Create(Request.getArray("arguments"));
        if (*Command == "attach")
            return Interpreter.IsValid() ? Identity() : Failure("The interpreter was not initialized.");
        if (!Interpreter.IsValid())
            return Failure("Create the interpreter before submitting commands.");

        if (*Command == "process" || *Command == "evaluate_integer")
        {
            const auto Code = Request.getString("code");
            return Code ? Execute(*Code, *Command == "evaluate_integer") : Failure("Missing source text.");
        }
        if (*Command == "get_scope")
        {
            const auto Name = Request.getString("name");
            if (!Name)
                return Failure("Missing scope name.");
            const auto Scope = Interpreter.GetScope(Name->str().c_str());
            if (!Scope)
                return Object{{"ok", true}, {"scope", 0}};
            auto Found = ScopeIds.find(Scope);
            if (Found == ScopeIds.end())
            {
                if (Scopes.size() >= (std::numeric_limits<int32_t>::max)())
                    return Failure("Too many scope handles.");
                Scopes.push_back(Scope);
                Found = ScopeIds.emplace(Scope, static_cast<int32_t>(Scopes.size())).first;
            }
            return Object{{"ok", true}, {"scope", Found->second}};
        }
        if (*Command == "get_name")
        {
            const auto Scope = Request.getInteger("scope");
            if (!Scope || *Scope < 1 || static_cast<uint64_t>(*Scope) > Scopes.size())
                return Failure("Invalid scope handle for this interpreter.");
            std::string Name;
            Interpreter.GetName(Scopes[static_cast<size_t>(*Scope - 1)], [&Name](const char* Text) { Name = Text; });
            return Object{{"ok", true}, {"name", std::move(Name)}};
        }
        return Failure("Unknown interpreter operation.");
    }

private:
    Object Identity() const
    {
        return Object{{"ok", true}, {"pid", static_cast<int64_t>(GetCurrentProcessId())}};
    }

    Object Create(const Array* Arguments)
    {
        if (Interpreter.IsValid() || !Arguments)
            return Failure("An interpreter already exists or its arguments are missing.");
        std::vector<std::string> Values;
        for (const auto& Argument : *Arguments)
        {
            const auto Text = Argument.getAsString();
            if (!Text || Text->contains('\0'))
                return Failure("Invalid interpreter argument.");
            Values.push_back(Text->str());
        }
        std::vector<const char*> Argv;
        for (const auto& Value : Values)
            Argv.push_back(Value.c_str());
        if (!Interpreter.CreateInterpreter(Argv.data(), static_cast<int>(Argv.size())) || !Interpreter.IsValid())
            return Failure("The external interpreter could not initialize its Clang session.");
        return Identity();
    }

    Object Execute(llvm::StringRef Code, bool Evaluate)
    {
        if (Code.contains('\0'))
            return Failure("Interpreter source contains a null character.");
        const std::string Input = Evaluate ? "static_cast<long long>((" + Code.str() + "))" : Code.str();
        Interpreter.BeginStdStreamCapture(CppImpl::CaptureStreamKind::kStdOut);
        Interpreter.BeginStdStreamCapture(CppImpl::CaptureStreamKind::kStdErr);
        bool HadError = false;
        intptr_t Value = 0;
        if (Evaluate)
            Value = Interpreter.Evaluate(Input.c_str(), &HadError);
        else
            HadError = Interpreter.Process(Input.c_str()) != 0;
        std::fflush(stdout);
        std::fflush(stderr);
        std::string Output, Diagnostics;
        Interpreter.EndStdStreamCapture([&Diagnostics](const char* Text) { Diagnostics = Text; });
        Interpreter.EndStdStreamCapture([&Output](const char* Text) { Output = Text; });
        Object Reply{{"ok", !HadError}, {"output", std::move(Output)}, {"diagnostics", std::move(Diagnostics)}};
        if (Evaluate && !HadError)
            Reply["value"] = std::to_string(Value);
        return Reply;
    }

    CppImpl::CppInterpWrapper Interpreter;
    std::vector<CppImpl::TCppScope_t> Scopes;
    std::unordered_map<CppImpl::TCppScope_t, int32_t> ScopeIds;
};

template <typename Compiler>
Object Dispatch(Compiler& Interpreter, llvm::StringRef Text)
{
    auto Request = llvm::json::parse(Text);
    if (!Request)
    {
        llvm::consumeError(Request.takeError());
        return Failure("Malformed interpreter request.");
    }
    if (const auto* Command = Request->getAsObject())
        return Interpreter.Run(*Command);
    return Failure("Interpreter requests must be JSON objects.");
}

std::string EncodeReply(Object Reply)
{
    std::string Bytes;
    llvm::raw_string_ostream Stream(Bytes);
    Stream << llvm::json::Value(std::move(Reply));
    Stream.flush();
    return Bytes;
}

template <typename Service>
int ServeSharedSession(Service& Interpreter, UEClingIPC::FChannel& Channel)
{
    std::string Request;
    for (DWORD Signal; (Signal = Channel.WaitForRequest()) != WAIT_OBJECT_0;)
    {
        LONG Sequence = 0;
        if (Signal != WAIT_OBJECT_0 + 1 || !Channel.ReadRequest(Request, Sequence))
            return 2;
        if constexpr (std::is_same_v<Service, NotebookArtifactCompiler>)
            Interpreter.BindChannel(Channel, Sequence);
        std::string Reply = EncodeReply(Dispatch(Interpreter, Request));
        // A single publication covers both JSON metadata and optional COFF.
        if constexpr (std::is_same_v<Service, NotebookArtifactCompiler>)
            Interpreter.AppendObject(Reply);
        if (Reply.size() > UEClingIPC::MaxMessageBytes)
            Reply = EncodeReply(Object{{"ok", false}, {"replay_required", true},
                {"diagnostics", "The reply exceeded 16 MiB. Restart the Notebook using the normal DLL linker."}});
        if (!Channel.WriteReply(Reply.data(), Reply.size(), Sequence))
            return 2;
    }
    return 0;
}

#if defined(_M_X64) || defined(__x86_64__)
class TemplateSession
{
public:
    bool Open()
    {
        Job.Reset(CreateJobObjectW(nullptr, nullptr));
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION Limits{};
        Limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
        const HMODULE Native = GetModuleHandleW(L"ntdll.dll");
        Clone = reinterpret_cast<UEClingClone::CloneUserProcess>(GetProcAddress(Native, "RtlCloneUserProcess"));
        Terminate = reinterpret_cast<UEClingClone::TerminateSelf>(GetProcAddress(Native, "NtTerminateProcess"));
        return Job && Clone && Terminate && SetInformationJobObject(Job.Get(), JobObjectExtendedLimitInformation,
            &Limits, sizeof(Limits));
    }

    Object Run(const Object& Command)
    {
        const auto Operation = Command.getString("operation");
        if (Operation == "create")
        {
            if (Controller)
                return Failure("The interpreter template was already initialized.");
            const auto ControllerPid = Command.getInteger("controller_pid");
            if (!ControllerPid || *ControllerPid <= 0 || *ControllerPid > (std::numeric_limits<DWORD>::max)())
                return Failure("Missing interpreter controller process.");
            UEClingIPC::FHandle Peer(OpenProcess(PROCESS_DUP_HANDLE | SYNCHRONIZE, FALSE, static_cast<DWORD>(*ControllerPid)));
            if (!Peer)
                return Failure("Could not open the interpreter controller process.");
            Object Reply = Interpreter.Run(Command);
            if (Reply.getBoolean("ok").value_or(false))
                Controller.Reset(Peer.Release());
            return Reply;
        }
        if (Operation == "clone" && Controller)
        {
            const auto Connection = Command.getString("channel");
            if (Connection && Connection->starts_with("Local\\UEClingInterpreter-") && Connection->size() < 128)
                return Spawn(std::wstring(Connection->begin(), Connection->end()));
            return Failure("Invalid child interpreter channel.");
        }
        return Failure("The interpreter template accepts initialization and clone requests.");
    }

private:
    Object Spawn(const std::wstring& Name)
    {
        using namespace UEClingClone;
        UEClingIPC::FChannel SessionChannel;
        if (!SessionChannel.Open(Name.c_str()))
            return Failure("The template could not prepare the child interpreter's shared channel.");
        NativeCloneInfo Info{};
        Info.Length = sizeof(Info);
        const LONG Status = Clone(CreateSuspended, nullptr, nullptr, nullptr, &Info);
        if (Status == StatusProcessCloned)
        {
            const int Code = SessionChannel.TakeCloneSignals() ? ServeSharedSession(Interpreter, SessionChannel) : 2;
            Terminate(GetCurrentProcess(), Code);
            __fastfail(FAST_FAIL_FATAL_APP_EXIT);
        }
        if (Status != 0)
            return Failure("Windows could not clone the interpreter template.");

        const UEClingIPC::FHandle Child(Info.Process), Thread(Info.Thread);
        const DWORD ChildPid = Child ? GetProcessId(Child.Get()) : 0;
        if (!ChildPid || ChildPid == GetCurrentProcessId() || ChildPid != reinterpret_cast<ULONG_PTR>(Info.ProcessId))
            return Failure("Windows returned an invalid interpreter clone process.");
        if (!Thread || GetProcessIdOfThread(Thread.Get()) != ChildPid ||
            !AssignProcessToJobObject(Job.Get(), Child.Get()) || !SessionChannel.ProvideCloneSignals(Child.Get()) ||
            ResumeThread(Thread.Get()) != 1)
        {
            TerminateProcess(Child.Get(), 2);
            return Failure("The interpreter clone could not be scheduled in its Worker job.");
        }

        HANDLE PublishedProcess = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), Child.Get(), Controller.Get(), &PublishedProcess,
            SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE, FALSE, 0))
        {
            TerminateProcess(Child.Get(), 2);
            return Failure("Could not hand ownership of the interpreter clone to the controller.");
        }
        return Object{{"ok", true}, {"pid", static_cast<int64_t>(ChildPid)},
            {"process_handle", std::to_string(reinterpret_cast<uintptr_t>(PublishedProcess))}};
    }

    NotebookArtifactCompiler Interpreter;
    UEClingIPC::FHandle Controller;
    UEClingIPC::FHandle Job;
    UEClingClone::CloneUserProcess Clone = nullptr;
    UEClingClone::TerminateSelf Terminate = nullptr;
};

int ServeTemplate(UEClingIPC::FChannel& Channel)
{
    TemplateSession Template;
    if (!Template.Open())
        return 2;
    std::string Request;
    for (DWORD Signal; (Signal = Channel.WaitForRequest()) != WAIT_OBJECT_0;)
    {
        LONG Sequence = 0;
        if (Signal != WAIT_OBJECT_0 + 1 || !Channel.ReadRequest(Request, Sequence))
            return 2;
        Object Reply;
        auto Json = llvm::json::parse(Request);
        if (!Json)
        {
            llvm::consumeError(Json.takeError());
            Reply = Failure("Malformed template request.");
        }
        else if (const auto* Command = Json->getAsObject())
            Reply = Template.Run(*Command);
        else
            Reply = Failure("Template requests must be JSON objects.");
        const std::string Bytes = EncodeReply(std::move(Reply));
        if (!Channel.WriteReply(Bytes.data(), Bytes.size(), Sequence))
            return 2;
    }
    return 0;
}
#endif
}

int RunSharedNotebookInterpreter(const char* ChannelName, bool IsTemplate)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    RedirectInterpreterStreams();
    const std::wstring Name(ChannelName, ChannelName + std::strlen(ChannelName));
    UEClingIPC::FChannel Channel;
    if (!Channel.Open(Name.c_str()))
        return 2;
    if (IsTemplate)
    {
#if defined(_M_X64) || defined(__x86_64__)
        return ServeTemplate(Channel);
#else
        return 2;
#endif
    }
    NotebookArtifactCompiler Interpreter;
    return ServeSharedSession(Interpreter, Channel);
}

int RunSharedNotebookLinker(const char* ChannelName)
{
    RedirectInterpreterStreams();
    const std::wstring Name(ChannelName, ChannelName + std::strlen(ChannelName));
    UEClingIPC::FChannel Channel;
    if (!Channel.Open(Name.c_str()))
        return 2;
    struct LinkerService
    {
        Object Run(const Object& Request) { return LinkNotebookArtifact(Request); }
    } Linker;
    return ServeSharedSession(Linker, Channel);
}

int RunNotebookInterpreter()
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    auto Output = OpenProtocolOutput();
    if (!Output)
        return 2;

    Session Interpreter;
    for (std::string Line; std::getline(std::cin, Line);)
    {
        std::string Bytes = EncodeReply(Dispatch(Interpreter, Line));
        Bytes += '\n';
        if (std::fwrite(Bytes.data(), 1, Bytes.size(), Output.get()) != Bytes.size() || std::fflush(Output.get()) != 0)
            return 2;
    }
    return 0;
}
