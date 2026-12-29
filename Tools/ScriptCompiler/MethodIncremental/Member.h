#pragma once
#include "clang/AST/RecordLayout.h"
#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/Preprocessor.h"

namespace uecling::methods {
using namespace clang;
// Shifts in the displayed source are safe only if they do not move a
// line-dependent expansion. Ordinary multiline body edits need not perturb
// unrelated object files.
struct LineUses final : PPCallbacks {
  SourceManager &SM;
  bool Sensitive = false, OriginalLocation = false;
  explicit LineUses(SourceManager &S) : SM(S) {}
  void MacroExpands(const Token &Tok, const MacroDefinition &,
                    clang::SourceRange R, const MacroArgs *) override {
    const auto L = SM.getExpansionLoc(R.getBegin());
    if (!L.isValid() || !SM.isWrittenInMainFile(L) || !Tok.getIdentifierInfo())
      return;
    auto Name = Tok.getIdentifierInfo()->getName();
    if (Name == "__LINE__" || Name == "__COUNTER__" ||
        Name == "__TIMESTAMP__" || Name == "__DATE__" || Name == "__TIME__" ||
        Name == "__FILE__" || Name == "__BASE_FILE__" ||
        Name == "__FILE_NAME__" || Name == "__INCLUDE_LEVEL__") {
      if (!OriginalLocation || (Name != "__FILE__" && Name != "__LINE__"))
        Sensitive = true;
      llvm::errs() << "source-sensitive " << Name << " "
                   << SM.getSpellingLineNumber(L) << "\n";
    }
  }
};

// A restricted C++ frontend probe for method-only edits. Never mutate a
// shared AST. The inherited definition is removed in this new invocation only.
static bool openMember(CompilerInstance &CI, llvm::StringRef Owner,
                       llvm::StringRef Member, bool Imported = true) {
  ASTContext &C = CI.getASTContext();
  if (Imported && !C.getExternalSource())
    return false;
  auto Result = C.getTranslationUnitDecl()->lookup(&C.Idents.get(Owner));
  CXXRecordDecl *Record = nullptr;
  for (NamedDecl *ND : Result) {
    auto *RD = dyn_cast<CXXRecordDecl>(ND);
    if (!RD || RD->isFromASTFile() != Imported || !RD->hasDefinition())
      return false;
    if (Record && Record != RD->getDefinition())
      return false;
    Record = RD->getDefinition();
  }
  if (!Record || !Record->getDeclContext()->isTranslationUnit())
    return false;
  auto M = Record->lookup(&C.Idents.get(Member));
  if (!M.isSingleResult())
    return false;
  auto *D = dyn_cast<CXXMethodDecl>(M.front());
  if (!D || D->isFromASTFile() != Imported || !D->doesThisDeclarationHaveABody() ||
      D->isStatic() || D->isVirtual() || !D->isConst() || D->isConstexpr() ||
      D->isLateTemplateParsed() || D->getNumParams() != 0 ||
      D->getTemplatedKind() != FunctionDecl::TK_NonTemplate ||
      D->getPreviousDecl() || D->isDeleted() || D->isDefaulted() ||
      !D->isInlined())
    return false;
  const auto &Layout = C.getASTRecordLayout(Record);
  llvm::errs() << "method " << D->getQualifiedNameAsString()
               << " type=" << D->getType().getAsString()
               << " layout=" << Layout.getSize().getQuantity() << "/"
               << Layout.getAlignment().getQuantity() << "\n";
  D->setBody(nullptr);
  return !D->isThisDeclarationADefinition();
}
} // namespace uecling::methods
