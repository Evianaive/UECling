// Optional Win64 method replay. One session covers one class in one validated
// translation unit. The original DLL is the only owner of the base resolver.
#pragma once
#include "Member.h"
#include "Methods.inc"
#include "Companion.inc"
#include "clang/AST/Attr.h"
#include "clang/Frontend/MultiplexConsumer.h"
#include "clang/Sema/Sema.h"
#include "clang/Sema/SemaConsumer.h"
#include "clang/Sema/TemplateInstCallback.h"
#include "llvm/Support/FileSystem.h"

namespace uecling::methods {
using namespace clang;
#include "Index.inc"

// Count only instantiations that occur *after* the child resumes. Counts guide
// scheduling. They are never evidence that two instantiations are equivalent.
struct Instantiations final : TemplateInstantiationCallback {
  unsigned &Count;
  explicit Instantiations(unsigned &Count) : Count(Count) {}
  using Context = Sema::CodeSynthesisContext;
  void initialize(const Sema &) override {}
  void atTemplateBegin(const Sema &, const Context &C) override {
    if (C.Kind == Context::TemplateInstantiation)
      ++Count;
  }
  void atTemplateEnd(const Sema &, const Context &) override {}
  void finalize(const Sema &) override {}
};

// Only expose plain positive int literals below built-in operators in the
// final return expression. Never walk into calls, macros, template arguments,
// initializers, user conversions, constexpr conditions or overloaded operators.
static void recordOperands(const Expr *E, const SourceManager &SM, unsigned Start,
                           std::vector<std::pair<unsigned, unsigned>> &Out) {
  if (!E || E->getBeginLoc().isMacroID() || E->getEndLoc().isMacroID())
    return;
  if (auto *B = dyn_cast<BinaryOperator>(E)) {
    if (!B->isComparisonOp() && !B->isAdditiveOp() && !B->isLogicalOp())
      return;
    recordOperands(B->getLHS(), SM, Start, Out);
    recordOperands(B->getRHS(), SM, Start, Out);
  } else if (auto *P = dyn_cast<ParenExpr>(E))
    recordOperands(P->getSubExpr(), SM, Start, Out);
  else if (auto *I = dyn_cast<IntegerLiteral>(E)) {
    auto L = I->getLocation();
    if (!L.isFileID() || !SM.isWrittenInMainFile(L) || !I->getType()->isSpecificBuiltinType(BuiltinType::Int))
      return;
    auto Token = Lexer::getSourceText(CharSourceRange::getTokenRange(I->getSourceRange()), SM, LangOptions{});
    if (SM.getFileOffset(L) >= Start && !Token.empty() && Token[0] != '0' &&
        Token.size() <= 9 && Token.find_first_not_of("0123456789") == llvm::StringRef::npos)
      Out.emplace_back(SM.getFileOffset(L) - Start, unsigned(Token.size()));
  }
}

class HotAction final : public prefix::Suspension<EmitLLVMOnlyAction> {
  using Base = prefix::Suspension<EmitLLVMOnlyAction>;
  llvm::SmallVectorImpl<char> &Bytes;
  std::string Contract;
  std::unique_ptr<llvm::Module> Frozen;
  std::unique_ptr<MemberIndex> Index;
  reload::MethodEdit Edit;
  unsigned Delivered = 0, Count = 0;
  LineUses *Macros = nullptr;
  std::vector<std::pair<unsigned, unsigned>> Operands;

  class Consumer final : public MultiplexConsumer {
    HotAction &Owner;
  public:
    Consumer(HotAction &A, std::vector<std::unique_ptr<ASTConsumer>> Consumers)
        : MultiplexConsumer(std::move(Consumers)), Owner(A) {}
    bool HandleTopLevelDecl(DeclGroupRef G) override {
      if (Owner.Index && !Owner.Index->HandleTopLevelDecl(G))
        return false;
      if (!Owner.Edit.Name.empty()) {
        for (auto *D : G) {
          auto *F = dyn_cast<CXXMethodDecl>(D);
          if (!F || F->getQualifiedNameAsString() != Owner.Edit.Name ||
              !F->isThisDeclarationADefinition())
            continue;
          ++Owner.Delivered;
          auto &C = F->getASTContext();
          F->addAttr(UsedAttr::CreateImplicit(C));
          const auto &SM = C.getSourceManager();
          auto *Body = dyn_cast_or_null<CompoundStmt>(F->getBody());
          if (Body && !Body->body_empty() && Body->getLBracLoc().isFileID() &&
              SM.isWrittenInMainFile(Body->getLBracLoc()))
            if (auto *R = dyn_cast<ReturnStmt>(Body->body_back()))
              recordOperands(R->getRetValue(), SM, SM.getFileOffset(Body->getLBracLoc()), Owner.Operands);
        }
      }
      return MultiplexConsumer::HandleTopLevelDecl(G);
    }
  };

  std::unique_ptr<ASTConsumer> CreateASTConsumer(CompilerInstance &CI, llvm::StringRef Input) override {
    auto Code = EmitLLVMOnlyAction::CreateASTConsumer(CI, Input);
    if (!Code)
      return {};
    std::vector<std::unique_ptr<ASTConsumer>> Consumers;
    Consumers.push_back(std::move(Code));
    return std::make_unique<Consumer>(*this, std::move(Consumers));
  }

  bool BeginSourceFileAction(CompilerInstance &CI) override {
    if (!Base::BeginSourceFileAction(CI))
      return false;
    auto Uses = std::make_unique<LineUses>(CI.getSourceManager());
    Macros = Uses.get();
    CI.getPreprocessor().addPPCallbacks(std::move(Uses));
    return true;
  }

