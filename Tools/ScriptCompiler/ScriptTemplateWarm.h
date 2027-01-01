// SBP-only prewarming. Learn PCM-local declarations on a complete compile.
// A separate parent replays the same header prefix once, retains its IR and
// instantiates the observed methods in its own Sema. No old script AST, code
// body, pointer or process-specific global DeclID crosses this boundary.
#pragma once
#include "ScriptModuleWarm.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/StmtCXX.h"
#include "clang/Interpreter/Interpreter.h"
#include "clang/Interpreter/PartialTranslationUnit.h"
#include "clang/Sema/Sema.h"
#include "clang/Sema/TemplateInstCallback.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Linker/Linker.h"
#include <map>

namespace uecling::sbp {
namespace templates {
constexpr size_t MaxDecls = 64, MaxPrefix = 32768;
inline bool engine(StringRef Name) {
  return Name == "UECore" || Name == "UECoreUObject" || Name == "UEEngine";
}

// A prefix may contain real static initializers. Their order, priority and
// associated COMDATs must match the accepted unsplit translation unit.
inline std::string initializers(const Module &M) {
  std::string Bytes;
  for (auto Name : {"llvm.global_ctors", "llvm.global_dtors"}) {
    Bytes += Name;
    auto *Table = M.getNamedGlobal(Name);
    if (!Table) continue;
    if (!Table->hasInitializer()) return {};
    auto *List = dyn_cast<ConstantArray>(Table->getInitializer());
    if (!List || List->getNumOperands() > 1024) return {};
    for (const Use &Entry : List->operands()) {
      auto *Row = dyn_cast<ConstantStruct>(Entry.get());
      if (!Row || Row->getNumOperands() != 3) return {};
      for (const auto &Op : Row->operands()) {
        Bytes.push_back('\0');
        if (auto *I = dyn_cast<ConstantInt>(Op.get()))
          Bytes += std::to_string(I->getLimitedValue());
        else if (isa<ConstantPointerNull>(Op.get()))
          Bytes += "null";
        else if (isa<GlobalValue>(Op.get()) && Op->hasName())
          Bytes += Op->getName().str();
        else
          return {};
      }
    }
  }
  return digest(Bytes);
}

// A range-for also instantiates expression-level iterator operators that
// do not have PCM declaration IDs. Only synthesize a const range if both
// ends were actually requested on an engine TArray of a fundamental type.
inline StringRef element(const clang::CXXMethodDecl &Method) {
  using namespace clang;
  if (!Method.isConst() || !Method.getIdentifier() ||
      (Method.getName() != "begin" && Method.getName() != "end"))
    return {};
  auto *Parent = dyn_cast<ClassTemplateSpecializationDecl>(Method.getParent());
  if (!Parent || !Parent->getIdentifier() || Parent->getName() != "TArray" ||
      !Parent->getDeclContext()->isTranslationUnit() || Parent->getTemplateArgs().size() != 2)
    return {};
  // Never manufacture the default allocator for a custom-allocator range.
  auto *Params = Parent->getSpecializedTemplate()->getTemplateParameters();
  if (Params->size() != 2) return {};
  auto *Alloc = dyn_cast<TemplateTypeParmDecl>(Params->getParam(1));
  if (!Alloc || !Alloc->hasDefaultArgument()) return {};
  const auto &Default = Alloc->getDefaultArgument().getArgument();
  const auto &Actual = Parent->getTemplateArgs()[1];
  if (Default.getKind() != TemplateArgument::Type || Actual.getKind() != TemplateArgument::Type ||
      !Method.getASTContext().hasSameType(Actual.getAsType(), Default.getAsType())) return {};
  const auto &Arg = Parent->getTemplateArgs()[0];
  if (Arg.getKind() != TemplateArgument::Type || Arg.getAsType().hasQualifiers()) return {};
  auto *Ty = Arg.getAsType()->getAs<BuiltinType>();
  if (!Ty) return {};
  switch (Ty->getKind()) {
  case BuiltinType::Int: return "int";
  case BuiltinType::UInt: return "unsigned int";
  case BuiltinType::Short: return "short";
  case BuiltinType::UShort: return "unsigned short";
  case BuiltinType::LongLong: return "long long";
  case BuiltinType::ULongLong: return "unsigned long long";
  case BuiltinType::UChar: return "unsigned char";
  case BuiltinType::SChar: return "signed char";
  case BuiltinType::Float: return "float";
  case BuiltinType::Double: return "double";
  default: return {};
  }
}

struct Learn final : clang::TemplateInstantiationCallback {
  using Context = clang::Sema::CodeSynthesisContext;
  SmallVector<clang::GlobalDeclID, 16> Decls;
  bool Active = true;
  void initialize(const clang::Sema &) override {}
  void finalize(const clang::Sema &) override {}
  void atTemplateEnd(const clang::Sema &, const Context &) override {}
  void atTemplateBegin(const clang::Sema &S, const Context &C) override {
    if (!Active || C.Kind != Context::TemplateInstantiation || Decls.size() >= MaxDecls) return;
    auto *D = dyn_cast_or_null<clang::CXXMethodDecl>(C.Entity);
    if (!D || !D->isFromASTFile() || C.PointOfInstantiation.isInvalid()) return;
    const auto &SM = S.getSourceManager();
    auto Loc = SM.getExpansionLoc(C.PointOfInstantiation);
    // Skip implementation details reached inside engine headers. Sema will
    // request them transitively with the correct lookup and pending queues.
    if (Loc.isInvalid() || !SM.getBufferName(Loc).starts_with("input_line_")) return;
    remember(*D);
  }

