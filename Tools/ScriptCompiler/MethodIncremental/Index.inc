// A write-only consumer on V1. Do not walk all declarations in the UE modules.
#include "clang/AST/Stmt.h"
#include "clang/Lex/Lexer.h"
class MemberIndex final : public ASTConsumer {
  std::string Path;
  std::string Contents;

public:
  explicit MemberIndex(std::string Path) : Path(std::move(Path)) {}
  bool HandleTopLevelDecl(DeclGroupRef G) override {
    for (auto *D : G) {
      const auto *R = dyn_cast<CXXRecordDecl>(D);
      if (!R || !R->isCompleteDefinition() || R->isFromASTFile() ||
          !R->getIdentifier() || !R->getDeclContext()->isTranslationUnit() ||
          R->isDependentType() || R->isImplicit())
        continue;
      auto &Ctx = R->getASTContext();
      auto &SM = Ctx.getSourceManager();
      auto InMain = [&](SourceLocation L) {
        return L.isValid() && L.isFileID() && SM.isWrittenInMainFile(L);
      };
      if (!InMain(R->getLocation()))
        continue;
      // A replay point is valid only at a complete, directly written record.
      // The caller validates the following semicolon and conditional balance.
      auto End = R->getBraceRange().getEnd();
      if (InMain(End)) {
        llvm::errs() << "record-boundary " << R->getName() << " "
                     << SM.getFileOffset(R->getLocation()) << " "
                     << SM.getFileOffset(End) << "\n";
      }
      for (const auto *M : R->methods()) {
        if (M->isImplicit() || M->isStatic() || M->isVirtual() ||
            M->isConstexpr() || !M->getIdentifier() || M->isDeleted() ||
            M->isDefaulted() || !M->isConst() || M->getNumParams() ||
            M->getTemplatedKind() != FunctionDecl::TK_NonTemplate ||
            !M->isInlined() || !M->doesThisDeclarationHaveABody() ||
            M->getPreviousDecl() || M->isLateTemplateParsed())
          continue;
        const auto *Body = dyn_cast_if_present<CompoundStmt>(M->getBody());
        if (!Body || !InMain(M->getBeginLoc()) || !InMain(M->getLocation()) ||
            !InMain(Body->getLBracLoc()) || !InMain(Body->getRBracLoc()))
          continue;
        auto Limit = Lexer::getLocForEndOfToken(Body->getRBracLoc(), 0, SM,
                                                Ctx.getLangOpts());
        if (!InMain(Limit))
          continue;
        auto Start = M->getBeginLoc();
        llvm::raw_string_ostream OS(Contents);
        OS << R->getName() << "\t" << M->getName() << "\t"
           << SM.getFileOffset(Start) << "\t"
           << SM.getFileOffset(M->getLocation()) << "\t"
           << SM.getFileOffset(Body->getLBracLoc()) << "\t"
           << SM.getFileOffset(Limit) << "\t" << SM.getSpellingLineNumber(Start)
           << "\t" << M->getType().getAsString() << "\n";
      }
    }
    return true;
  }
  void HandleTranslationUnit(ASTContext &C) override {
    std::error_code EC;
    llvm::raw_fd_ostream Out(Path, EC);
    if (!EC) {
      Out << Contents;
      Out.close();
    }
    if (EC || Out.has_error()) {
      Out.clear_error();
      auto &Diags = C.getDiagnostics();
      Diags.Report(Diags.getCustomDiagID(DiagnosticsEngine::Error,
                                         "could not write method ranges"));
    }
  }
};
