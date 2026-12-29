// Opt-in Win64 method compiler. One process owns one Clang invocation.
#include "Methods.inc"
#include "clang/AST/ASTContext.h"
#include "clang/AST/ASTImportError.h"
#include "clang/AST/ASTImporter.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/ExternalASTSource.h"
#include "clang/Basic/ASTSourceDescriptor.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/CodeGen/CodeGenAction.h"
#include "clang/CodeGen/ObjectFilePCHContainerWriter.h"
#include "clang/Driver/Compilation.h"
#include "clang/Driver/Driver.h"
#include "clang/Driver/ToolChain.h"
#include "clang/Frontend/ASTUnit.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Frontend/MultiplexConsumer.h"
#include "clang/Frontend/TextDiagnosticPrinter.h"
#include "clang/Frontend/Utils.h"
#include "clang/Sema/MultiplexExternalSemaSource.h"
#include "clang/Serialization/ASTReader.h"
#include "clang/Serialization/ASTWriter.h"
#include "clang/Serialization/ObjectFilePCHContainerReader.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/SaveAndRestore.h"
#include "llvm/Support/StringSaver.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/TargetParser/Host.h"
using namespace clang;
#include "Index.inc"
#include "Member.h"
using uecling::methods::LineUses;
using uecling::methods::openMember;
#include "../FileFrontend.h"
#include "../CompileTrace.h"
#include "../FilePrefix/PrefixAction.h"
using uecling::fileContainers;
using uecling::fileInvocation;


// Limit code generation to a fresh top-level member definition plus what
// Clang emits for its callees. We still use the ordinary Sema and ASTReader.
#include "clang/AST/Attr.h"
class SelectMember final : public MultiplexConsumer {
  unsigned Rejected = 0, Delivered = 0, Replayed = 0;
  bool skip(Decl *D) {
    if (!D->isFromASTFile())
      return false;
    auto *FD = dyn_cast<FunctionDecl>(D);
    if (FD && FD->isThisDeclarationADefinition() &&
        ((FD->isInlined() && FD->hasAttr<AlwaysInlineAttr>()) ||
         FD->getTemplateSpecializationKind() == TSK_ImplicitInstantiation)) {
      ++Replayed;
      return false;
    }
    ++Rejected;
    return true;
  }

public:
  explicit SelectMember(std::unique_ptr<ASTConsumer> Original)
      : MultiplexConsumer(std::move(Original)) {}
  void HandleInterestingDecl(DeclGroupRef G) override {
    for (Decl *D : G) {
      if (skip(D))
        continue;
      MultiplexConsumer::HandleInterestingDecl(DeclGroupRef(D));
    }
  }
  bool HandleTopLevelDecl(DeclGroupRef G) override {
    for (Decl *D : G) {
      if (skip(D))
        continue;
      if (auto *Method = dyn_cast<CXXMethodDecl>(D)) {
        auto Name = Method->getQualifiedNameAsString();
        if (Name == llvm::sys::Process::GetEnv("UECLING_METHOD_REOPEN_MEMBER")
                        .value_or("") &&
            Method->isThisDeclarationADefinition()) {
          Method->addAttr(UsedAttr::CreateImplicit(Method->getASTContext()));
          ++Delivered;
        }
      }
      if (!MultiplexConsumer::HandleTopLevelDecl(DeclGroupRef(D)))
        return false;
    }
    return true;
  }
  void HandleTranslationUnit(ASTContext &C) override {
    llvm::errs() << "method emit=" << Delivered << " old_skipped=" << Rejected
                 << " replayed=" << Replayed << "\n";
    if (Delivered != 1)
      C.getDiagnostics().Report(C.getDiagnostics().getCustomDiagID(
          DiagnosticsEngine::Error, "expected one replacement member"));
    MultiplexConsumer::HandleTranslationUnit(C);
  }
};

class MethodAction final : public EmitLLVMOnlyAction {
  void EndSourceFileAction() override {
    EmitLLVMOnlyAction::EndSourceFileAction();
    auto &CI = getCompilerInstance();
    if (CI.getDiagnostics().hasErrorOccurred())
      return;
    auto Module = takeModule();
    auto File = llvm::sys::Process::GetEnv("UECLING_METHOD_CONTRACT");
    bool Patch =
        llvm::sys::Process::GetEnv("UECLING_METHOD_REOPEN_MEMBER").has_value();
    if (!Module || !File ||
        (!llvm::sys::Process::GetEnv("UECLING_METHOD_PLAIN") &&
         !uecling::reload::transfer(CI, *Module, Patch, *File))) {
      CI.getDiagnostics().Report(CI.getDiagnostics().getCustomDiagID(
          DiagnosticsEngine::Error,
          "unsupported incremental method or incomplete input proof"));
      return;
    }
    auto Out = CI.createDefaultOutputFile(true, getCurrentFile(), "obj");
    if (!Out)
      return;
    clang::emitBackendOutput(CI, CI.getCodeGenOpts(),
                             CI.getTarget().getDataLayoutString(), Module.get(),
                             clang::Backend_EmitObj,
                             CI.getVirtualFileSystemPtr(), std::move(Out));
  }