  void remember(const clang::CXXMethodDecl &D) {
    auto ID = D.getGlobalID();
    if (ID.isValid() && Decls.size() < MaxDecls && !llvm::is_contained(Decls, ID))
      Decls.push_back(ID);
  }

  // A PCM may already contain both function bodies. In that case Sema
  // sends no instantiation notification, but parsing a range-for still
  // resolves its implicit calls and iterator operators in every child.
  static const clang::CXXMethodDecl *iterator(const clang::DeclStmt *DS) {
    if (!DS || !DS->isSingleDecl()) return nullptr;
    auto *Var = dyn_cast<clang::VarDecl>(DS->getSingleDecl());
    if (!Var || !Var->getInit()) return nullptr;
    auto *Call = dyn_cast<clang::CXXMemberCallExpr>(Var->getInit()->IgnoreImplicit());
    return Call ? Call->getMethodDecl() : nullptr;
  }

  void observeRanges(const clang::TranslationUnitDecl *TU, const clang::SourceManager &SM) {
    if (!TU || Decls.size() >= MaxDecls) return;
    // Only visit local declarations and statements in this complete input.
    // Never walk imported classes or trigger lookup by spelling.
    SmallVector<const clang::DeclContext *, 8> Contexts{TU};
    SmallVector<const clang::Stmt *, 32> Nodes;
    unsigned Budget = 65536;
    while (!Contexts.empty()) {
      for (const auto *D : Contexts.pop_back_val()->noload_decls()) {
        if (!Budget || Decls.size() >= MaxDecls) return;
        --Budget;
        if (D->isFromASTFile() || D->isImplicit()) continue;
        const auto Loc = SM.getExpansionLoc(D->getLocation());
        if (Loc.isInvalid() || !SM.getBufferName(Loc).starts_with("input_line_")) continue;
        if (auto *Record = dyn_cast<clang::CXXRecordDecl>(D)) {
          if (Record->isThisDeclarationADefinition()) Contexts.push_back(Record);
          continue;
        }
        auto *F = dyn_cast<clang::FunctionDecl>(D);
        if (!F || !F->doesThisDeclarationHaveABody() || F->isDependentContext()) continue;
        if (const auto *Body = F->getBody()) Nodes.push_back(Body);
        while (!Nodes.empty()) {
          if (!Budget || Decls.size() >= MaxDecls) return;
          --Budget;
          auto *S = Nodes.pop_back_val();
          if (auto *Range = dyn_cast<clang::CXXForRangeStmt>(S)) {
            auto *Begin = iterator(Range->getBeginStmt());
            auto *End = iterator(Range->getEndStmt());
            if (Begin && End && Begin->isFromASTFile() && End->isFromASTFile() &&
                Begin->getParent() == End->getParent() && !element(*Begin).empty() &&
                !element(*End).empty()) {
              remember(*Begin);
              remember(*End);
            }
          }
          for (auto *Child : S->children()) {
            if (Nodes.size() >= Budget) return;
            if (Child) Nodes.push_back(Child);
          }
        }
      }
    }
  }

  json::Object plan(clang::CompilerInstance &CI, const Inputs &Seen, StringRef Code,
                    StringRef Init) const {
    auto Text = ModuleWarm::prefix(Code);
    auto *Reader = CI.getASTReader().get();
    if (Text.empty() || Text.size() > MaxPrefix || !Reader || Init.empty()) return {};
    json::Array Hints;
    for (const auto ID : Decls) {
      auto *MF = Reader->getOwningModuleFile(ID);
      if (!MF || !engine(MF->ModuleName)) continue;
      auto Item = Seen.Paths.find(absolute(MF->FileName));
      if (Item == Seen.Paths.end() || !hex(Item->second.Hash)) continue;
      Hints.push_back(json::Array{MF->ModuleName, Item->second.Hash,
                                  static_cast<int64_t>(ID.getLocalDeclIndex())});
    }
    if (Hints.empty()) return {};
    return json::Object{{"headers", Text.str()}, {"initializers", Init.str()}, {"decls", std::move(Hints)}};
  }
};

struct Warm {
  // Destroy IR before the owning Interpreter/LLVMContext.
  std::unique_ptr<Module> IR;
  std::string Init;
  unsigned Methods = 0, Ranges = 0;
  bool Retry = false;

