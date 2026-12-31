#include "FileFrontend.h"
#include "CompileTrace.h"
#ifdef UECLING_SCRIPT_RELOAD
#include "ScriptReload.h"
#endif
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/CodeGen/CodeGenAction.h"
#include "clang/CodeGen/ObjectFilePCHContainerWriter.h"
#include "clang/Driver/Compilation.h"
#include "clang/Driver/Driver.h"
#include "clang/Driver/ToolChain.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Frontend/TextDiagnosticPrinter.h"
#include "clang/Frontend/Utils.h"
#include "clang/Serialization/ObjectFilePCHContainerReader.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#ifdef UECLING_PCM_COMPANIONS
#include "PcmCompanions.h"
#endif
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/TargetParser/Host.h"
#ifdef UECLING_FILE_PREFIX
#include "PrefixAction.h"
#include "MethodIncremental/HotAction.h"
#endif

namespace uecling {
using namespace clang;

std::shared_ptr<CompilerInvocation>
fileInvocation(llvm::ArrayRef<const char *> Args, DiagnosticConsumer &Messages) {
  if (Args.empty() || llvm::StringRef(Args.front()) != "clang")
    return nullptr;

  // Resolve the installed MSVC target in the owner. A disposable child may
  // otherwise get Clang's default MSVC version and reject the owner's PCM.
  DiagnosticOptions Options;
  auto *Printer = new TextDiagnosticPrinter(llvm::errs(), Options);
  Printer->setPrefix("clang");
  DiagnosticsEngine Diagnostics(DiagnosticIDs::create(), Options, Printer);
  auto Real = llvm::vfs::getRealFileSystem();
  ProcessWarningOptions(Diagnostics, Options, *Real);
  driver::Driver Driver("", llvm::sys::getDefaultTargetTriple(), Diagnostics,
                        "clang LLVM compiler", Real);
  Driver.setTargetAndMode(driver::ToolChain::getTargetAndModeFromProgramName("clang"));
  std::unique_ptr<driver::Compilation> Job(Driver.BuildCompilation(Args));
  if (!Job || Job->containsError() || Job->getJobs().size() != 1)
    return nullptr;

  auto Invocation = std::make_shared<CompilerInvocation>();
  DiagnosticOptions FrontendOptions;
  DiagnosticsEngine FrontendDiags(DiagnosticIDs::create(), FrontendOptions, &Messages, false);
  bool OK = CompilerInvocation::CreateFromArgs(*Invocation, Job->getJobs().getJobs()[0]->getArguments(),
                                                FrontendDiags, nullptr);
  Diagnostics.getClient()->finish();
  if (!OK || FrontendDiags.hasErrorOccurred() || Invocation->getFrontendOpts().Inputs.size() != 1)
    return nullptr;
  return Invocation;
}

std::shared_ptr<PCHContainerOperations> fileContainers() {
  auto Containers = std::make_shared<PCHContainerOperations>();
  Containers->registerWriter(std::make_unique<ObjectFilePCHContainerWriter>());
  Containers->registerReader(std::make_unique<ObjectFilePCHContainerReader>());
  return Containers;
}

#ifdef UECLING_SCRIPT_RELOAD
int emitColdFile(llvm::ArrayRef<const char *> Args) {
  DiagnosticOptions Options;
  TextDiagnosticPrinter Messages(llvm::errs(), Options);
  Messages.setPrefix("clang");
  auto Plan = fileInvocation(Args, Messages);
  if (!Plan || Plan->getFrontendOpts().ProgramAction != frontend::EmitObj ||
      Plan->getFrontendOpts().OutputFile.empty())
    return 1;
  // The driver owns the only writable module context. Preserve its depfile
  // target, output path and module flags without a second syntax-only pass.
  std::string Output = Plan->getFrontendOpts().OutputFile;
  reload::Session Reload(Output, nullptr);
  CompilerInstance CI(std::move(Plan), fileContainers());
  CI.createVirtualFileSystem(llvm::vfs::getRealFileSystem(), &Messages);
  CI.createDiagnostics(&Messages, false);
  EmitObjAction Action;
  return CI.ExecuteAction(Action) && !CI.getDiagnostics().hasErrorOccurred() ? 0 : 1;
}
#endif

bool emitMainFile(const CompilerInvocation &Plan, llvm::StringRef Source, llvm::StringRef Output,
                  DiagnosticConsumer &Messages, std::shared_ptr<DependencyCollector> Dependencies,
                  llvm::SmallVectorImpl<char> &Bytes, FilePrefix *Prefix) {
  // A file is a complete translation unit. Including it inside an interpreter
  // input instead changes __INCLUDE_LEVEL__, __BASE_FILE__ and active branches.
  auto Invocation = std::make_shared<CompilerInvocation>(Plan);
  auto &Front = Invocation->getFrontendOpts();
  Front.Inputs.front() = FrontendInputFile(Source, Front.Inputs.front().getKind());
  Front.OutputFile = Output.str();
  auto &CodeGen = Invocation->getCodeGenOpts();
  CodeGen.MainFileName = llvm::sys::path::filename(Source).str();
  if (!CodeGen.ObjectFilenameForDebug.empty())
    CodeGen.ObjectFilenameForDebug = Output.str();

#ifdef UECLING_SCRIPT_RELOAD
  reload::Session Reload(Output, Prefix ? &Prefix->Output : nullptr);
#endif
  trace::Record Log;
  bool Trace = llvm::sys::Process::GetEnv("UECLING_TRACE_INCLUDES") == "1";
  auto FS = llvm::vfs::getRealFileSystem();
#ifdef UECLING_FILE_PREFIX
  prefix::Observed Observed;
  if (Prefix) {
    if (!prefix::mapInput(*Invocation, Source, *Prefix))
      return false;
    FS = llvm::makeIntrusiveRefCnt<prefix::Files>(FS, Observed);
  }
#endif
  if (Trace || Prefix)
    FS = llvm::makeIntrusiveRefCnt<trace::Files>(FS, Log);
  CompilerInstance CI(std::move(Invocation), fileContainers());
  CI.createVirtualFileSystem(FS, &Messages);
  CI.createDiagnostics(&Messages, false);
  CI.addDependencyCollector(std::move(Dependencies));
  CI.setOutputStream(std::make_unique<llvm::raw_svector_ostream>(Bytes));
#ifdef UECLING_PCM_COMPANIONS
  pcm::Session Companions(Output);
#endif
  bool OK;
#ifdef UECLING_FILE_PREFIX
  if (Prefix) {
    std::string NativeSource = Source.str();
    std::replace(NativeSource.begin(), NativeSource.end(), '/', '\\');
    span::MainPath = NativeSource.c_str();
    if (Prefix->Methods) {
      methods::HotAction Action(*Prefix, Log, Observed, Output, Bytes);
      OK = CI.ExecuteAction(Action);
    } else {
      prefix::Action Action(*Prefix, Log, Observed, Output);
      OK = CI.ExecuteAction(Action);
    }
    if (!Prefix->Accepted || Observed.Volatile || (OK && !span::DebugFileSeen)) {
      Prefix->Accepted = false;
      return false;
    }
    Output = Prefix->Output;
  } else
#endif
  if (Trace) {
    trace::Action Action(Log);
    OK = CI.ExecuteAction(Action);
  } else {
    EmitObjAction Action;
    OK = CI.ExecuteAction(Action);
  }
  OK = OK && !CI.getDiagnostics().hasErrorOccurred() && !Bytes.empty();
  if (Trace)
    Log.write(Source, Output, OK);
#ifdef UECLING_PCM_COMPANIONS
  if (OK)
    Companions.finish(Output);
#endif
  return OK;
}
} // namespace uecling
