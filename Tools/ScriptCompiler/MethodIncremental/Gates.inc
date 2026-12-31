// Selection and original table ABI from UECling FunctionReload.cpp. Support
// linkonce_odr source methods. Optional Win64, -O0 file scripts only. Keep
// native names on the first entries for eligible in-class methods in the base
// object. Emit a state-free companion on a proven body-only change. A rejected
// eligibility check keeps the ordinary TU. A failed transform stops emission.
#include "llvm/Support/Process.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/Support/MD5.h"
#include "llvm/Support/Path.h"
#include "../ScriptReload/ScriptReload.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Stmt.h"
#include "clang/Basic/SourceManager.h"
#include "clang/CodeGen/ModuleBuilder.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/DebugInfo.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InlineAsm.h"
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

bool portable(Function &F, Symbols &Refs) {
  for (auto &I : instructions(F)) {
    if (I.isEHPad() || isa<InvokeInst, CallBrInst, IndirectBrInst>(I))
      return false;
    if (auto *Call = dyn_cast<CallInst>(&I)) {
      // Some UE check macros contain a single diagnostic no-op. Keep it
      // verbatim. No syntax with inputs, outputs, labels, memory effects or
      // other instructions qualifies.
      if (auto *A = dyn_cast<InlineAsm>(Call->getCalledOperand());
          A && Call->arg_empty() && A->getAsmString() == "nop" &&
          A->getConstraintString() == "~{dirflag},~{fpsr},~{flags}" &&
          Call->getType()->isVoidTy() && !Call->hasOperandBundles() &&
          !Call->isMustTailCall())
        continue;
      if ((Call->getIntrinsicID() == Intrinsic::threadlocal_address &&
           !isa<GlobalVariable>(Call->getArgOperand(0))) ||
          Call->isInlineAsm() || Call->isMustTailCall() ||
          Call->hasOperandBundles()) {
        errs() << "invalid-call " << I << "\n";
        return false;
      }
    }
    for (Value *V : I.operand_values()) {
      if (auto *G = dyn_cast<GlobalValue>(V)) {
        if (auto *Fn = dyn_cast<Function>(G); Fn && Fn->isIntrinsic())
          continue;
        if (!G->hasName() || !isa<GlobalVariable, Function>(G) ||
            G->getAddressSpace() || G->getName().starts_with("llvm.") ||
            !json::isUTF8(G->getName())) {
          errs() << "invalid-global " << I << "\n";
          return false;
        }
        Refs.emplace(G->getName().str(), G);
      } else if (auto *K = dyn_cast<Constant>(V); K && K->getNumOperands()) {
        // Constant GEPs, block addresses and aggregates can hide data edges.
        errs() << "non-scalar " << I << "\n";
        return false;
      }
    }
  }
  return true;
}

GlobalVariable *table(Module &M, StringRef Id, bool Delta,
                      ArrayRef<Item> Entries, ArrayRef<bool> Changed,
                      Constant *Resolver) {
  auto &C = M.getContext();
  auto *Ptr = PointerType::getUnqual(C);
  auto *Zero = ConstantPointerNull::get(Ptr);
  auto *Int = Type::getInt64Ty(C);
  SmallVector<Constant *> Functions;
  for (size_t I = 0; I != Entries.size(); ++I)
    Functions.push_back(Delta && !Changed[I] ? static_cast<Constant *>(Zero)
                                             : Entries[I].Impl);
  auto *BodyArray =
      ConstantArray::get(ArrayType::get(Ptr, Entries.size()), Functions);
  auto *Init = ConstantStruct::getAnon(
      {ConstantInt::get(Int, Format), ConstantInt::get(Int, Entries.size()),
       Zero, Zero, Zero, Resolver ? Resolver : Zero, BodyArray});
  auto *T = new GlobalVariable(M, Init->getType(), false,
                               GlobalValue::ExternalLinkage, Init,
                               (Delta ? "UEClingDelta_" : "UEClingBase_") + Id);
  T->setDLLStorageClass(GlobalValue::DLLExportStorageClass);
  T->setAlignment(Align(8));
  return T;
}

Value *read(IRBuilder<> &B, GlobalVariable *T, Field Which,
            bool Acquire = false) {
  auto *Addr = B.CreateStructGEP(T->getValueType(), T, Which);
  auto *Load = B.CreateAlignedLoad(B.getPtrTy(), Addr, Align(8));
  if (Acquire)
    Load->setAtomic(AtomicOrdering::Acquire);
  return Load;
}

