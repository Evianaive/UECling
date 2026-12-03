#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/CodeGen/BackendUtil.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Interpreter/IncrementalExecutor.h"
#include "clang/Interpreter/Interpreter.h"
#include "clang/Interpreter/PartialTranslationUnit.h"
#include "clang/Lex/MacroInfo.h"
#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/Preprocessor.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Allocator.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/StringSaver.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"

#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>
#include <windows.h>
#include <tlhelp32.h>

namespace {
enum CompileStatus : unsigned { Succeeded, UseDriver, CloneFailed };

#if defined(_M_X64) || defined(__x86_64__)
// Win64 layout used by the single-threaded Worker self-clone probe.
struct NativeCloneInfo {
  ULONG Length;
  HANDLE Process;
  HANDLE Thread;
  HANDLE ProcessId;
  HANDLE ThreadId;
  alignas(void *) unsigned char ImageInformation[64];
};

static_assert(sizeof(NativeCloneInfo) == 0x68);
static_assert(offsetof(NativeCloneInfo, Process) == 0x8);
static_assert(offsetof(NativeCloneInfo, ImageInformation) == 0x28);

using CloneUserProcess = LONG(NTAPI *)(ULONG, PSECURITY_DESCRIPTOR,
                                     PSECURITY_DESCRIPTOR, HANDLE,
                                     NativeCloneInfo *);
using TerminateSelf = LONG(NTAPI *)(HANDLE, LONG);
constexpr ULONG CreateSuspended = 1;
constexpr LONG StatusProcessCloned = 0x129;
constexpr DWORD ChildTimeoutMs = 30000;

class OwnedHandle {
  HANDLE Value;

public:
  explicit OwnedHandle(HANDLE Value) : Value(Value) {}
  ~OwnedHandle() {
    if (Value && Value != INVALID_HANDLE_VALUE)
      CloseHandle(Value);
  }
  OwnedHandle(const OwnedHandle &) = delete;
  OwnedHandle &operator=(const OwnedHandle &) = delete;
  HANDLE get() const { return Value; }
};

struct SharedObject {
  volatile LONG Length;
  char Bytes[16 * 1024 * 1024];
};

bool HasSingleThread() {
  const OwnedHandle Snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
  if (Snapshot.get() == INVALID_HANDLE_VALUE)
    return false;
  const DWORD Self = GetCurrentProcessId();
  THREADENTRY32 Entry{};
  Entry.dwSize = sizeof(Entry);
  unsigned Threads = 0;
  for (BOOL Found = Thread32First(Snapshot.get(), &Entry); Found;
       Found = Thread32Next(Snapshot.get(), &Entry)) {
    if (Entry.th32OwnerProcessID == Self && ++Threads > 1)
      return false;
  }
  return Threads == 1;
}

class WarmInterpreter final : public clang::Interpreter {
public:
  WarmInterpreter(std::unique_ptr<clang::CompilerInstance> Compiler,
                  llvm::Error &Error,
                  std::unique_ptr<clang::IncrementalExecutorBuilder> Executor)
      : Interpreter(std::move(Compiler), Error, std::move(Executor), nullptr) {}
};

class FileSensitiveInput final : public clang::PPCallbacks {
public:
  bool NeedsDriver = false;

