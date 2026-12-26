#include "ScriptReload.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/ODRHash.h"
#include "clang/AST/RecordLayout.h"
#include "clang/Lex/Lexer.h"
#include "clang/Basic/SourceManager.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/raw_ostream.h"

namespace uecling::reload {
using namespace clang;
using llvm::StringRef;
namespace json = llvm::json;
using std::string;
namespace {
// One foreground TU per child. A suspended parent must read this only after
// the child's request has supplied its actual output directory.
thread_local Session *Current = nullptr;

string filePath(StringRef Name) {
  llvm::SmallString<256> Path(Name);
  llvm::sys::path::remove_dots(Path, true);
  return llvm::sys::path::convert_to_slash(Path);
}

struct Layouts {
  ASTContext &C;
  const SourceManager &SM;
  StringRef Root;
  json::Array Rows, Cuts;
  bool Complete = true;

  string authored(SourceLocation At) const {
    if (At.isInvalid())
      return {};
    auto File = SM.getFileEntryRefForID(SM.getFileID(SM.getExpansionLoc(At)));
    if (!File)
      return {};
    auto Path = filePath(File->getName());
    return StringRef(Path).starts_with_insensitive(Root) ? Path : string();
  }

  string type(QualType T) const {
    return T.getCanonicalType().getAsString(C.getPrintingPolicy());
  }

  void add(const CXXRecordDecl *R, StringRef Path) {
    if (!R->isCompleteDefinition() || R->isImplicit() || R->isLambda())
      return;
    // Never instantiate a template or traverse the engine's module graph
    // just to produce reload evidence. Unsupported layouts stay conservative.
    if (R->isInvalidDecl() || R->isDependentContext() || !R->getIdentifier() ||
        isa<ClassTemplateSpecializationDecl>(R) || R->isUnion() || R->getNumVBases()) {
      Complete = false;
      return;
    }
    const auto &L = C.getASTRecordLayout(R);
    json::Array Bases, Fields, Methods;
    for (const auto &B : R->bases()) {
      auto *Base = B.getType()->getAsCXXRecordDecl();
      if (!Base) {
        Complete = false;
        return;
      }
      Bases.emplace_back(json::Object{{"type", type(B.getType())},
          {"offset", L.getBaseClassOffset(Base).getQuantity()}, {"access", int(B.getAccessSpecifier())}});
    }
    for (const auto *F : R->fields()) {
      auto T = F->getType();
      if (T->isIncompleteType() || T->isDependentType() || T->isVariablyModifiedType() ||
          !F->getIdentifier() || T->isReferenceType()) {
        Complete = false;
        return;
      }
      auto Info = C.getTypeInfo(T);
      json::Object Field{{"name", F->getName().str()}, {"type", type(T)},
          {"bits", Info.Width}, {"align", Info.Align},
          {"offset", L.getFieldOffset(F->getFieldIndex())}, {"access", int(F->getAccess())}};
      if (F->isBitField())
        Field["width"] = F->getBitWidthValue();
      auto Begin = F->getBeginLoc(), Name = F->getLocation(), End = F->getEndLoc();
      // A literal initializer such as TEXT("...") ends in a macro. Keep
      // the declaration and identifier physical, and record the complete
      // invocation through its closing token, never a macro spelling file.
      if (End.isMacroID() && F->hasInClassInitializer())
        End = SM.getExpansionRange(End).getEnd();
      if (Begin.isFileID() && Name.isFileID() && End.isFileID() &&
          SM.getFileID(Begin) == SM.getFileID(Name) && SM.getFileID(Name) == SM.getFileID(End)) {
        Field["begin"] = SM.getFileOffset(Begin);
        Field["loc"] = SM.getFileOffset(Name);
        Field["end"] = SM.getFileOffset(End);
        auto After = Lexer::getLocForEndOfToken(End, 0, SM, C.getLangOpts());
        if (After.isFileID() && SM.getFileID(End) == SM.getFileID(After))
          Field["after"] = SM.getFileOffset(After);
      }
      if (const auto *Nested = T->getAsCXXRecordDecl()) {
        Field["record"] = Nested->getQualifiedNameAsString();
        const auto *Definition = Nested->getDefinition();
        Field["record_file"] = authored(Definition ? Definition->getLocation() : Nested->getLocation());
      } else if (T->isIntegerType() && !T->isEnumeralType())
        Field["storage"] = T->isBooleanType() ? "bool" : T->isSignedIntegerType() ? "signed" : "unsigned";
      else if (T->isRealFloatingType())
        Field["storage"] = "real";
      Fields.emplace_back(std::move(Field));
    }
    for (const CXXMethodDecl *M : R->methods()) {
      if (M->isImplicit())
        continue;
      std::string Signature = type(M->getType());
      // Clang computes an unwritten destructor exception spec lazily. Both
      // generated and authored destructors may be defined in only one TU.
      // Keep the same declaration in other TUs, retaining ODR, overrides,
      // virtual status and all explicitly written specifications.
      if (isa<CXXDestructorDecl>(M) &&
          M->getExceptionSpecSourceRange().isInvalid() &&
          (Signature == "void ()" || Signature == "void () noexcept"))
        Signature = "void () <implicit-exception-spec>";
      Methods.emplace_back(json::Object{{"name", M->getNameAsString()}, {"type", Signature},
          {"virtual", M->isVirtual()}, {"pure", M->isPureVirtual()}, {"static", M->isStatic()},
          {"access", int(M->getAccess())}, {"overrides", M->size_overridden_methods()}});
    }
    ODRHash Hash;
    Hash.AddCXXRecordDecl(R);
    Rows.emplace_back(json::Object{
        {"name", R->getQualifiedNameAsString()}, {"file", Path.str()}, {"odr", Hash.CalculateHash()},
        {"size", L.getSize().getQuantity()}, {"data", L.getDataSize().getQuantity()},
        {"alignment", L.getAlignment().getQuantity()}, {"vfptr", L.hasOwnVFPtr()},
        {"vbptr", L.hasOwnVBPtr()}, {"bases", std::move(Bases)}, {"fields", std::move(Fields)},
        {"methods", std::move(Methods)}, {"trivial", R->isTriviallyCopyable()},
        {"trivial_destructor", R->hasTrivialDestructor()}});
    visit(R);
  }