  bool prepare(CompilerInstance &CI) override {
    auto *G = getCodeGenerator();
    if (!CI.hasSema() || !G || !CI.getSema().CurContext ||
        !CI.getSema().CurContext->isTranslationUnit() || CI.getLangOpts().CXXExceptions ||
        CI.getCodeGenOpts().OptimizationLevel != 0)
      return false;
    auto &S = CI.getSema();
    S.DefineUsedVTables();
    S.PerformPendingInstantiations(false, false);
    if (CI.getDiagnostics().hasErrorOccurred())
      return false;
    G->HandleTranslationUnit(CI.getASTContext());
    Frozen = G->ReleaseModule();
    if (!Frozen || CI.getDiagnostics().hasErrorOccurred())
      return false;
    Index->HandleTranslationUnit(CI.getASTContext());
    Index.reset();
    // Keep the old IR alive for Clang's deferred references. Do not emit a
    // second base image. Start a clean module for the child.
    G->StartModule(Frozen->getModuleIdentifier(), Frozen->getContext());
    Macros->Sensitive = false;
    // The method fragment uses the original source path and line. CodeView
    // separately points at an immutable copy of this revision.
    Macros->OriginalLocation = true;
    return !CI.getDiagnostics().hasErrorOccurred();
  }

  bool resume(CompilerInstance &CI) override {
    auto In = llvm::MemoryBuffer::getFile(Job.Output + ".intent");
    if (!In || (*In)->getBufferSize() > 65536)
      return false;
    auto [Name, Rest] = (*In)->getBuffer().split('\n');
    auto [Source, Tail] = Rest.split('\n');
    auto [Checksum, Mode] = Tail.split('\n');
    if (Source.empty() || Checksum.size() != 32)
      return false;
    Edit.Name = Name.str();
    Edit.Logical = span::MainPath;
    std::replace(Edit.Logical.begin(), Edit.Logical.end(), '\\', '/');
    Edit.Source = Source.str();
    Edit.Checksum = Checksum.str();
    Edit.Learn = Mode == "learn";
    if (Mode == "reuse") {
      if (!loadCompanion(Job.Output + ".supply", Edit))
        return false;
    } else if (!Edit.Learn && Mode != "plain")
      return false;
    auto [Class, Member] = Name.split("::");
    CI.getSema().TemplateInstCallbacks.push_back(std::make_unique<Instantiations>(Count));
    return !Class.empty() && !Member.empty() && openMember(CI, Class, Member, false);
  }

  bool publish(CompilerInstance &CI) {
    auto M = takeModule();
    if (!M || Delivered != 1 || !Macros || Macros->Sensitive)
      return false;
    std::error_code EC;
    llvm::raw_fd_ostream Log(Job.Output + ".report", EC);
    if (EC)
      return false;
    Edit.Report = &Log;
    bool OK = reload::transfer(CI, *M, true, Contract, &Edit);
    if (OK && Edit.Learn)
      OK = emitCompanion(CI, *M, Edit, Job.Output);
    for (const auto &[Offset, Length] : Operands)
      Log << "operand " << Offset << " " << Length << "\n";
    Log << "instantiations=" << Count << " offered=" << Edit.Offered.size()
        << " hits=" << Edit.Hits << "\n";
    Log.close();
    if (!OK || Log.has_error()) {
      Log.clear_error();
      return false;
    }
    // A method fragment is not a debuggable source. Verify the CodeView
    // checksum against the complete revision, never the synthetic prefix.
    auto Source = llvm::MemoryBuffer::getFile(*Edit.Source);
    if (!Source || (*Source)->getBufferSize() > 64 * 1024 * 1024 ||
        llvm::toHex(llvm::MD5::hash(llvm::arrayRefFromStringRef((*Source)->getBuffer())), true) != *Edit.Checksum)
      return false;
    std::string Native = *Edit.Source;
    std::replace(Native.begin(), Native.end(), '/', '\\');
    llvm::SaveAndRestore<const char *> File(span::MainPath, Native.c_str());
    llvm::SaveAndRestore<const char *> Contents(span::Target, (*Source)->getBufferStart());
    llvm::SaveAndRestore<unsigned> Size(span::MainSize, unsigned((*Source)->getBufferSize()));
    span::DebugFileSeen = false;
    auto Out = std::make_unique<llvm::raw_svector_ostream>(Bytes);
    emitBackendOutput(CI, CI.getCodeGenOpts(), CI.getTarget().getDataLayoutString(),
                      M.get(), Backend_EmitObj, CI.getVirtualFileSystemPtr(), std::move(Out));
    return !CI.getDiagnostics().hasErrorOccurred() && !Bytes.empty();
  }

  void EndSourceFileAction() override {
    EmitLLVMOnlyAction::EndSourceFileAction();
    auto &CI = getCompilerInstance();
    if (CI.getDiagnostics().hasErrorOccurred() || !Job.Accepted)
      return;
    if (!publish(CI))
      CI.getDiagnostics().Report(CI.getDiagnostics().getCustomDiagID(
          DiagnosticsEngine::Error, "method replay not reusable, rebuild this translation unit"));
  }

public:
  HotAction(FilePrefix &Job, trace::Record &Log, prefix::Observed &Seen,
            llvm::StringRef Output, llvm::SmallVectorImpl<char> &Bytes)
      : Base(Job, Log, Seen, Output), Bytes(Bytes), Contract((Output + ".bindings").str()),
        Index(std::make_unique<MemberIndex>((Output + ".methods").str())) {}
};
} // namespace uecling::methods