  void InclusionDirective(clang::SourceLocation, const clang::Token &,
                          llvm::StringRef, bool, clang::CharSourceRange,
                          clang::OptionalFileEntryRef, llvm::StringRef,
                          llvm::StringRef, const clang::Module *, bool,
                          clang::SrcMgr::CharacteristicKind) override {
    NeedsDriver = true;
  }
  void HasInclude(clang::SourceLocation, llvm::StringRef, bool,
                  clang::OptionalFileEntryRef,
                  clang::SrcMgr::CharacteristicKind) override {
    NeedsDriver = true;
  }
  void EmbedDirective(clang::SourceLocation, llvm::StringRef, bool,
                      clang::OptionalFileEntryRef,
                      const clang::LexEmbedParametersResult &) override {
    NeedsDriver = true;
  }
  void HasEmbed(clang::SourceLocation, llvm::StringRef, bool,
                clang::OptionalFileEntryRef) override {
    NeedsDriver = true;
  }
  void PragmaDirective(clang::SourceLocation,
                       clang::PragmaIntroducerKind) override {
    NeedsDriver = true;
  }
  void MacroExpands(const clang::Token &, const clang::MacroDefinition &Macro,
                    clang::SourceRange, const clang::MacroArgs *) override {
    if (const clang::MacroInfo *Info = Macro.getMacroInfo();
        Info && Info->isBuiltinMacro())
      NeedsDriver = true;
  }
};

bool NeedsFullTranslationUnit(const clang::DeclContext &Context) {
  for (const clang::Decl *Decl : Context.decls()) {
    if (llvm::isa<clang::TopLevelStmtDecl, clang::ImportDecl>(Decl))
      return true;
    if (const auto *Var = llvm::dyn_cast<clang::VarDecl>(Decl);
        Var && Var->isThisDeclarationADefinition() != clang::VarDecl::DeclarationOnly)
      return true;
    if (llvm::isa<clang::NamespaceDecl, clang::LinkageSpecDecl>(Decl) &&
        NeedsFullTranslationUnit(*clang::Decl::castToDeclContext(Decl)))
      return true;
  }
  return false;
}

DWORD EmitObject(WarmInterpreter &Interpreter, FileSensitiveInput &Inputs,
                 llvm::StringRef Source, SharedObject &Transfer) {
  auto &Compiler = *Interpreter.getCompilerInstance();
  const auto Warnings = Compiler.getDiagnostics().getNumWarnings();
  auto Unit = Interpreter.Parse(Source);
  if (!Unit) {
    llvm::consumeError(Unit.takeError());
    return UseDriver;
  }
  if (Inputs.NeedsDriver || !Unit->TheModule || !Unit->TUPart ||
      NeedsFullTranslationUnit(*Unit->TUPart) ||
      Unit->TheModule->getNamedGlobal("llvm.global_ctors") ||
      Unit->TheModule->getNamedGlobal("llvm.global_dtors"))
    return UseDriver;

  llvm::SmallVector<char, 0> Bytes;
  clang::emitBackendOutput(Compiler, Compiler.getCodeGenOpts(),
                           Compiler.getTarget().getDataLayoutString(),
                           Unit->TheModule.get(), clang::Backend_EmitObj,
                           Compiler.getVirtualFileSystemPtr(),
                           std::make_unique<llvm::raw_svector_ostream>(Bytes));
  if (Compiler.getDiagnostics().hasErrorOccurred() ||
      Compiler.getDiagnostics().getNumWarnings() != Warnings || Bytes.empty() ||
      Bytes.size() > sizeof(Transfer.Bytes))
    return UseDriver;
  std::memcpy(Transfer.Bytes, Bytes.data(), Bytes.size());
  InterlockedExchange(&Transfer.Length, static_cast<LONG>(Bytes.size()));
  return Succeeded;
}

bool WriteObject(llvm::StringRef Path, llvm::StringRef Bytes) {
  std::error_code Error;
  llvm::raw_fd_ostream Output(Path, Error, llvm::sys::fs::CD_CreateNew);
  if (Error)
    return false;
  Output.write(Bytes.data(), Bytes.size());
  Output.close();
  return !Output.has_error();
}

DWORD CompileInClone(WarmInterpreter &Interpreter, FileSensitiveInput &Inputs,
                     SharedObject &Transfer, CloneUserProcess Clone,
                     TerminateSelf Terminate, HANDLE Job, llvm::StringRef Source,
                     llvm::StringRef Output, DWORD &ChildPid) {
  NativeCloneInfo Info{};
  Info.Length = sizeof(Info);
  if (!HasSingleThread())
    return CloneFailed;
  InterlockedExchange(&Transfer.Length, 0);
  const LONG Status = Clone(CreateSuspended, nullptr, nullptr, nullptr, &Info);
  if (Status == StatusProcessCloned) {
    const DWORD Code = EmitObject(Interpreter, Inputs, Source, Transfer);
    Terminate(GetCurrentProcess(), static_cast<LONG>(Code));
    __fastfail(FAST_FAIL_FATAL_APP_EXIT);
  }
  if (Status != 0)
    return CloneFailed;

  const OwnedHandle Child(Info.Process), Thread(Info.Thread);
  ChildPid = Child.get() ? GetProcessId(Child.get()) : 0;
  if (!ChildPid || ChildPid == GetCurrentProcessId() ||
      ChildPid != reinterpret_cast<ULONG_PTR>(Info.ProcessId))
    return CloneFailed;
  if (!Thread.get() || GetProcessIdOfThread(Thread.get()) != ChildPid ||
      !AssignProcessToJobObject(Job, Child.get()) || ResumeThread(Thread.get()) != 1 ||
      WaitForSingleObject(Child.get(), ChildTimeoutMs) != WAIT_OBJECT_0) {
    TerminateProcess(Child.get(), CloneFailed);
    WaitForSingleObject(Child.get(), ChildTimeoutMs);
    return CloneFailed;
  }

  DWORD Code = CloneFailed;
  if (!GetExitCodeProcess(Child.get(), &Code))
    return CloneFailed;
  if (Code == UseDriver)
    return UseDriver;
  const LONG Length = Transfer.Length;
  if (Code != Succeeded || Length <= 0 || size_t(Length) > sizeof(Transfer.Bytes))
    return CloneFailed;
  return WriteObject(Output, {Transfer.Bytes, size_t(Length)}) ? Succeeded : CloneFailed;
}
#endif
} // namespace