  bool prepare(clang::Interpreter &Interp, const ModuleWarm &Modules, Inputs &Seen,
               const json::Object &Plan) {
    auto Hints = Plan.getArray("decls");
    auto Text = Plan.getString("headers").value_or("");
    Init = Plan.getString("initializers").value_or("").str();
    if (!Hints || Hints->empty() || Hints->size() > MaxDecls || !hex(Init) ||
        Text.empty() || Text.size() > MaxPrefix || digest(Text) != Modules.Prefix)
      return false;
    std::string Seed = Text.str() + "\n";
    if (ModuleWarm::prefix(Seed) != Text) return false;

    auto &CI = *Interp.getCompilerInstance();
    auto &Reader = *CI.getASTReader();
    SmallVector<clang::CXXMethodDecl *, 16> Work;
    std::map<StringRef, unsigned> Loops;
    for (const auto &V : *Hints) {
      auto *Hint = V.getAsArray();
      if (!Hint || Hint->size() != 3) return false;
      auto Name = (*Hint)[0].getAsString().value_or("");
      auto Hash = (*Hint)[1].getAsString().value_or("");
      auto Index = (*Hint)[2].getAsInteger().value_or(-1);
      if (!engine(Name) || !hex(Hash) || Index < 0) return false;
      auto Pin = CI.getHeaderSearchOpts().PrebuiltModuleFiles.find(Name.str());
      if (Pin == CI.getHeaderSearchOpts().PrebuiltModuleFiles.end()) return false;
      auto Path = absolute(Pin->second);
      auto Match = Seen.Paths.find(Path);
      if (Match == Seen.Paths.end() || Match->second.Hash != Hash) return false;
      auto &Manager = Reader.getModuleManager();
      auto It = llvm::find_if(Manager, [&](const auto &F) {
        return F.ModuleName == Name && absolute(F.FileName) == Path;
      });
      if (It == Manager.end() || Index >= It->LocalNumDecls) return false;
      // Resolve against the current reader only after checking the PCM bytes.
      clang::GlobalDeclID ID(It->Index + 1, static_cast<unsigned>(Index));
      auto *D = dyn_cast_or_null<clang::CXXMethodDecl>(Reader.GetDecl(ID));
      if (!D || D->getGlobalID() != ID || llvm::is_contained(Work, D)) return false;
      Work.push_back(D);
      auto T = element(*D);
      if (!T.empty()) Loops[T] |= D->getName() == "begin" ? 1u : 2u;
    }
    for (auto [T, Ends] : Loops) {
      if (Ends != 3) continue;
      if (!Ranges)
        Seed += "#if defined(TArray) || defined(__uecling_warm_const_range) || defined(__a) || defined(__v)\n"
                "#error Unexpected macro during range prewarm\n#endif\n";
      Seed += "inline void __uecling_warm_const_range(const ::TArray<" + T.str() +
              ">& __a) { for (const auto& __v : __a) (void)__v; }\n";
      ++Ranges;
    }
    auto Unit = Interp.Parse(Seed);
    if (!Unit) {
      consumeError(Unit.takeError());
      return false;
    }
    IR = std::move(Unit->TheModule);
    if (!IR || initializers(*IR) != Init || !IR->getModuleInlineAsm().empty()) return false;
    for (auto *D : Work) {
      if (D->doesThisDeclarationHaveABody()) continue;
      if (D->isInvalidDecl() || D->isDependentContext() ||
          D->getTemplateSpecializationKind() != clang::TSK_ImplicitInstantiation)
        return false;
      // A non-recursive call can leave an iterator's constructor undefined
      // when the incremental parser starts the next eager-instantiation scope.
      CI.getSema().InstantiateFunctionDefinition(D->getLocation(), D, /*Recursive=*/true);
      if (CI.getDiagnostics().hasErrorOccurred() || !D->doesThisDeclarationHaveABody()) return false;
      ++Methods;
    }
    return ModuleWarm::freeze(CI, Seen);
  }

  bool join(std::unique_ptr<Module> &Body) {
    // The second PTU must not re-run any initializer. Keep the first
    // module as the destination to preserve construction order.
    if (!IR || Body->getNamedGlobal("llvm.global_ctors") || Body->getNamedGlobal("llvm.global_dtors") ||
        !Body->getModuleInlineAsm().empty()) return false;
    for (auto &G : Body->global_values())
      if (auto *Other = IR->getNamedValue(G.getName()))
        if (Other->hasLocalLinkage() != G.hasLocalLinkage()) return false;
    if (Linker::linkModules(*IR, std::move(Body)) || initializers(*IR) != Init ||
        verifyModule(*IR, &nulls())) return false;
    Body = std::move(IR);
    return true;
  }
};
} // namespace templates
} // namespace uecling::sbp