void primary(Module &M, StringRef Id, ArrayRef<Item> Items, Symbols &Refs,
             Function *&Lookup) {
  auto &C = M.getContext();
  auto *Ptr = PointerType::getUnqual(C);
  IRBuilder<> B(C);
  if (!Lookup) {
    Lookup =
        Function::Create(FunctionType::get(Ptr, {Type::getInt32Ty(C)}, false),
                         GlobalValue::InternalLinkage, "UEClingResolve", M);
    B.SetInsertPoint(BasicBlock::Create(C, "start", Lookup));
    auto *Invalid = BasicBlock::Create(C, "invalid", Lookup);
    auto *Select =
        B.CreateSwitch(Lookup->getArg(0), Invalid, unsigned(Refs.size()));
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
  }
  SmallVector<Function *> Gates;
  for (auto &Item : Items) {
    auto *F = Item.Impl;
    string Name = F->getName().str();
    auto Linkage = F->getLinkage();
    auto *Group = F->getComdat();
    F->setComdat(nullptr);
    F->setName("UEClingBody." + Name);
    // C++ methods can carry unnamed_addr even at -O0. A published entry
    // must keep its own identity irrespective of the implementation.
    F->setUnnamedAddr(GlobalValue::UnnamedAddr::None);
    auto *Entry = Function::Create(F->getFunctionType(), Linkage, Name, M);
    if (Group)
      Entry->setComdat(Group);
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
        B.CreateCall(FunctionType::get(B.getVoidTy(), {Ptr}, false),
                     read(B, T, Leave), {Owner});
      if (Entry->getReturnType()->isVoidTy())
        B.CreateRetVoid();
      else
        B.CreateRet(Call);
    };
    B.SetInsertPoint(Local);
    emit(Impl, nullptr);
    B.SetInsertPoint(Live);
    auto *Owner = read(B, T, Domain);
    auto *Target =
        B.CreateCall(FunctionType::get(Ptr, {Ptr, B.getInt32Ty()}, false),
                     Start, {Owner, B.getInt32(I)});
    emit(Target, Owner);
  }
}

// #line has the right path but the tiny replacement buffer has different bytes.
// Attach CodeView's normal source checksum only for the validated edit
// snapshot.
static bool setEditedFile(llvm::Function &F, std::optional<std::string> Path,
                          std::optional<std::string> Wanted, llvm::StringRef Logical) {
  auto *SP = F.getSubprogram();
  if (!SP || !SP->isDistinct() || !SP->getFile() || !Path || !Wanted)
    return false;
  auto *Old = SP->getFile();
  llvm::SmallString<512> Name(Old->getFilename());
  if (!llvm::sys::path::is_absolute(Name)) {
    Name = Old->getDirectory();
    llvm::sys::path::append(Name, Old->getFilename());
  }
  if (llvm::sys::path::convert_to_slash(Name) != (Logical.empty() ? llvm::StringRef(*Path) : Logical)) {
    llvm::errs() << "debug file differs " << Name << " vs " << *Path << "\n";
    return false;
  }
  auto Src = llvm::MemoryBuffer::getFile(*Path);
  if (!Src)
    return false;
  auto Bytes = llvm::arrayRefFromStringRef((*Src)->getBuffer());
  auto MD = llvm::toHex(llvm::MD5::hash(Bytes), true);
  if (MD != *Wanted)
    return false;
  auto *New = llvm::DIFile::get(
      F.getContext(), Logical.empty() ? Old->getFilename() : llvm::StringRef(*Path), Old->getDirectory(),
      llvm::DIFile::ChecksumInfo<llvm::StringRef>(llvm::DIFile::CSK_MD5, MD));
  auto Replace = [&](llvm::MDNode *N) {
    if (!N || !N->isDistinct())
      return;
    for (unsigned I = 0; I < N->getNumOperands(); ++I)
      if (N->getOperand(I).get() == Old)
        N->replaceOperandWith(I, New);
  };
  Replace(SP);
  for (auto &I : instructions(F))
    if (auto L = I.getDebugLoc()) {
      auto *Scope = llvm::dyn_cast<llvm::DILocalScope>(L->getScope());
      while (auto *Block =
                 llvm::dyn_cast_if_present<llvm::DILexicalBlockBase>(Scope)) {
        Replace(Block);
        Scope = Block->getScope();
      }
    }
  llvm::errs() << "edit checksum=" << MD << "\n";
  return SP->getFile() == New;
}

} // namespace
} // namespace uecling::reload