int RunNotebookWarmCompiler(const char *ResponsePath, const char *AnchorPath) {
#if !defined(_M_X64) && !defined(__x86_64__)
  return CloneFailed;
#else
  using Clock = std::chrono::steady_clock;
  const auto Started = Clock::now();
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
  const auto Ntdll = GetModuleHandleW(L"ntdll.dll");
  const auto Clone = reinterpret_cast<CloneUserProcess>(GetProcAddress(Ntdll, "RtlCloneUserProcess"));
  const auto Terminate = reinterpret_cast<TerminateSelf>(GetProcAddress(Ntdll, "NtTerminateProcess"));
  if (!Clone || !Terminate)
    return CloneFailed;

  const OwnedHandle Mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                                0, sizeof(SharedObject), nullptr));
  auto *Shared = Mapping.get() ? static_cast<SharedObject *>(
      MapViewOfFile(Mapping.get(), FILE_MAP_WRITE, 0, 0, sizeof(SharedObject))) : nullptr;
  const std::unique_ptr<SharedObject, decltype(&UnmapViewOfFile)> Transfer(Shared, UnmapViewOfFile);
  const OwnedHandle Job(CreateJobObjectW(nullptr, nullptr));
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION Limits{};
  Limits.BasicLimitInformation.LimitFlags =
      JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
  if (!Transfer || !Job.get() || !SetInformationJobObject(
        Job.get(), JobObjectExtendedLimitInformation, &Limits, sizeof(Limits)))
    return CloneFailed;

  auto Response = llvm::MemoryBuffer::getFile(ResponsePath);
  if (!Response)
    return CloneFailed;
  llvm::BumpPtrAllocator Allocator;
  llvm::StringSaver Saver(Allocator);
  llvm::SmallVector<const char *, 128> Args;
  llvm::cl::TokenizeWindowsCommandLine((*Response)->getBuffer(), Saver, Args);

  llvm::InitializeNativeTarget();
  llvm::InitializeNativeTargetAsmPrinter();
  llvm::InitializeNativeTargetAsmParser();
  llvm::ExitOnError Check("Notebook warm compiler: ");
  clang::IncrementalCompilerBuilder Builder;
  const std::vector<const char *> CompilerArgs(Args.begin(), Args.end());
  Builder.SetCompilerArgs(CompilerArgs);
  auto Compiler = Check(Builder.CreateCpp());
  auto &Frontend = Compiler->getFrontendOpts();
  if (Frontend.Inputs.size() != 1 || Frontend.ProgramAction != clang::frontend::EmitObj ||
      Compiler->getPreprocessorOpts().ImplicitPCHInclude.empty())
    return CloneFailed;
  Frontend.Inputs[0] = clang::FrontendInputFile(AnchorPath, Frontend.Inputs[0].getKind());
  auto Executor = std::make_unique<clang::IncrementalExecutorBuilder>();
  Executor->JITBuilder = std::make_unique<llvm::orc::LLJITBuilder>();
  Executor->JITBuilder->setNumCompileThreads(0);
  llvm::Error Error = llvm::Error::success();
  WarmInterpreter Interpreter(std::move(Compiler), Error, std::move(Executor));
  Check(std::move(Error));
  auto Inputs = std::make_unique<FileSensitiveInput>();
  auto &Observed = *Inputs;
  Interpreter.getCompilerInstance()->getPreprocessor().addPPCallbacks(std::move(Inputs));

  const DWORD ParentPid = GetCurrentProcessId();
  const double PreparationMs = std::chrono::duration<double, std::milli>(Clock::now() - Started).count();
  std::printf("READY\t%lu\t%.3f\n", ParentPid, PreparationMs);
  std::fflush(stdout);

  for (std::string Request; std::getline(std::cin, Request);) {
    const auto [SourcePath, ObjectPath] = llvm::StringRef(Request).split('\t');
    if (SourcePath.empty() || ObjectPath.empty())
      return CloneFailed;
    auto Source = llvm::MemoryBuffer::getFile(SourcePath);
    DWORD ChildPid = 0;
    DWORD Code = UseDriver;
    if (Source) {
      const std::string Text = "#line 1 \"" + SourcePath.str() + "\"\n" + (*Source)->getBuffer().str();
      Code = CompileInClone(Interpreter, Observed, *Transfer, Clone, Terminate,
                            Job.get(), Text, ObjectPath, ChildPid);
    }
    std::printf("DONE\t%lu\t%lu\t%lu\n", Code, ParentPid, ChildPid);
    std::fflush(stdout);
    if (Code == CloneFailed)
      return CloneFailed;
  }
  return 0;
#endif
}
