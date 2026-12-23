#include "PcmCompanions.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/RecordLayout.h"
#include "clang/Basic/Module.h"
#include "llvm/IR/Function.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include <map>
#include <memory>
#include <set>

namespace uecling::pcm {
using namespace clang;
using llvm::StringRef;
using std::string;

namespace {
struct Job {
  bool LearnTypes = false, LearnMethods = false;
  string Receipt;
  std::set<string> Names, Types, Methods, Provide, Replies;
  std::map<string, string> Layouts;
};

// Each child compiles one main file on one thread. Never serialize Clang pointers.
thread_local Job *Current = nullptr;

string key(const RecordDecl *D, bool Implicit) {
  if (!D || !D->isFromASTFile() || !D->isCompleteDefinition() ||
      !D->getIdentifier() || !D->isExternallyVisible())
    return {};
  const auto *M = D->getOwningModule();
  if (!M || !StringRef(M->Name).starts_with("UE") || !M->getASTFile())
    return {};
  if (Implicit) {
    const auto *T = dyn_cast<ClassTemplateSpecializationDecl>(D);
    if (!T || T->getSpecializationKind() != TSK_ImplicitInstantiation ||
        T->field_empty() || !(*T->field_begin())->isFromASTFile() ||
        !T->getSpecializedTemplate()->isFromASTFile())
      return {};
  }
  auto Policy = D->getASTContext().getPrintingPolicy();
  Policy.SuppressTagKeyword = true;
  Policy.SuppressScope = false;
  string Name;
  llvm::raw_string_ostream Out(Name);
  D->getNameForDiagnostic(Out, Policy, true);
  if (Name.find_first_of("\n\r\t") != string::npos)
    return {};
  return M->getFullModuleName() + "\t" + M->getASTFile()->getName().str() + "\t" + Name;
}

// Measure the declaration already being emitted. Do not instantiate unobserved types.
void describe(const RecordDecl *D, unsigned Depth = 0) {
  if (!D || Depth > 4)
    return;
  auto ID = key(D, false);
  if (ID.empty() || Current->Layouts.count(ID))
    return;
  auto &Ctx = D->getASTContext();
  const auto &Layout = Ctx.getASTRecordLayout(D);
  auto &Text = Current->Layouts[ID];
  llvm::raw_string_ostream Out(Text);
  Out << Layout.getSize().getQuantity() << '\t' << Layout.getAlignment().getQuantity();
  unsigned Index = 0;
  for (auto *F : D->fields()) {
    auto Type = Ctx.getBaseElementType(F->getType());
    auto *Record = Type->getAsCXXRecordDecl();
    auto *Def = Record ? Record->getDefinition() : nullptr;
    Out << '\t' << F->getNameAsString() << ':' << Layout.getFieldOffset(Index++)
        << ':' << F->isFromASTFile() << ':';
    if (Def && Def->getOwningModule() == D->getOwningModule()) {
      auto Child = key(Def, false);
      if (!Child.empty()) {
        Out << StringRef(Child).rsplit('\t').second;
        describe(Def, Depth + 1);
      }
    }
  }
}

bool requested(const RecordDecl *RD) {
  return Current && RD && RD->getIdentifier() &&
         Current->Names.count(RD->getIdentifier()->getName().str());
}
} // namespace

Session::Session(StringRef Output) {
  auto Input = llvm::MemoryBuffer::getFile((Output + ".pcm-request").str(), false, false);
  if (!Input || (*Input)->getBufferSize() > 1024 * 1024)
    return;
  auto Line = (*Input)->getBuffer().split('\n');
  if (Line.first != "UEPCM1")
    return;
  auto State = std::make_unique<Job>();
  State->Receipt = (Output + ".pcm-receipt").str();
  while (!Line.second.empty()) {
    Line = Line.second.split('\n');
    auto [Op, ID] = Line.first.split('\t');
    if (Op == "types")
      State->LearnTypes = true;
    else if (Op == "methods")
      State->LearnMethods = true;
    else if (Op == "M")
      State->Methods.insert(ID.str());
    else if (Op == "T" || Op == "P") {
      (Op == "T" ? State->Types : State->Provide).insert(ID.str());
      auto Name = ID.rsplit('\t').second.split('<').first;
      State->Names.insert(Name.substr(Name.rfind(':') == StringRef::npos ? 0 : Name.rfind(':') + 1).str());
    } else
      return;
  }
  Current = State.release();
}

Session::~Session() {
  delete Current;
  Current = nullptr;
}

void Session::finish() {
  if (!Current)
    return;
  std::error_code EC;
  llvm::raw_fd_ostream Out(Current->Receipt, EC, llvm::sys::fs::OF_None);
  if (EC)
    return;
  Out << "UEPCM1\n";
  for (const auto &[ID, Text] : Current->Layouts)
    Out << "D\t" << ID << '\t' << Text << '\n';
  for (const auto &Row : Current->Replies)
    Out << Row << '\n';
  Out << "OK\n";
  Out.close();
  Out.clear_error(); // The driver requires a complete receipt before accepting any abbreviation.
}

bool takeType(const RecordDecl *RD) {
  if (!requested(RD) || Current->Types.empty())
    return false;
  auto ID = key(RD, true);
  if (!Current->Types.count(ID))
    return false;
  describe(RD);
  Current->Replies.insert("T\t" + ID);
  return true;
}

bool provideType(const RecordDecl *RD) {
  // The helper also needs nested, non-template records, for example
  // TSizedHeapAllocator<32>::ForAnyElementType. Only the consumer's simple
  // template roots are eligible for the fast identifier prefilter.
  return Current && !Current->Provide.empty() && Current->Provide.count(key(RD, false));
}

void observeDefinition(const RecordDecl *RD) {
  if (!Current || (!Current->LearnTypes && !provideType(RD)))
    return;
  auto ID = key(RD, Current->LearnTypes);
  if (!ID.empty()) {
    describe(RD);
    Current->Replies.insert("R\t" + ID);
  }
}

// Only an unoptimized, implicitly instantiated, discardable definition can
// be provided by another object. Always leave explicit specializations alone.
bool takeMethod(const Decl *D, const llvm::GlobalValue *GV) {
  if (!Current || (!Current->LearnMethods && Current->Methods.empty()) ||
      !GV || !GV->isDeclaration() || !GV->hasExternalLinkage() || !llvm::isa<llvm::Function>(GV))
    return false;
  const auto *F = dyn_cast<CXXMethodDecl>(D);
  if (!F || F->isVirtual() || F->isStatic() || F->isDeleted() || F->isImplicit() ||
      F->isVariadic() || F->isConstexpr() || F->isVolatile() || F->getRefQualifier() != RQ_None ||
      F->getAccess() != AS_public || F->getPrimaryTemplate() || isa<CXXDestructorDecl>(F) ||
      (!F->getIdentifier() && !isa<CXXConstructorDecl>(F)) ||
      F->hasAttr<DLLImportAttr>() || F->hasAttr<DLLExportAttr>() ||
      F->hasAttr<AlwaysInlineAttr>() || F->hasAttr<UsedAttr>() ||
      F->getTemplateSpecializationKind() != TSK_ImplicitInstantiation ||
      F->getASTContext().GetGVALinkageForFunction(F) != GVA_DiscardableODR)
    return false;
  auto *Parent = dyn_cast<ClassTemplateSpecializationDecl>(F->getParent());
  if (!Parent || key(Parent, true).empty())
    return false;
  auto *Owner = Parent->getOwningModule();
  auto *Pattern = F->getTemplateInstantiationPattern();
  if (Owner->getFullModuleName() != "UECore" || !Pattern ||
      !Pattern->isFromASTFile() || Pattern->getOwningModule() != Owner)
    return false;
  auto ID = "UECore\t" + Owner->getASTFile()->getName().str() + "\t" + GV->getName().str();
  if (Current->Methods.count(ID)) {
    Current->Replies.insert("M\t" + ID);
    return true;
  }
  if (Current->LearnMethods)
    Current->Replies.insert("F\t" + ID);
  return false;
}
} // namespace uecling::pcm
