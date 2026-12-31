// One parse per authored header. Avoid traversing every declaration in UE's
// imported PCMs just to find a handful of top-level reflected records.
#include "clang/AST/ASTConsumer.h"
#include "clang/AST/DeclCXX.h"
#include "clang/CodeGen/ObjectFilePCHContainerWriter.h"
#include "clang/Driver/CreateInvocationFromArgs.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/FrontendAction.h"
#include "clang/Serialization/ObjectFilePCHContainerReader.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/Allocator.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/StringSaver.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"

namespace {
class ScriptRecords final : public clang::ASTConsumer {
  const llvm::StringSet<> &Names;
  llvm::SmallVector<const clang::CXXRecordDecl *, 8> Records;

public:
  explicit ScriptRecords(const llvm::StringSet<> &Names) : Names(Names) {}

  bool HandleTopLevelDecl(clang::DeclGroupRef Group) override {
    for (auto *Decl : Group) {
      const auto *Record = llvm::dyn_cast<clang::CXXRecordDecl>(Decl);
      if (Record && Record->isCompleteDefinition() && Record->getIdentifier() &&
          !Record->isFromASTFile() && Names.contains(Record->getName()))
        Records.push_back(Record);
    }
    return true;
  }

  void HandleTranslationUnit(clang::ASTContext &) override {
    // Python still validates paths, source offsets, signatures and uniqueness.
    for (const auto *Record : Records) {
      Record->dump(llvm::outs(), /*Deserialize=*/false, clang::ADOF_JSON);
      llvm::outs() << '\n';
    }
  }
};

class ScriptAction final : public clang::ASTFrontendAction {
  llvm::StringSet<> Names;

public:
  ScriptAction(int Count, char **Values) {
    for (int I = 0; I < Count; ++I)
      Names.insert(Values[I]);
  }

  std::unique_ptr<clang::ASTConsumer>
  CreateASTConsumer(clang::CompilerInstance &, llvm::StringRef) override {
    return std::make_unique<ScriptRecords>(Names);
  }
};
} // namespace

int RunTypedAst(const char *ResponsePath, int Count, char **Values) {
  auto Response = llvm::MemoryBuffer::getFile(ResponsePath);
  if (!Response || !Count)
    return 2;
  llvm::BumpPtrAllocator Arena;
  llvm::StringSaver Saver(Arena);
  llvm::SmallVector<const char *, 128> Args;
  llvm::cl::TokenizeWindowsCommandLine((*Response)->getBuffer(), Saver, Args);
  if (Args.empty() || llvm::StringRef(Args.front()) != "clang")
    return 2;
  llvm::InitializeNativeTarget();
  llvm::InitializeNativeTargetAsmPrinter();
  llvm::InitializeNativeTargetAsmParser();
  auto Invocation = clang::createInvocation(Args);
  if (!Invocation || Invocation->getFrontendOpts().Inputs.size() != 1 ||
      Invocation->getFrontendOpts().ProgramAction != clang::frontend::ParseSyntaxOnly) {
    llvm::errs() << "Expected one syntax-only script discovery input.\n";
    return 2;
  }
  auto Ops = std::make_shared<clang::PCHContainerOperations>();
  Ops->registerReader(std::make_unique<clang::ObjectFilePCHContainerReader>());
  Ops->registerWriter(std::make_unique<clang::ObjectFilePCHContainerWriter>());
  clang::CompilerInstance Compiler(std::move(Invocation), std::move(Ops));
  Compiler.createVirtualFileSystem();
  Compiler.createDiagnostics();
  ScriptAction Action(Count, Values);
  return Compiler.ExecuteAction(Action) ? 0 : 1;
}
