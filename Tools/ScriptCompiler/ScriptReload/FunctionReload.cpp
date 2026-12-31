// Optional Win64, -O0 file scripts only. Keep native names on the first
// entries, including entries already in vtables or taken by other TUs.
// Emit a state-free companion on a proven body-only change. A rejected
// eligibility check keeps the ordinary TU. A failed transform stops emission.
#include "ScriptReload.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Stmt.h"
#include "clang/Basic/SourceManager.h"
#include "clang/CodeGen/ModuleBuilder.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include <map>
#include <set>

namespace uecling::reload {
namespace {
using namespace llvm;
using std::string;

// The host verifies this header, the complete anchor digest and the slot
// count before publishing any table. All pointers are owned by this module.
constexpr uint64_t Format = 0x5545434c464e3001ULL;
enum Field { Magic, Count, Domain, Enter, Leave, Address, Bodies };
struct Item {
  Function *Impl;
  unsigned Start, End;
  string Digest;
};
using Symbols = std::map<string, GlobalValue *>;

string hash(StringRef Data) {
  return toHex(SHA256::hash(arrayRefFromStringRef(Data)), true);
}

bool scalar(Type *T) {
  return T->isVoidTy() || T->isPointerTy() || T->isIntegerTy() || T->isFloatTy() || T->isDoubleTy();
}

// Do not intercept construction, destruction, thunks, template instantiations,
// special calling conventions, C++ unwinding or aggregate forwarding.
bool candidate(const clang::FunctionDecl *D, Function &F, const clang::SourceManager &SM,
               StringRef Source, std::vector<Item> &Items) {
  if (!D || D->isImplicit() || D->isTemplated() || D->isInlined() || D->isConstexpr() ||
      !D->getIdentifier() || !D->getLexicalDeclContext()->getRedeclContext()->isFileContext() ||
      F.getName() == "UEClingCreateScriptModule" || D->isInvalidDecl() ||
      D->isDeleted() || D->isDefaulted() || isa<clang::CXXConstructorDecl, clang::CXXDestructorDecl>(D) ||
      F.empty() || F.isVarArg() || F.hasPersonalityFn() || F.hasComdat() ||
      !(F.hasExternalLinkage() || F.hasInternalLinkage()) ||
      F.hasFnAttribute(Attribute::Memory) || F.hasFnAttribute(Attribute::NoSync) ||
      F.hasFnAttribute(Attribute::Speculatable) || F.hasFnAttribute(Attribute::NoFree) ||
      F.getCallingConv() != CallingConv::C || F.hasFnAttribute(Attribute::Naked) ||
      F.hasFnAttribute(Attribute::AlwaysInline) || F.hasFnAttribute(Attribute::NoReturn) ||
      F.hasFnAttribute(Attribute::ReturnsTwice) || F.hasFnAttribute(Attribute::PresplitCoroutine) ||
      F.hasSection() || !scalar(F.getReturnType()) || !json::isUTF8(F.getName()))
    return false;
  const auto *Body = dyn_cast_or_null<clang::CompoundStmt>(D->getBody());
  if (!Body || !Body->getLBracLoc().isFileID() || !Body->getRBracLoc().isFileID() ||
      !SM.isWrittenInMainFile(Body->getLBracLoc()) || !SM.isWrittenInMainFile(Body->getRBracLoc()))
    return false;
  for (auto &A : F.args())
    if (!scalar(A.getType()) || A.hasStructRetAttr() || A.hasByValAttr() ||
        A.hasInAllocaAttr() || A.hasNestAttr())
      return false;
  unsigned Begin = SM.getFileOffset(Body->getLBracLoc()), End = SM.getFileOffset(Body->getRBracLoc()) + 1;
  if (End <= Begin || End > Source.size() || Source[Begin] != '{' || Source[End - 1] != '}' ||
      Source.slice(Begin, End).contains('#'))
    return false;
  for (const auto &Block : F)
    if (Block.hasAddressTaken())
      return false;
  Items.push_back({&F, Begin, End, {}});
  return true;
}

// Only direct, named references can be rebound. The address resolver lives
// in the original DLL so even thread_local lookup runs in the caller thread
// against the original TLS index. Do not bake a data address into a patch.
bool portable(Function &F, Symbols &Refs) {
  for (auto &I : instructions(F)) {
    if (I.isEHPad() || isa<InvokeInst, CallBrInst, IndirectBrInst>(I))
      return false;
    if (auto *Call = dyn_cast<CallInst>(&I))
      if ((Call->getIntrinsicID() == Intrinsic::threadlocal_address &&
           !isa<GlobalVariable>(Call->getArgOperand(0))) || Call->isInlineAsm() || Call->isMustTailCall() || Call->hasOperandBundles())
        return false;
    for (Value *V : I.operand_values()) {
      if (auto *G = dyn_cast<GlobalValue>(V)) {
        if (auto *Fn = dyn_cast<Function>(G); Fn && Fn->isIntrinsic())
          continue;
        if (!G->hasName() || !isa<GlobalVariable, Function>(G) || G->getAddressSpace() ||
            G->getName().starts_with("llvm.") || !json::isUTF8(G->getName()))
          return false;
        Refs.emplace(G->getName().str(), G);
      } else if (auto *K = dyn_cast<Constant>(V); K && K->getNumOperands()) {
        // Constant GEPs, block addresses and aggregates can hide data edges.
        return false;
      }
    }
  }
  return true;
}

// Hash the rest of the actual module (including template bodies, static
// initializers and constants), not an opcode-only StructuralHash. Keep the
// byte-for-byte declaration shell as a second, independent check.
string fingerprint(Module &M, StringRef Source, std::vector<Item> &Items, Symbols &Refs,
                   StringRef StructStamp) {
  std::sort(Items.begin(), Items.end(), [](auto &A, auto &B) { return A.Start < B.Start; });
  ValueToValueMapTy Map;
  auto Plain = CloneModule(M, Map);
  StripDebugInfo(*Plain);
  SHA256 Out;
  unsigned Pos = 0;
  // A verified Script Struct method file starts with the owner and an
  // editor checksum of the entire body. Keep the owner and every offset.
  // The receipt and dependency checks still use the original buffer.
  constexpr StringLiteral Marker("// Generated by UECling Script Struct ");
  if (StructStamp.size() == Marker.size() + 32 + 1 + 32 && StructStamp.starts_with(Marker) &&
      StructStamp[Marker.size() + 32] == ' ' && Source.split('\n').first == StructStamp) {
    Out.update(StructStamp.drop_back(32));
    Out.update("________________________________");
    Pos = StructStamp.size();
  }
  for (auto &I : Items) {
    if (I.Start < Pos)
      return {};
    auto Text = Source.slice(I.Start, I.End);
    Out.update(Source.slice(Pos, I.Start));
    // Reused line records must still point to the right source lines.
    Out.update("{" + std::to_string(Text.count('\n')) + "}");
    Pos = I.End;
    auto *F = Plain->getFunction(I.Impl->getName());
    if (!F)
      return {};
    string IR;
    raw_string_ostream Stream(IR);
    F->print(Stream);
    I.Digest = hash(hash(Text) + hash(IR));
    F->deleteBody();
  }
  Out.update(Source.drop_front(Pos));
  for (const auto &Pair : Refs)
    Out.update(hash(Pair.first));
  string Outside;
  raw_string_ostream OS(Outside);
  Plain->print(OS, nullptr);
  Out.update(Outside);
  return toHex(Out.final(), true);
}

GlobalVariable *table(Module &M, StringRef Id, bool Delta, ArrayRef<Item> Entries,
                      ArrayRef<bool> Changed, Constant *Resolver) {
  auto &C = M.getContext();
  auto *Ptr = PointerType::getUnqual(C);
  auto *Zero = ConstantPointerNull::get(Ptr);
  auto *Int = Type::getInt64Ty(C);
  SmallVector<Constant *> Functions;
  for (size_t I = 0; I != Entries.size(); ++I)
    Functions.push_back(Delta && !Changed[I] ? static_cast<Constant *>(Zero) : Entries[I].Impl);
  auto *BodyArray = ConstantArray::get(ArrayType::get(Ptr, Entries.size()), Functions);
  auto *Init = ConstantStruct::getAnon({ConstantInt::get(Int, Format), ConstantInt::get(Int, Entries.size()),
                                      Zero, Zero, Zero, Resolver ? Resolver : Zero, BodyArray});
  auto *T = new GlobalVariable(M, Init->getType(), false, GlobalValue::ExternalLinkage, Init,
                               (Delta ? "UEClingDelta_" : "UEClingBase_") + Id);
  T->setDLLStorageClass(GlobalValue::DLLExportStorageClass);
  T->setAlignment(Align(8));
  return T;
}

Value *read(IRBuilder<> &B, GlobalVariable *T, Field Which, bool Acquire = false) {
  auto *Addr = B.CreateStructGEP(T->getValueType(), T, Which);
  auto *Load = B.CreateAlignedLoad(B.getPtrTy(), Addr, Align(8));
  if (Acquire)
    Load->setAtomic(AtomicOrdering::Acquire);
  return Load;
}

void primary(Module &M, StringRef Id, ArrayRef<Item> Items, Symbols &Refs) {
  auto &C = M.getContext();
  auto *Ptr = PointerType::getUnqual(C);
  auto *Lookup = Function::Create(FunctionType::get(Ptr, {Type::getInt32Ty(C)}, false),
                                  GlobalValue::InternalLinkage, "UEClingResolve", M);
  IRBuilder<> B(BasicBlock::Create(C, "start", Lookup));
  auto *Invalid = BasicBlock::Create(C, "invalid", Lookup);
  auto *Select = B.CreateSwitch(Lookup->getArg(0), Invalid, unsigned(Refs.size()));
  B.SetInsertPoint(Invalid);
  B.CreateRet(ConstantPointerNull::get(Ptr));
  unsigned Index = 0;
  for (auto &Pair : Refs) {
    BasicBlock *Return = BasicBlock::Create(C, "addr", Lookup);
    Select->addCase(B.getInt32(Index++), Return);
    B.SetInsertPoint(Return);
    auto *G = Pair.second;
    if (G->isThreadLocal())
      B.CreateRet(B.CreateThreadLocalAddress(G));
    else
      B.CreateRet(G);
  }
  SmallVector<Function *> Gates;
  for (auto &Item : Items) {
    auto *F = Item.Impl;
    string Name = F->getName().str();
    auto Linkage = F->getLinkage();
    F->setName("UEClingBody." + Name);
    // C++ methods can carry unnamed_addr even at -O0. A published entry
    // must keep its own identity irrespective of the implementation.
    F->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
    auto *Entry = Function::Create(F->getFunctionType(), Linkage, Name, M);
    Entry->setDLLStorageClass(F->getDLLStorageClass());
    Entry->setCallingConv(F->getCallingConv());
    Entry->setAttributes(F->getAttributes());
    Entry->addFnAttr(Attribute::NoInline);
    F->replaceAllUsesWith(Entry);
    F->setDLLStorageClass(GlobalValue::DefaultStorageClass);
    F->setLinkage(GlobalValue::InternalLinkage);
    Gates.push_back(Entry);
  }
  auto *T = table(M, Id, false, Items, {}, Lookup);
  for (unsigned I = 0; I < Items.size(); ++I) {
    auto *Entry = Gates[I];
    auto *Impl = Items[I].Impl;
    B.SetInsertPoint(BasicBlock::Create(C, "start", Entry));
    auto *Local = BasicBlock::Create(C, "local", Entry);
    auto *Live = BasicBlock::Create(C, "active", Entry);
    auto *Start = read(B, T, Enter, true);
    B.CreateCondBr(B.CreateIsNull(Start), Local, Live);
    SmallVector<Value *> Args;
    for (auto &Arg : Entry->args())
      Args.push_back(&Arg);
    auto emit = [&](Value *Target, Value *Owner) {
      auto *Call = B.CreateCall(Entry->getFunctionType(), Target, Args);
      Call->setCallingConv(Entry->getCallingConv());
      // Forward ABI attributes only. The helper calls have their own effects.
      const auto &Attrs = Entry->getAttributes();
      for (unsigned I = 0; I < Entry->arg_size(); ++I)
        for (auto A : Attrs.getParamAttrs(I))
          Call->addParamAttr(I, A);
      for (auto A : Attrs.getRetAttrs())
        Call->addRetAttr(A);
      if (Owner)
        B.CreateCall(FunctionType::get(B.getVoidTy(), {Ptr}, false), read(B, T, Leave), {Owner});
      if (Entry->getReturnType()->isVoidTy())
        B.CreateRetVoid();
      else
        B.CreateRet(Call);
    };
    B.SetInsertPoint(Local);
    emit(Impl, nullptr);
    B.SetInsertPoint(Live);
    auto *Owner = read(B, T, Domain);
    auto *Target = B.CreateCall(FunctionType::get(Ptr, {Ptr, B.getInt32Ty()}, false), Start,
                                 {Owner, B.getInt32(I)});
    emit(Target, Owner);
  }
}

// Turn the current module into a self-contained /NOENTRY patch. Its only
// mutable storage is the exported table. Calls, address-takes and TLS all
// resolve through the original image. No CRT or UHT registrar runs again.
bool delta(Module &M, StringRef Id, ArrayRef<Item> Entries, ArrayRef<bool> Changed, Symbols &Refs) {
  SmallPtrSet<Function *, 16> Kept;
  for (size_t I = 0; I < Entries.size(); ++I)
    if (Changed[I])
      Kept.insert(Entries[I].Impl);
  auto *T = table(M, Id, true, Entries, Changed, nullptr);
  for (Function *F : Kept) {
    IRBuilder<> B(&*F->getEntryBlock().getFirstInsertionPt());
    DenseMap<GlobalValue *, Value *> Addresses;
    SmallVector<CallInst *> Tls;
    SmallVector<Use *> References;
    for (auto &Inst : instructions(F)) {
      if (auto *Call = dyn_cast<CallInst>(&Inst))
        if (Call->getIntrinsicID() == Intrinsic::threadlocal_address) {
          Tls.push_back(Call);
          continue;
        }
      for (Use &U : Inst.operands()) {
        auto *G = dyn_cast<GlobalValue>(U.get());
        if (G && Refs.count(G->getName().str()))
          References.push_back(&U);
      }
    }
    auto *Lookup = read(B, T, Address);
    auto *LookupType = FunctionType::get(B.getPtrTy(), {B.getInt32Ty()}, false);
    auto resolve = [&](GlobalValue *G) {
      auto &Value = Addresses[G];
      if (!Value) {
        auto Index = std::distance(Refs.begin(), Refs.find(G->getName().str()));
        Value = B.CreateCall(LookupType, Lookup, {B.getInt32(unsigned(Index))});
      }
      return Value;
    };
    for (Use *U : References)
      U->set(resolve(cast<GlobalValue>(U->get())));
    for (auto *Call : Tls) {
      Call->replaceAllUsesWith(resolve(cast<GlobalValue>(Call->getArgOperand(0))));
      Call->eraseFromParent();
    }
  }
  for (auto &F : M)
    if (!Kept.contains(&F) && !F.isDeclaration())
      F.deleteBody();
  for (auto &G : M.globals())
    if (&G != T && G.hasInitializer())
      G.setInitializer(nullptr);
  // COFF emits aliases for some ABI entries even when no edited body
  // uses them. The original image owns these definitions. portable()
  // rejected direct alias edges, and the complete alias graph is hashed
  // into the outside fingerprint. Never leave a dangling edge in a patch.
  for (auto &A : M.aliases())
    A.dropAllReferences();
  for (auto &A : make_early_inc_range(M.aliases())) {
    A.removeDeadConstantUsers();
    if (!A.use_empty())
      return false;
    A.eraseFromParent();
  }
  for (auto &G : make_early_inc_range(M.globals())) {
    if (&G == T)
      continue;
    G.removeDeadConstantUsers();
    if (!G.use_empty())
      return false;
    G.eraseFromParent();
  }
  for (auto &F : make_early_inc_range(M)) {
    if (Kept.contains(&F)) {
      F.setName("UEClingChange." + F.getName());
      F.setDLLStorageClass(GlobalValue::DefaultStorageClass);
      F.setLinkage(GlobalValue::InternalLinkage);
    } else if (!F.isIntrinsic()) {
      F.removeDeadConstantUsers();
      if (!F.use_empty())
        return false;
      F.eraseFromParent();
    }
  }
  for (StringRef Name : {"llvm.linker.options", "llvm.dependent-libraries"})
    if (auto *N = M.getNamedMetadata(Name))
      M.eraseNamedMetadata(N);
  M.setModuleInlineAsm("");
  return true;
}
} // namespace

void functions(clang::ASTContext &C, clang::CodeGenerator &Gen, Module &M,
               const json::Object &Request, json::Object &Report) {
  const auto &SM = C.getSourceManager();
  auto Text = SM.getBufferData(SM.getMainFileID());
  if (C.getLangOpts().CXXExceptions || M.getDataLayout().getPointerSize() != 8 ||
      !M.ifunc_empty() || !M.getModuleInlineAsm().empty() ||
      Text.size() > 16u * 1024u * 1024u || Text.contains("__COUNTER__") || Text.contains("__TIMESTAMP__")) {
    Report["skipped"] = C.getLangOpts().CXXExceptions ? "exceptions" :
                        M.getDataLayout().getPointerSize() != 8 ? "address-size" :
                        !M.ifunc_empty() ? "ifunc" :
                        !M.getModuleInlineAsm().empty() ? "module-asm" :
                        Text.size() > 16u * 1024u * 1024u ? "source-size" : "volatile-macro";
    return;
  }
  if (!M.alias_empty())
    Report["aliases"] = static_cast<int64_t>(M.alias_size());
  std::vector<Item> Entries;
  Symbols Refs;
  for (Function &F : M) {
    if (F.empty() || F.isIntrinsic())
      continue;
    const auto *FD = dyn_cast_or_null<clang::FunctionDecl>(Gen.GetDeclForMangledName(F.getName()));
    if (candidate(FD ? FD->getDefinition() : nullptr, F, SM, Text, Entries)) {
      Symbols Local;
      if (portable(F, Local))
        Refs.insert(Local.begin(), Local.end());
      else
        Entries.pop_back();
    }
  }
  if (Entries.empty() || Entries.size() > 4096 || Refs.size() > 16384) {
    Report["skipped"] = Entries.empty() ? "no-eligible-functions" : "table-limit";
    return;
  }
  string Outer = fingerprint(M, Text, Entries, Refs, Request.getString("struct_stamp").value_or(""));
  if (Outer.empty()) {
    Report["skipped"] = "ambiguous-definition";
    return;
  }
  auto *Previous = Request.getObject("base");
  auto *Hashes = Previous ? Previous->getArray("hashes") : nullptr;
  auto *OldNames = Previous ? Previous->getArray("names") : nullptr;
  bool Partial = Hashes && Hashes->size() == Entries.size() && Previous->getString("outer") == Outer &&
                 OldNames && OldNames->size() == Entries.size();
  for (unsigned I = 0; Partial && I < Entries.size(); ++I)
    Partial = (*OldNames)[I].getAsString() == Entries[I].Impl->getName();
  SmallVector<bool> Changed;
  json::Array Names, Digests, Edits;
  for (unsigned I = 0; I < Entries.size(); ++I) {
    const auto &Entry = Entries[I];
    Names.emplace_back(Entry.Impl->getName().str());
    Digests.emplace_back(Entry.Digest);
    bool Modified = Partial && (*Hashes)[I].getAsString() != Entry.Digest;
    Changed.push_back(Modified);
    if (Modified)
      Edits.emplace_back(I);
  }
  Partial = Partial && !Edits.empty();
  string Id = hash(Report.getString("source").value().str()).substr(0, 32);
  bool OK = true;
  if (Partial)
    OK = delta(M, Id, Entries, Changed, Refs);
  else
    primary(M, Id, Entries, Refs);
  string Errors;
  raw_string_ostream ErrorLog(Errors);
  if (!OK || verifyModule(M, &ErrorLog)) {
    auto &Diags = C.getDiagnostics();
    Diags.Report(Diags.getCustomDiagID(clang::DiagnosticsEngine::Error, "script partition rejected: %0"))
        << Errors.substr(0, 2048);
    return;
  }
  Report["unit"] = json::Object{{"id", Id}, {"outer", Outer}, {"hashes", std::move(Digests)},
                                 {"names", std::move(Names)}, {"edits", std::move(Edits)}};
}
} // namespace uecling::reload
