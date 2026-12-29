#include "FileFrontend.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/CodeGen/BackendUtil.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Frontend/Utils.h"
#include "clang/Interpreter/IncrementalExecutor.h"
#include "clang/Interpreter/Interpreter.h"
#include "clang/Interpreter/PartialTranslationUnit.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/Support/Allocator.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/StringSaver.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>
#include <windows.h>
#include <intrin.h>

namespace {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

#include "Win64SelfClone.inl"

class CloneInterpreter final : public clang::Interpreter {
public:
  CloneInterpreter(std::unique_ptr<clang::CompilerInstance> compiler,
                   llvm::Error &error,
                   std::unique_ptr<clang::IncrementalExecutorBuilder> executor)
      : Interpreter(std::move(compiler), error, std::move(executor), nullptr) {}
};

class CompileDependencies final : public clang::DependencyCollector {
  bool needSystemDependencies() override { return true; }
};

double Elapsed(Clock::time_point start) {
  return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

std::string Include(const fs::path &path) {
  return "#include \"" + path.generic_u8string() + "\"\n";
}

std::string DependencyFile(const CompileDependencies &dependencies, const fs::path &anchor) {
  std::string result = "UEClingDependencies:";
  for (const auto &name : dependencies.getDependencies()) {
    const auto path = fs::u8path(name);
    if (path == anchor)
      continue;
    result += " \"" + path.generic_u8string() + "\"";
  }
  return result + '\n';
}

enum Code : DWORD { Success, ParseError = 20, EmitError, Oversize, CloneError, WaitError, PrefixRejected };

class FileDiagnostics final : public clang::DiagnosticConsumer {
public:
  std::string Text;
  void HandleDiagnostic(clang::DiagnosticsEngine::Level level,
                        const clang::Diagnostic &info) override {
    clang::DiagnosticConsumer::HandleDiagnostic(level, info);
    if (Text.size() >= DependencyCapacity)
      return;
    llvm::SmallString<256> message;
    info.FormatDiagnostic(message);
    if (info.hasSourceManager() && info.getLocation().isValid()) {
      const auto pos = info.getSourceManager().getPresumedLoc(info.getLocation());
      if (pos.isValid())
        Text += std::string(pos.getFilename()) + ":" + std::to_string(pos.getLine()) +
                ":" + std::to_string(pos.getColumn()) + ": ";
    }
    Text += level >= clang::DiagnosticsEngine::Error ? "error: " :
            level == clang::DiagnosticsEngine::Warning ? "warning: " : "note: ";
    Text += message.str().str() + "\n";
  }
};

DWORD EmitObject(CloneInterpreter &interpreter, llvm::StringRef code,
                 llvm::SmallVectorImpl<char> &bytes) {
  auto unit = interpreter.Parse(code);
  if (!unit) {
    llvm::consumeError(unit.takeError());
    return ParseError;
  }
  if (!unit->TheModule)
    return EmitError;
  auto &compiler = *interpreter.getCompilerInstance();
  clang::emitBackendOutput(compiler, compiler.getCodeGenOpts(),
                           compiler.getTarget().getDataLayoutString(), unit->TheModule.get(),
                           clang::Backend_EmitObj, compiler.getVirtualFileSystemPtr(),
                           std::make_unique<llvm::raw_svector_ostream>(bytes));
  if (compiler.getDiagnostics().hasErrorOccurred() || bytes.empty())
    return EmitError;
  return Success;
}

bool WriteOutput(const fs::path &path, llvm::StringRef bytes,
                 llvm::sys::fs::CreationDisposition disposition = llvm::sys::fs::CD_CreateAlways) {
  std::error_code error;
  llvm::raw_fd_ostream output(path.generic_u8string(), error, disposition);
  if (error)
    return false;
  output.write(bytes.data(), bytes.size());
  output.close();
  if (output.has_error()) {
    output.clear_error(); // Report a failed transfer instead of aborting the parent.
    return false;
  }
  return true;
}

fs::path StagedPath(fs::path path) {
  path += L".part";
  return path;
}

// Only an overflowing buffer goes to the request's private directory. The
// child never publishes clone-result, and never reuses an old staged file.
template <size_t N>
bool StageBuffer(const fs::path &path, char (&slot)[N], llvm::StringRef bytes) {
  if (bytes.size() > N)
    return WriteOutput(StagedPath(path), bytes, llvm::sys::fs::CD_CreateNew);
  std::memcpy(slot, bytes.data(), bytes.size());
  return true;
}

template <size_t N>
bool CollectBuffer(const fs::path &path, const char (&slot)[N], LONG64 length) {
  if (length <= 0)
    return false;
  if (size_t(length) <= N)
    return WriteOutput(path, {slot, size_t(length)});
  const auto staged = StagedPath(path);
  std::error_code error;
  return fs::file_size(staged, error) == size_t(length) && !error &&
         MoveFileExW(staged.c_str(), path.c_str(), 0);
}

bool Publish(const fs::path &path, llvm::StringRef bytes) {
  auto temporary = path;
  temporary += L".tmp";
  return WriteOutput(temporary, bytes) && MoveFileExW(temporary.c_str(), path.c_str(),
                                                      MOVEFILE_REPLACE_EXISTING);
}

struct CloneResult {
  DWORD Code = CloneError;
  DWORD Child = 0;
  LONG Native = 0;
  double CloneMs = 0;
  double RunMs = 0;
  double WriteMs = 0;
};

struct FileCompiler {
  uecling::FilePrefix *Prefix = nullptr;
  fs::path ChildSource, ChildObject, ChildDeps;
  // Manually configured include-only preambles retain the original parser.
  // Typed scripts instead share compiler options and use a fresh file frontend.
  std::unique_ptr<CloneInterpreter> Interpreter;
  std::shared_ptr<clang::CompilerInvocation> Plan;
  std::shared_ptr<CompileDependencies> Dependencies = std::make_shared<CompileDependencies>();

  DWORD compile(const fs::path &source, const fs::path &output, FileDiagnostics &messages,
                llvm::SmallVectorImpl<char> &bytes) {
    if (Plan)
      return uecling::emitMainFile(*Plan, source.generic_u8string(), output.generic_u8string(),
                                   messages, Dependencies, bytes, Prefix) ? Success : ParseError;
    Interpreter->getCompilerInstance()->getDiagnostics().setClient(&messages, false);
    return EmitObject(*Interpreter, Include(source), bytes);
  }
};

[[noreturn]] void CompleteChild(FileCompiler &compiler, const fs::path &anchor, SharedProgress &progress,
                                TerminateSelf terminate, const fs::path &objectPath,
                                const fs::path &dependencyPath, DWORD code, FileDiagnostics &messages,
                                llvm::SmallVectorImpl<char> &bytes) {
  if (code != Success) {
    // Optional evidence for reporting a failed speculative main file.
    // Never write the normal clone.d or an OBJ for a failed action.
    if (compiler.Plan && code == ParseError && !messages.Text.empty() &&
        messages.Text.size() < DependencyCapacity) {
      const auto inputs = DependencyFile(*compiler.Dependencies, anchor);
      if (inputs.size() <= DependencyCapacity)
        Publish(objectPath.parent_path() / "clone-error.d", inputs);
    }
    // Failed compilations never publish object bytes, so the dependency
    // slot is available for the child's bounded error report.
    const size_t length = std::min(messages.Text.size(), DependencyCapacity);
    std::memcpy(progress.Dependencies, messages.Text.data(), length);
    InterlockedExchange64(&progress.DependencyLength, static_cast<LONG64>(length));
    FinishChild(terminate, code);
  }
  const auto dependencyBytes = DependencyFile(*compiler.Dependencies, anchor);
  InterlockedExchange64(&progress.ArtifactLength, static_cast<LONG64>(bytes.size()));
  InterlockedExchange64(&progress.DependencyLength, static_cast<LONG64>(dependencyBytes.size()));
  if (!StageBuffer(objectPath, progress.Artifact, {bytes.data(), bytes.size()}) ||
      !StageBuffer(dependencyPath, progress.Dependencies, dependencyBytes))
    FinishChild(terminate, Oversize);
  SetStage(&progress, Complete);
  FinishChild(terminate, Success);
}

CloneResult CompileInChild(FileCompiler &compiler,
                          const fs::path &anchor, SharedProgress &progress,
                          CloneUserProcess clone, TerminateSelf terminate,
                          HANDLE job, const fs::path &source, const fs::path &objectPath,
                          const fs::path &dependencyPath) {
  ResetProgress(progress);
  const DWORD parent = GetCurrentProcessId();
  NativeCloneInfo info{};
  info.Length = sizeof(info);
  const auto started = Clock::now();
  const LONG status = clone(CreateSuspended, nullptr, nullptr, nullptr, &info);
  if (status == StatusProcessCloned) {
    InterlockedExchange(&progress.ChildPid, static_cast<LONG>(GetCurrentProcessId()));
    SetStage(&progress, ParsingContinuation);
    if (compiler.Prefix) {
      // Unwind to the suspended token watcher, retaining the prefix AST.
      compiler.ChildSource = source;
      compiler.ChildObject = objectPath;
      compiler.ChildDeps = dependencyPath;
      return {};
    }
    // The clone does not inherit a usable stderr stream. Attach a diagnostic
    // consumer in the child only, preserving the parent's clean parse state.
    FileDiagnostics messages;
    llvm::SmallVector<char, 0> bytes;
    const auto code = compiler.compile(source, objectPath, messages, bytes);
    CompleteChild(compiler, anchor, progress, terminate, objectPath, dependencyPath, code, messages, bytes);
  }
  CloneResult result;
  result.Native = status;
  result.CloneMs = Elapsed(started);
  if (status != 0)
    return result;
  const OwnedHandle child(info.Process);
  const OwnedHandle thread(info.Thread);
  const DWORD childPid = child.Get() ? GetProcessId(child.Get()) : 0;
  const auto reportedPid = reinterpret_cast<ULONG_PTR>(info.ProcessId);
  if (!childPid || childPid == parent || reportedPid != childPid)
    return result;
  if (!thread.Get() ||
      GetProcessIdOfThread(thread.Get()) != childPid) {
    TerminateProcess(child.Get(), CloneError);
    WaitForSingleObject(child.Get(), PerChildTimeoutMs);
    return result;
  }
  result.Child = childPid;
  const auto resumed = Clock::now();
  if (!AssignProcessToJobObject(job, child.Get()) || ResumeThread(thread.Get()) != 1 ||
      WaitForSingleObject(child.Get(), PerChildTimeoutMs) != WAIT_OBJECT_0) {
    std::fprintf(stderr, "cloned_child=%lu resume_or_wait_error=%lu\n", childPid, GetLastError());
    TerminateProcess(child.Get(), WaitError);
    WaitForSingleObject(child.Get(), PerChildTimeoutMs);
    result.Code = WaitError;
    return result;
  }
  result.RunMs = Elapsed(resumed);
  if (!GetExitCodeProcess(child.Get(), &result.Code) ||
      DWORD(progress.ChildPid) != childPid) {
    result.Code = WaitError;
    return result;
  }
  if (result.Code != Success) {
    const LONG64 count = progress.DependencyLength;
    if ((result.Code == ParseError || result.Code == EmitError) &&
        count > 0 && size_t(count) <= DependencyCapacity)
      WriteOutput(objectPath.parent_path() / "clone.log", {progress.Dependencies, size_t(count)});
    return result;
  }
  const auto writing = Clock::now();
  if (progress.Stage != Complete ||
      !CollectBuffer(objectPath, progress.Artifact, progress.ArtifactLength) ||
      !CollectBuffer(dependencyPath, progress.Dependencies, progress.DependencyLength))
    result.Code = EmitError;
  result.WriteMs = Elapsed(writing);
  return result;
}
} // namespace

int RunDependencyScanSession();

int wmain(int argc, wchar_t **argv) {
#ifdef UECLING_SCRIPT_RELOAD
  if (argc == 3 && std::wcscmp(argv[1], L"--reload-compile-v1") == 0) {
    auto Response = llvm::MemoryBuffer::getFile(fs::path(argv[2]).generic_u8string());
    if (!Response)
      return 12;
    llvm::BumpPtrAllocator Allocator;
    llvm::StringSaver Saver(Allocator);
    llvm::SmallVector<const char *, 128> Args;
    llvm::cl::TokenizeWindowsCommandLine((*Response)->getBuffer(), Saver, Args);
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    llvm::InitializeNativeTargetAsmParser();
    return uecling::emitColdFile(Args);
  }
#endif
  if (argc == 2 && std::wcscmp(argv[1], L"--dependency-scan-v1") == 0)
    return RunDependencyScanSession();
#ifdef UECLING_FILE_PREFIX
  const bool methods = argc == 7 && std::wcscmp(argv[5], L"--method-prefix-v1") == 0;
  const bool resumeFile = methods || (argc == 7 && std::wcscmp(argv[5], L"--file-prefix-v1") == 0);
#else
  constexpr bool methods = false;
  constexpr bool resumeFile = false;
#endif
  const bool mainFile = resumeFile || (argc == 6 && std::wcscmp(argv[5], L"--main-file-v1") == 0);
  if (argc != 5 && !mainFile) {
    std::fprintf(stderr, "usage: UEClingFileCompileCloneWorker session preamble owner-pid idle-ms "
                         "[--main-file-v1 | --file-prefix-v1 source | --method-prefix-v1 source]\n");
    return 64;
  }
  const fs::path session(argv[1]);
  const fs::path preamble(argv[2]);
  const DWORD ownerPid = std::wcstoul(argv[3], nullptr, 10);
  const DWORD idleTimeoutMs = std::wcstoul(argv[4], nullptr, 10);
  const OwnedHandle owner(OpenProcess(SYNCHRONIZE, FALSE, ownerPid));
  if (!owner.Get() || !idleTimeoutMs)
    return 9;
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
  const auto started = Clock::now();
  const auto ntdll = GetModuleHandleW(L"ntdll.dll");
  const auto clone = reinterpret_cast<CloneUserProcess>(GetProcAddress(ntdll, "RtlCloneUserProcess"));
  const auto terminate = reinterpret_cast<TerminateSelf>(GetProcAddress(ntdll, "NtTerminateProcess"));
  if (!clone || !terminate)
    return 10;
  const OwnedHandle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                               0, sizeof(SharedProgress), nullptr));
  SharedProgressView view(mapping.Get());
  const OwnedHandle job(CreateJobObjectW(nullptr, nullptr));
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags =
      JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
  if (!view.Get() || !job.Get() || !SetInformationJobObject(
        job.Get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
    return 11;

  const auto response = llvm::MemoryBuffer::getFile((session / L"worker.rsp").generic_u8string());
  if (!response)
    return 12;
  llvm::BumpPtrAllocator allocator;
  llvm::StringSaver saver(allocator);
  llvm::SmallVector<const char *, 128> tokens;
  llvm::cl::TokenizeWindowsCommandLine((*response)->getBuffer(), saver, tokens);
  if (tokens.size() < 2 || llvm::StringRef(tokens.front()) != "clang") {
    llvm::errs() << "unexpected compile response tail\n";
    return 12;
  }

  llvm::InitializeNativeTarget();
  llvm::InitializeNativeTargetAsmPrinter();
  llvm::InitializeNativeTargetAsmParser();
  const auto anchor = session / L"anchor.cpp";
  FileCompiler file;
  std::string parentInputs;
  if (mainFile) {
    // Only bind explicitly supplied PCMs. Implicit writers belong to the
    // ordinary file compiler under the build cache lock.
    if (std::none_of(tokens.begin(), tokens.end(), [](const char *arg) {
          return llvm::StringRef(arg).starts_with("-fmodule-file=");
        }))
      return 13;
    FileDiagnostics messages;
    const auto forced = preamble.generic_u8string();
    const auto placeholder = anchor.generic_u8string();
    // A method replay uses exactly the base invocation (including any
    // forced includes already present in the response).
    if (methods)
      tokens.push_back(placeholder.c_str());
    else
      tokens.append({"-x", "c++", "-include", forced.c_str(), placeholder.c_str()});
    file.Plan = uecling::fileInvocation(tokens, messages);
    if (!file.Plan || file.Plan->getFrontendOpts().ProgramAction != clang::frontend::EmitObj ||
        file.Plan->getLangOpts().ImplicitModules) {
      llvm::errs() << messages.Text;
      return 13;
    }
    // An options-only parent loads no source. A prefix parent replaces
    // this with the actual dependencies seen at the suspension point.
    parentInputs = "UEClingDependencies: \"" + forced + "\"\n";
  } else {
    llvm::ExitOnError check("prepare warm clone: ");
    clang::IncrementalCompilerBuilder builder;
    std::vector<const char *> arguments(tokens.begin() + 1, tokens.end());
    builder.SetCompilerArgs(arguments);
    auto compiler = check(builder.CreateCpp());
    auto &inputs = compiler->getFrontendOpts().Inputs;
    if (inputs.size() != 1 || compiler->getFrontendOpts().ProgramAction != clang::frontend::EmitObj)
      return 13;
    inputs[0] = clang::FrontendInputFile(anchor.generic_u8string(), inputs[0].getKind(), inputs[0].isSystem());
    compiler->addDependencyCollector(file.Dependencies);
    auto executor = std::make_unique<clang::IncrementalExecutorBuilder>();
    executor->JITBuilder = std::make_unique<llvm::orc::LLJITBuilder>();
    executor->JITBuilder->setNumCompileThreads(0);
    llvm::Error error = llvm::Error::success();
    file.Interpreter = std::make_unique<CloneInterpreter>(std::move(compiler), error, std::move(executor));
    check(std::move(error));
    auto stable = file.Interpreter->Parse(Include(preamble));
    if (!stable) {
      llvm::logAllUnhandledErrors(stable.takeError(), llvm::errs(), "warm_preamble: ");
      return 14;
    }
    parentInputs = DependencyFile(*file.Dependencies, anchor);
  }
#ifdef UECLING_PCM_COMPANIONS
  if (mainFile && !WriteOutput(session / L"pcm-companions-v1", "1"))
    return 14;
#endif
  auto serve = [&]() -> int {
    const DWORD parent = GetCurrentProcessId();
    if (!WriteOutput(session / L"preamble.d", parentInputs) ||
        !Publish(session / L"ready", llvm::formatv("{0}\t{1:F6}\n", parent, Elapsed(started)).str()))
      return 14;

    const auto request = session / L"request";
    const auto stop = session / L"stop";
    auto lastActivity = Clock::now();
    while (WaitForSingleObject(owner.Get(), 10) == WAIT_TIMEOUT &&
           (idleTimeoutMs == INFINITE || Elapsed(lastActivity) < idleTimeoutMs) &&
           GetFileAttributesW(stop.c_str()) == INVALID_FILE_ATTRIBUTES) {
      std::ifstream input(request, std::ios::binary);
      if (!input)
        continue;
      std::string source, destination;
      const bool valid = static_cast<bool>(std::getline(input, source) && std::getline(input, destination)) &&
                         !source.empty() && !destination.empty();
      input.close();
      if (!DeleteFileW(request.c_str()) || !valid)
        return 15;
      const auto begin = Clock::now();
      const auto output = fs::u8path(destination);
      const auto result = CompileInChild(file, anchor, *view.Get(), clone, terminate,
                                        job.Get(), fs::u8path(source), output / L"clone.obj", output / L"clone.d");
      if (!file.ChildObject.empty())
        return 0;
      // Keep the eight-field reply readable by older drivers. The optional
      // receipt is diagnostic only. The parent validates sizes before success.
      const LONG64 objectBytes = view.Get()->ArtifactLength;
      const LONG64 dependencyBytes = view.Get()->DependencyLength;
      const bool largeObject = objectBytes > LONG64(ArtifactCapacity);
      const bool largeDeps = dependencyBytes > LONG64(DependencyCapacity);
      if (largeObject || largeDeps) {
        const auto detail = llvm::formatv(
            "oversize={0} obj_bytes={1} obj_limit={2} dep_bytes={3} dep_limit={4} transfer={5}\n",
            largeObject ? (largeDeps ? "both" : "obj") : "deps", objectBytes, ArtifactCapacity,
            dependencyBytes, DependencyCapacity, result.Code == Success ? "staged" : "failed").str();
        if (!Publish(output / L"clone-transfer", detail))
          llvm::errs() << detail;
      }
      if (!Publish(output / L"clone-result", llvm::formatv("{0}\t{1}\t{2}\t{3}\t{4:F6}\t{5:F6}\t{6:F6}\t{7:F6}\n",
                   result.Code, parent, result.Child, result.Native, result.CloneMs,
                   result.RunMs, result.WriteMs, Elapsed(begin)).str()))
        return 16;
      lastActivity = Clock::now();
    }
    Publish(session / L"stopped", "\n");
    return 0;
  };
  if (!resumeFile)
    return serve();

  const fs::path primary(argv[6]);
  uecling::FilePrefix prefix;
  prefix.Methods = methods;
  // Bind what the child reads to the driver's approved edit without
  // leaving a copy of an authored source file in the parent directory.
  auto read = [&](const char *receipt, const fs::path &path, std::string &dest) {
    auto proof = llvm::MemoryBuffer::getFile((session / receipt).generic_u8string());
    if (!proof || (*proof)->getBufferSize() != 64)
      return false;
    auto data = llvm::MemoryBuffer::getFile(path.generic_u8string(), false, true, true);
    if (!data || (*data)->getBufferSize() > 65u * 1024u * 1024u)
      return false;
    auto hash = llvm::SHA256::hash(llvm::arrayRefFromStringRef((*data)->getBuffer()));
    if (llvm::toHex(hash, true) != (*proof)->getBuffer())
      return false;
    dest = (*data)->getBuffer().str();
    return true;
  };
  unsigned cut = 0;
  if (!(std::ifstream(session / "prefix.size") >> cut) || !cut ||
      !read("prefix.sha256", methods ? session / "prefix.cpp" : primary, prefix.Initial) ||
      cut > prefix.Initial.size())
    return PrefixRejected;
  prefix.Fixed = prefix.Initial.substr(0, cut);
  file.Prefix = &prefix;
  prefix.AwaitChild = [&]() {
    parentInputs = DependencyFile(*file.Dependencies, anchor);
    int status = serve();
    if (file.ChildObject.empty())
      ExitProcess(status); // A stopped parent never compiles the editable body.
    const auto path = methods ? file.ChildObject.parent_path() / "fragment.cpp" : primary;
    if (file.ChildSource != primary || !read("edit.sha256", path, prefix.Edit))
      FinishChild(terminate, PrefixRejected);
    prefix.Output = file.ChildObject.generic_u8string();
  };
  FileDiagnostics diagnostics;
  llvm::SmallVector<char, 0> bytes;
  auto code = file.compile(primary, session / "clone.obj", diagnostics, bytes);
  if (file.ChildObject.empty()) {
    llvm::errs() << "Prefix suspension unavailable\n" << diagnostics.Text;
    return PrefixRejected;
  }
  CompleteChild(file, anchor, *view.Get(), terminate, file.ChildObject, file.ChildDeps,
                prefix.Accepted ? code : PrefixRejected, diagnostics, bytes);
}
