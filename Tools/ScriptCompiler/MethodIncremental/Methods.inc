// Independent Clang frontend experiment. One incoming pre-checked definition
// per object. One standard FPlan unit per method, and one shared base resolver
// for the translation unit.
#include "clang/Frontend/CompilerInstance.h"
#include "Gates.inc"
#include "llvm/Support/SaveAndRestore.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/CodeGen/BackendUtil.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/Support/MD5.h"
#include "llvm/Support/Path.h"
namespace uecling::reload {
namespace {
using namespace llvm;
struct Method {
  string Qualified, Symbol, Key, ABI;
};
struct Reference {
  unsigned Number;
  string ABI;
};
// One child, one immutable resolver and at most one companion. Never turn a
// previous patch into the provider of a later patch's addresses.
struct Helper {
  string ABI, Export;
};
struct MethodEdit {
  string Name, Slot, Logical;
  std::optional<string> Source, Checksum;
  std::map<string, Helper> Supplied, Offered;
  unsigned Hits = 0;
  bool Learn = false;
  raw_ostream *Report = nullptr;
};
static raw_ostream *MethodReport = nullptr;
static raw_ostream &methodLog() { return MethodReport ? *MethodReport : errs(); }
using Index = std::map<string, Reference>;
static bool reject(StringRef Why, StringRef Detail = {}) {
  methodLog() << "reject " << Why << " " << Detail << "\n";
  return false;
}
// Named structs can be assigned different .NN suffixes by Clang when the import
// order changes. Serialize their actual storage and member offsets instead. The
// decorated name and unchanged class/type declarations are checked
// independently. Pointers are opaque in this target.
static void shape(raw_ostream &os, Type *T, const DataLayout &DL) {
  if (auto *ST = dyn_cast<StructType>(T); ST && !ST->isOpaque()) {
    auto N = ST->getName();
    auto Suffix = N.rsplit('.');
    if (!Suffix.second.empty() &&
        Suffix.second.find_first_not_of("0123456789") == StringRef::npos)
      N = Suffix.first;
    os << N << '<' << DL.getTypeAllocSize(ST) << ':'
       << DL.getABITypeAlign(ST).value() << ':' << ST->isPacked() << '>';
    const auto *L = DL.getStructLayout(ST);
    for (unsigned i = 0; i < ST->getNumElements(); ++i) {
      os << "[" << L->getElementOffset(i) << "=";
      shape(os, ST->getElementType(i), DL);
      os << "]";
    }
  } else if (auto *AT = dyn_cast<ArrayType>(T)) {
    os << "[" << AT->getNumElements() << "x";
    shape(os, AT->getElementType(), DL);
    os << "]";
  } else
    os << *T;
}
static string contract(GlobalValue *G) {
  string result;
  raw_string_ostream os(result);
  os << *G->getValueType() << '/' << G->getAddressSpace();
  if (auto *F = dyn_cast<Function>(G)) {
    os << "/cc" << F->getCallingConv();
    for (auto &A : F->args()) {
      os << "/" << A.hasStructRetAttr() << A.hasByValAttr()
         << A.hasInAllocaAttr()
         << F->hasParamAttribute(A.getArgNo(), Attribute::SExt)
         << F->hasParamAttribute(A.getArgNo(), Attribute::ZExt);
      if (A.hasStructRetAttr())
        shape(os, A.getParamStructRetType(), F->getParent()->getDataLayout());
      if (A.hasByValAttr())
        shape(os, A.getParamByValType(), F->getParent()->getDataLayout());
    }
    os << "/ret" << F->hasRetAttribute(Attribute::SExt)
       << F->hasRetAttribute(Attribute::ZExt);
  } else if (auto *V = dyn_cast<GlobalVariable>(G)) {
    os << "/global" << V->isThreadLocal() << V->isConstant();
  }
  os.flush();
  return result;
}
static bool eligible(Function *F) {
  if (!F || F->empty() || F->isVarArg() || F->hasPersonalityFn() ||
      F->hasFnAttribute(Attribute::AlwaysInline) ||
      F->hasFnAttribute(Attribute::Naked) ||
      F->hasFnAttribute(Attribute::NoReturn) ||
      F->hasFnAttribute(Attribute::PresplitCoroutine) ||
      F->getCallingConv() != CallingConv::C || !F->hasLinkOnceODRLinkage() ||
      F->arg_empty() || !F->getArg(0)->getType()->isPointerTy())
    return false;
  if (F->arg_size() == 1)
    return F->getReturnType()->isIntegerTy(1) ||
           F->getReturnType()->isIntegerTy(32) ||
           F->getReturnType()->isPointerTy();
  if (F->arg_size() == 2 && F->getReturnType()->isVoidTy() &&
      F->getArg(1)->hasStructRetAttr()) {
    auto *S = dyn_cast<StructType>(F->getArg(1)->getParamStructRetType());
    if (!S || !S->hasName() || S->isOpaque())
      return false;
    auto N = S->getName();
    auto Suffix = N.rsplit('.');
    if (!Suffix.second.empty() && Suffix.second.find_first_not_of("0123456789") == StringRef::npos)
      N = Suffix.first;
    return N == "class.FText" || N == "struct.FText";
  }
  return false;
}
static bool literal(const GlobalVariable *G) {
  return G && G->hasInitializer() && G->isConstant() &&
         G->hasGlobalUnnamedAddr() && G->getValueType()->isArrayTy() &&
         ((G->getName().starts_with("??_C@_1") &&
           G->getValueType()->getArrayElementType()->isIntegerTy(16)) ||
          (G->getName().starts_with("??_C@_0") &&
           G->getValueType()->getArrayElementType()->isIntegerTy(8))) &&
         isa<ConstantDataArray>(G->getInitializer()) && !G->isThreadLocal();
}
// Diagnostic-only observer uses the actual stable entry, including the native
// sret ABI. No caller needs access to private members or the address of the
// implementation.
#ifdef UECLING_METHOD_TEST_OBSERVERS
static void observer(Module &M, Function &Gate, unsigned Slot) {
  auto &C = M.getContext();
  auto *P = PointerType::getUnqual(C);
  auto *Test = Function::Create(
      FunctionType::get(Type::getVoidTy(C), {P, P}, false),
      GlobalValue::ExternalLinkage, "LabObserve_" + std::to_string(Slot), M);
  Test->setDLLStorageClass(GlobalValue::DLLExportStorageClass);
  IRBuilder<> B(BasicBlock::Create(C, "run", Test));
  SmallVector<Value *> Args{Test->getArg(0)};
  if (Gate.arg_size() == 2)
    Args.push_back(Test->getArg(1));
  auto *Call = B.CreateCall(Gate.getFunctionType(), &Gate, Args);
  Call->setCallingConv(Gate.getCallingConv());
  auto &Attrs = Gate.getAttributes();
  for (unsigned I = 0; I < Gate.arg_size(); ++I)
    for (auto A : Attrs.getParamAttrs(I))
      Call->addParamAttr(I, A);
  for (auto A : Attrs.getRetAttrs())
    Call->addRetAttr(A);
  if (!Gate.getReturnType()->isVoidTy()) {
    Value *V = Call;
    if (V->getType()->isIntegerTy(1))
      V = B.CreateZExt(V, B.getInt8Ty());
    B.CreateStore(V, Test->getArg(1));
  }
  B.CreateRetVoid();
}
#endif
static bool base(Module &M, StringRef Filename) {
  auto Path = sys::Process::GetEnv("UECLING_METHOD_INDEX");
  if (!Path)
    return false;
  auto Input = MemoryBuffer::getFile(*Path);
  if (!Input)
    return reject("no-method-index");
  SmallVector<StringRef> Lines;
  (*Input)->getBuffer().split(Lines, '\n', -1, false);
  if (Lines.empty() || Lines.size() > 128)
    return reject("method-count");
  Symbols Refs;
  std::vector<Method> List;
  for (auto L : Lines) {
    auto Q = L.split('\t');
    auto Member = Q.second.split('\t').first;
    auto Name = Q.first.str() + "::" + Member.str();
    auto Prefix = "?" + Member.str() + "@" + Q.first.str() + "@@";
    Function *F = nullptr;
    for (auto &G : M)
      if (G.getName().starts_with(Prefix) && !G.empty()) {
        if (F)
          return reject("overload", Name);
        F = &G;
      }
    if (!eligible(F))
      return reject("method-abi", Name);
    auto Symbol = F->getName().str();
    auto Id = hash((*Input)->getBuffer().str() + Symbol).substr(0, 32);
    List.push_back({Name, Symbol, Id, contract(F)});
    Refs.emplace(Symbol, F);
    Symbols Direct;
    if (!portable(*F, Direct)) {
      F->print(methodLog());
      return reject("unsupported-base-edge", Name);
    }
    for (auto &Pair : Direct) {
      if (auto *G = dyn_cast<GlobalVariable>(Pair.second); literal(G))
        continue;
      if (Pair.second->isThreadLocal())
        return reject("base-tls", Pair.first);
      Refs.emplace(Pair);
    }
    methodLog() << "candidate " << Name << " refs=" << Direct.size() << "\n";
  }
  auto Policy =
      sys::Process::GetEnv("UECLING_METHOD_BASE_REUSE").value_or("reachable");
  auto Candidate = [](Function *F) {
    return F && !F->isDeclaration() && !F->isIntrinsic() && !F->isVarArg() &&
           F->getCallingConv() == CallingConv::C && !F->hasPersonalityFn() &&
           F->hasLinkOnceODRLinkage() && F->hasName() &&
           F->getAddressSpace() == 0 && !F->hasDLLImportStorageClass() &&
           !F->hasFnAttribute(Attribute::Naked) &&
           !F->hasFnAttribute(Attribute::NoReturn) &&
           !F->hasFnAttribute(Attribute::PresplitCoroutine) &&
           !F->getName().contains('\t') && !F->getName().contains('\n') &&
           !F->getName().starts_with("llvm.");
  };
  unsigned Prior = Refs.size();
  if (Policy == "reachable") {
    SmallVector<Function *> Next;
    for (auto &P : Refs)
      if (auto *F = dyn_cast<Function>(P.second); Candidate(F))
        Next.push_back(F);
    while (!Next.empty()) {
      auto *F = Next.pop_back_val();
      for (auto &I : instructions(F)) {
        if (auto *C = dyn_cast<CallInst>(&I)) {
          auto *Other = C->getCalledFunction();
          if (Candidate(Other) &&
              Refs.emplace(Other->getName().str(), Other).second)
            Next.push_back(Other);
        }
      }
    }
  } else if (Policy == "all") {
    for (auto &F : M)
      if (Candidate(&F))
        Refs.emplace(F.getName().str(), &F);
  } else if (Policy != "direct")
    return reject("unknown-policy", Policy);
  methodLog() << "reuse policy=" << Policy << " added=" << (Refs.size() - Prior)
         << "\n";
  std::error_code EC;
  raw_fd_ostream Out(Filename, EC);
  if (EC)
    return false;
  for (const auto &S : List)
    Out << "slot\t" << S.Qualified << "\t" << S.Symbol << "\t" << S.Key << "\t"
        << S.ABI << "\n";
  unsigned Number = 0;
  for (auto &Pair : Refs)
    Out << "ref\t" << Number++ << "\t" << Pair.first << "\t"
        << contract(Pair.second) << "\n";
  Out.close();
  if (Out.has_error()) {
    Out.clear_error();
    return false;
  }
  Function *Lookup = nullptr;
  unsigned Ordinal = 0;
  for (const Method &S : List) {
    auto *F = M.getFunction(S.Symbol);
    Item One{F, 0, 0, {}};
    primary(M, S.Key, ArrayRef<Item>(One), Refs, Lookup);
#ifdef UECLING_METHOD_TEST_OBSERVERS
    if (sys::Process::GetEnv("UECLING_METHOD_OBSERVE"))
      observer(M, *M.getFunction(S.Symbol), Ordinal);
#endif
    ++Ordinal;
  }
  methodLog() << "baseline slots=" << List.size() << " refs=" << Refs.size() << "\n";
  return true;
}
static bool load(StringRef Filename, StringRef Name, Method &S, Index &Refs) {
  auto File = MemoryBuffer::getFile(Filename);
  if (!File)
    return false;
  SmallVector<StringRef> Lines;
  (*File)->getBuffer().split(Lines, '\n', -1, false);
  for (auto L : Lines) {
    SmallVector<StringRef> Parts;
    L.split(Parts, '\t');
    if (Parts.size() == 5 && Parts[0] == "slot") {
      if (Parts[1] == Name) {
        if (!S.Key.empty())
          return false;
        S = {Name.str(), Parts[2].str(), Parts[3].str(), Parts[4].str()};
      }
    } else if (Parts.size() == 4 && Parts[0] == "ref") {
      unsigned N = 0;
      if (Parts[1].getAsInteger(10, N) || N != Refs.size())
        return false;
      if (!Refs.emplace(Parts[2].str(), Reference{N, Parts[3].str()}).second)
        return false;
    } else
      return false;
  }
  return S.Key.size() == 32 && Refs.count(S.Symbol);
}
// Materialize only newly reachable definitions. Reused calls, including other
// edited methods, always go to the base resolver. Unknown non-imported
// definitions never bind by guess.
static bool change(Module &M, StringRef Filename, MethodEdit &EditInfo) {
  StringRef Name = EditInfo.Name;
  Method S;
  Index Refs;
  if (!load(Filename, Name, S, Refs))
    return reject("slot-manifest", Name);
  Function *Root = M.getFunction(S.Symbol);
  if (!eligible(Root) || contract(Root) != S.ABI)
    return reject("new-abi", S.Symbol);
  if (!setEditedFile(*Root, EditInfo.Source, EditInfo.Checksum, EditInfo.Logical))
    return reject("source-identity", Name);
  if (!EditInfo.Supplied.empty() && (EditInfo.Slot != S.Key || EditInfo.Learn))
    return reject("wrong-companion", Name);
  EditInfo.Slot = S.Key;
  std::map<Function *, string> Supplied;
  SmallPtrSet<Function *, 32> Keep;
  SmallPtrSet<GlobalValue *, 16> Imports;
  SmallPtrSet<GlobalVariable *, 16> Const;
  SmallVector<Function *> Work{Root};
  SmallVector<Use *> Edges;
  unsigned Rebound = 0;
  while (!Work.empty()) {
    auto *F = Work.pop_back_val();
    if (!Keep.insert(F).second)
      continue;
    if (Keep.size() > 128 || F->hasPersonalityFn())
      return reject("nontrivial-closure", F->getName());
    if (F != Root)
      methodLog() << "new-local " << F->getName() << "\n";
    Symbols Direct;
    if (!portable(*F, Direct))
      return reject("unsupported-edge", F->getName());
    for (auto &I : instructions(F))
      for (auto &U : I.operands()) {
        auto *G = dyn_cast<GlobalValue>(U.get());
        if (!G)
          continue;
        auto *Fn = dyn_cast<Function>(G);
        if (Fn && Fn->isIntrinsic()) {
          if (Fn->getIntrinsicID() == Intrinsic::threadlocal_address)
            return reject("tls", Fn->getName());
          continue;
        }
        if (G->isThreadLocal())
          return reject("tls", G->getName());
        if (auto *GV = dyn_cast<GlobalVariable>(G); literal(GV)) {
          Const.insert(GV);
          continue;
        }
        auto It = Refs.find(G->getName().str());
        if (It != Refs.end()) {
          if (It->second.ABI != contract(G)) {
            methodLog() << "base " << It->second.ABI << " new " << contract(G)
                   << "\n";
            return reject("binding-abi", G->getName());
          }
          if (isa<PHINode>(I))
            return reject("phi-operand", G->getName());
          Edges.push_back(&U);
          continue;
        }
        if (!Fn) {
          methodLog() << "data-edge " << I << "\n";
          G->print(methodLog());
          methodLog() << "\n";
          return reject("new-data", G->getName());
        }
        auto Reuse = EditInfo.Supplied.find(Fn->getName().str());
        if (Reuse != EditInfo.Supplied.end()) {
          if (!isa<CallInst>(I) || cast<CallInst>(I).getCalledFunction() != Fn ||
              Fn->hasDLLImportStorageClass() || Fn->isVarArg() ||
              contract(Fn) != Reuse->second.ABI)
            return reject("companion-abi", Fn->getName());
          Supplied[Fn] = Reuse->second.Export;
          Imports.insert(Fn);
          ++EditInfo.Hits;
          continue;
        }
        if (Fn->isDeclaration()) {
          if (!Fn->hasDLLImportStorageClass() ||
              Fn->getCallingConv() != CallingConv::C) {
            Fn->print(methodLog());
            return reject("unknown-declaration", Fn->getName());
          }
          if (Imports.insert(Fn).second)
            methodLog() << "new-import " << Fn->getName() << "\n";
          continue;
        }
        // An imported UE function belongs to the already loaded engine DLL, not
        // to the short-lived patch. Never allow an address of new private code
        // to escape.
        if (!isa<CallInst>(I) || cast<CallInst>(I).getCalledFunction() != Fn) {
          methodLog() << "address-operand " << I << "\n";
          return reject("escaping-new-code", G->getName());
        }
        if (!Fn->hasLinkOnceODRLinkage() && !Fn->hasInternalLinkage())
          return reject("new-nonlocal", Fn->getName());
        Work.push_back(Fn);
      }
  }
  if (EditInfo.Learn) {
    for (auto *F : Keep) {
      if (F == Root)
        continue;
      auto Key = F->getName();
      if (!F->hasLinkOnceODRLinkage() || F->isVarArg() || Key.empty() ||
          Key.contains('\t') || Key.contains('\n') || Key.contains('\r'))
        return reject("private-companion", Key);
      auto ABI = contract(F);
      EditInfo.Offered.emplace(Key.str(), Helper{ABI, "UEClingHelper_" + hash(S.Key + Key.str() + ABI)});
    }
  }
  for (const auto &[Fn, Export] : Supplied) {
    Fn->deleteBody();
    Fn->setComdat(nullptr);
    Fn->setLinkage(GlobalValue::ExternalLinkage);
    Fn->setName(Export);
    if (Fn->getName() != Export)
      return reject("duplicate-companion");
  }
  Item One{Root, 0, 0, {}};
  bool Edit = true;
  auto *T =
      table(M, S.Key, true, ArrayRef<Item>(One), ArrayRef<bool>(Edit), nullptr);
  // Optional test only. The entire base TU has exactly one resolver. Use an
  // unresolved name scoped to the verified TU for helper calls. The patch
  // linker supplies its address from one of this generation's active tables. No
  // previous DLL is involved.
  GlobalVariable *Common = nullptr;
  if (auto Id = sys::Process::GetEnv("UECLING_METHOD_SHARED_KEY")) {
    if (Id->size() != 64 ||
        Id->find_first_not_of("0123456789abcdef") != string::npos)
      return reject("common-resolver-id");
    auto Name = "UEClingCommon_" + *Id;
    if (M.getNamedValue(Name))
      return reject("common-name-in-use", Name);
    Common = new GlobalVariable(M, T->getValueType(), false,
                                GlobalValue::ExternalLinkage, nullptr, Name);
    Common->setAlignment(Align(8));
  }
  for (auto *F : Keep) {
    IRBuilder<> B(&*F->getEntryBlock().getFirstInsertionPt());
    DenseMap<GlobalValue *, Value *> Targets;
    Value *Resolve = nullptr;
    for (auto *U : Edges) {
      auto *I = cast<Instruction>(U->getUser());
      if (I->getFunction() != F)
        continue;
      auto *G = cast<GlobalValue>(U->get());
      auto *&Target = Targets[G];
      if (!Target) {
        auto It = Refs.find(G->getName().str());
        if (It == Refs.end())
          return false;
        if (!Resolve)
          Resolve = read(B, Common && F != Root ? Common : T, Address);
        Target = B.CreateCall(
            FunctionType::get(B.getPtrTy(), {B.getInt32Ty()}, false), Resolve,
            {B.getInt32(It->second.Number)});
        ++Rebound;
      }
      U->set(Target);
    }
  }
  for (auto &F : M)
    if (!Keep.contains(&F) && !F.isDeclaration())
      F.deleteBody();
  for (auto &G : M.globals())
    if (&G != T && !Const.contains(&G) && G.hasInitializer())
      G.setInitializer(nullptr);
  for (auto &A : M.aliases())
    A.dropAllReferences();
  for (auto &A : make_early_inc_range(M.aliases())) {
    A.removeDeadConstantUsers();
    if (!A.use_empty())
      return reject("alias", A.getName());
    A.eraseFromParent();
  }
  const bool RetainLiterals =
      Common &&
      sys::Process::GetEnv("UECLING_METHOD_LITERAL_COMDAT").has_value();
  unsigned SharedLiterals = 0;
  for (auto &G : make_early_inc_range(M.globals())) {
    if (&G == T || (&G == Common && !G.use_empty()))
      continue;
    if (Const.contains(&G)) {
      // Preserve Clang's original MS-ABI string COMDAT when the compiler
      // already guarantees address insignificance and link-once semantics. Do
      // not promote named globals, new storage, mutable data or local-address
      // constants.
      if (RetainLiterals && literal(&G) && G.hasLinkOnceODRLinkage() &&
          G.hasComdat() && G.getComdat()->getSelectionKind() == Comdat::Any &&
          G.getDLLStorageClass() == GlobalValue::DefaultStorageClass) {
        ++SharedLiterals;
        continue;
      }
      G.setComdat(nullptr);
      G.setDLLStorageClass(GlobalValue::DefaultStorageClass);
      G.setName("UEClingLiteral");
      G.setLinkage(GlobalValue::PrivateLinkage);
      continue;
    }
    G.removeDeadConstantUsers();
    if (!G.use_empty())
      return reject("unbound-storage", G.getName());
    G.eraseFromParent();
  }
  for (auto &F : make_early_inc_range(M)) {
    if (Keep.contains(&F)) {
      F.setComdat(nullptr);
      F.setDLLStorageClass(GlobalValue::DefaultStorageClass);
      F.setLinkage(GlobalValue::InternalLinkage);
      F.setName("UEClingChange." + F.getName());
    } else if (!F.isIntrinsic() && !Imports.contains(&F)) {
      F.removeDeadConstantUsers();
      if (!F.use_empty())
        return reject("unbound-function", F.getName());
      F.eraseFromParent();
    }
  }
  for (StringRef N : {"llvm.linker.options", "llvm.dependent-libraries"})
    if (auto *Meta = M.getNamedMetadata(N))
      M.eraseNamedMetadata(Meta);
  if (RetainLiterals)
    methodLog() << "shared-literals " << SharedLiterals << "/" << Const.size()
           << "\n";
  methodLog() << "patch " << Name << " id=" << S.Key << " locals=" << Keep.size() - 1
         << " imports=" << Imports.size() << " literals=" << Const.size()
         << " rebound=" << Rebound << "\n";
  return true;
}
} // namespace
bool transfer(clang::CompilerInstance &CI, llvm::Module &M, bool Patch,
              llvm::StringRef Filename, MethodEdit *Request = nullptr) {
  if (!M.getTargetTriple().isWindowsMSVCEnvironment() ||
      M.getTargetTriple().getArch() != llvm::Triple::x86_64 ||
      CI.getLangOpts().CXXExceptions ||
      CI.getCodeGenOpts().OptimizationLevel != 0 || !M.ifunc_empty() ||
      !M.getModuleInlineAsm().empty() ||
      M.getDataLayout().getPointerSize() != 8)
    return false;
  MethodEdit Single;
  if (Patch && !Request) {
    Single.Name = llvm::sys::Process::GetEnv("UECLING_METHOD_REOPEN_MEMBER").value_or("");
    Single.Source = llvm::sys::Process::GetEnv("UECLING_METHOD_EDITED_SOURCE");
    Single.Checksum = llvm::sys::Process::GetEnv("UECLING_METHOD_EDITED_MD5");
    Request = &Single;
  }
  llvm::SaveAndRestore<llvm::raw_ostream *> Restore(MethodReport, Request ? Request->Report : nullptr);
  bool Ok = Patch ? change(M, Filename, *Request) : base(M, Filename);
  return Ok && !llvm::verifyModule(M, &methodLog());
}
} // namespace uecling::reload