  void visit(const DeclContext *Scope) {
    for (const Decl *D : Scope->noload_decls()) {
      if (D->isImplicit() || D->isFromASTFile())
        continue;
      if (auto *F = dyn_cast<FunctionDecl>(D)) {
        auto Start = F->getBeginLoc();
        if (Scope->isTranslationUnit() && F->doesThisDeclarationHaveABody() && Start.isFileID() &&
            SM.isWrittenInMainFile(Start) && !F->isTemplated() && !F->isInvalidDecl())
          Cuts.emplace_back(SM.getFileOffset(Start));
        continue;
      }
      if (!isa<CXXRecordDecl, NamespaceDecl, LinkageSpecDecl, ClassTemplateDecl>(D))
        continue;
      string Path = authored(D->getLocation());
      if (Path.empty())
        continue;
      if (auto *R = dyn_cast<CXXRecordDecl>(D))
        add(R, Path);
      else if (!isa<ClassTemplateDecl>(D))
        visit(cast<DeclContext>(D));
      // Uninstantiated helper templates have no concrete storage. By-value
      // uses still require their own resolved layout before migration.
    }
  }
};
} // namespace

Session::Session(StringRef Path, const string *Child) : Output(Path), ChildOutput(Child) {
  Current = this;
}
Session::~Session() { Current = nullptr; }

void process(ASTContext &C, CodeGenerator &Gen, llvm::Module &M, bool Optimized) {
  if (!Current || C.getDiagnostics().hasErrorOccurred() || !C.getLangOpts().CPlusPlus)
    return;
  StringRef Out = Current->ChildOutput ? StringRef(*Current->ChildOutput) : Current->Output;
  if (Out.empty())
    return;
  auto Dir = llvm::sys::path::parent_path(Out);
  auto Buffer = llvm::MemoryBuffer::getFile(Dir + "/reload.request");
  if (!Buffer || (*Buffer)->getBufferSize() > 16 * 1024 * 1024)
    return;
  auto Input = json::parse((*Buffer)->getBuffer());
  if (!Input) {
    llvm::consumeError(Input.takeError());
    return;
  }
  auto *Request = Input->getAsObject();
  if (!Request || Request->getInteger("version") != 1)
    return;
  auto Root = Request->getString("root");
  const auto &SM = C.getSourceManager();
  auto Main = SM.getFileEntryRefForID(SM.getMainFileID());
  if (!Main || !Root || Root->size() < 4 || !Root->ends_with("/"))
    return;
  string Source = filePath(Main->getName());
  if (!json::isUTF8(Source))
    return;
  auto Data = SM.getBufferData(SM.getMainFileID());
  Layouts Info{C, SM, *Root};
  Info.visit(C.getTranslationUnitDecl());
  json::Object Report{{"version", 1}, {"source", Source},
      {"digest", llvm::toHex(llvm::SHA256::hash(llvm::arrayRefFromStringRef(Data)), true)},
      {"cuts", std::move(Info.Cuts)}, {"records", std::move(Info.Rows)}, {"complete", Info.Complete}};
  if (Request->getBoolean("functions").value_or(false) && StringRef(Source).starts_with_insensitive(*Root)) {
    if (Optimized)
      Report["skipped"] = "optimized";
    else
      functions(C, Gen, M, *Request, Report);
  }
  std::error_code EC;
  llvm::raw_fd_ostream File((Dir + "/reload.json").str(), EC);
  if (!EC) {
    File << json::Value(std::move(Report)) << '\n';
    File.close();
    if (!File.has_error())
      return;
    File.clear_error();
  }
  // A partial object can only be consumed with its matching receipt.
  auto &Diags = C.getDiagnostics();
  Diags.Report(Diags.getCustomDiagID(DiagnosticsEngine::Error, "cannot write the script layout receipt"));
}
} // namespace uecling::reload