  void ExecuteAction() override {
    auto &CI = getCompilerInstance();
    if (auto Requested =
            llvm::sys::Process::GetEnv("UECLING_METHOD_REOPEN_MEMBER")) {
      bool OK = false;
      {
        llvm::TimeTraceScope T("ReopenMember", *Requested);
        auto Split = llvm::StringRef(*Requested).split("::");
        if (!Split.first.empty() && !Split.second.empty())
          OK = openMember(CI, Split.first, Split.second);
      }
      if (!OK || CI.getDiagnostics().hasErrorOccurred()) {
        CI.getDiagnostics().Report(CI.getDiagnostics().getCustomDiagID(
            DiagnosticsEngine::Error, "no matching serialized method"));
        return;
      }
    }
    CI.getPreprocessor().addPPCallbacks(
        std::make_unique<LineUses>(CI.getSourceManager()));
    EmitLLVMOnlyAction::ExecuteAction();
  }
  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &CI,
                                                 llvm::StringRef In) override {
    auto Code = EmitLLVMOnlyAction::CreateASTConsumer(CI, In);
    if (!Code)
      return nullptr;
    auto Out = llvm::sys::Process::GetEnv("UECLING_METHOD_WRITE_AST");
    auto IndexFile = llvm::sys::Process::GetEnv("UECLING_METHOD_INDEX");
    if (!Out && !IndexFile) {
      if (llvm::sys::Process::GetEnv("UECLING_METHOD_REOPEN_MEMBER"))
        return std::make_unique<SelectMember>(std::move(Code));
      return Code;
    }
    if (!Out) {
      std::vector<std::unique_ptr<ASTConsumer>> Parts;
      Parts.push_back(std::make_unique<MemberIndex>(*IndexFile));
      Parts.push_back(std::move(Code));
      return std::make_unique<MultiplexConsumer>(std::move(Parts));
    }
    std::error_code EC;
    auto OS = std::make_unique<llvm::raw_fd_ostream>(*Out, EC);
    if (EC)
      return nullptr;
    auto Buffer = std::make_shared<PCHBuffer>();
    std::vector<std::unique_ptr<ASTConsumer>> Consumers;
    if (auto Path = llvm::sys::Process::GetEnv("UECLING_METHOD_INDEX"))
      Consumers.push_back(std::make_unique<MemberIndex>(*Path));
    Consumers.push_back(std::make_unique<PCHGenerator>(
        CI.getPreprocessor(), CI.getModuleCache(), *Out, "", Buffer,
        CI.getCodeGenOpts(), CI.getFrontendOpts().ModuleFileExtensions));
    Consumers.push_back(CI.getPCHContainerWriter().CreatePCHContainerGenerator(
        CI, In.str(), *Out, std::move(OS), Buffer));
    Consumers.push_back(std::move(Code));
    return std::make_unique<MultiplexConsumer>(std::move(Consumers));
  }
};

int main(int argc, const char **argv) {
  llvm::InitializeNativeTarget();
  llvm::InitializeNativeTargetAsmPrinter();
  llvm::InitializeNativeTargetAsmParser();
  DiagnosticOptions Opt;
  if (llvm::sys::Process::GetEnv("UECLING_METHOD_EDITED_SOURCE"))
    Opt.ShowPresumedLoc = true;
  TextDiagnosticPrinter Messages(llvm::errs(), Opt);
  llvm::BumpPtrAllocator Alloc;
  llvm::StringSaver Saver(Alloc);
  llvm::SmallVector<const char *, 256> Args;
  if (argc == 2 && argv[1][0] == '@') {
    auto Mem = llvm::MemoryBuffer::getFile(argv[1] + 1);
    if (!Mem)
      return 4;
    llvm::cl::TokenizeWindowsCommandLine((*Mem)->getBuffer(), Saver, Args);
  } else
    Args.append(argv + 1, argv + argc);
  auto Plan = fileInvocation(Args, Messages);
  if (!Plan || Plan->getFrontendOpts().ProgramAction != frontend::EmitObj ||
      Plan->getFrontendOpts().OutputFile.empty() ||
      !Plan->getLangOpts().CPlusPlus || Plan->getLangOpts().CXXExceptions ||
      Plan->getCodeGenOpts().OptimizationLevel != 0)
    return 2;
  auto Timed = llvm::sys::Process::GetEnv("UECLING_METHOD_TRACE_AST");
  if (Timed)
    llvm::timeTraceProfilerInitialize(
        std::atoi(llvm::sys::Process::GetEnv("UECLING_METHOD_TRACE_US")
                      .value_or("0")
                      .c_str()),
        "Seed", false);
  auto Output = Plan->getFrontendOpts().OutputFile;
  bool Capture = llvm::sys::Process::GetEnv("UECLING_METHOD_CAPTURE").has_value();
  uecling::trace::Record Log;
  uecling::prefix::Observed Seen;
  auto FS = llvm::vfs::getRealFileSystem();
  if (Capture) {
    FS = llvm::makeIntrusiveRefCnt<uecling::prefix::Files>(FS, Seen);
    FS = llvm::makeIntrusiveRefCnt<uecling::trace::Files>(FS, Log);
  }
  CompilerInstance CI(std::move(Plan), fileContainers());
  CI.createVirtualFileSystem(FS, &Messages);
  CI.createDiagnostics(&Messages, false);
  MethodAction Act;
  bool OK = CI.ExecuteAction(Act) && !CI.getDiagnostics().hasErrorOccurred();
  if (Capture && OK && !Seen.freeze(Log, Output)) {
    llvm::errs() << "reject incomplete input receipt\n";
    return 5;
  }
  if (Timed) {
    if (auto Err = llvm::timeTraceProfilerWrite(*Timed, "")) {
      llvm::consumeError(std::move(Err));
      return 3;
    }
    llvm::timeTraceProfilerCleanup();
  }
  return OK ? 0 : 1;
}
