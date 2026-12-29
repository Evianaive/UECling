// Private to the method clone frontend. An auxiliary object supplies ordinary
// relocatable direct calls in the next patch. No addresses cross generations.
namespace uecling::methods {
static bool loadCompanion(llvm::StringRef Filename, reload::MethodEdit &Edit) {
  auto In = llvm::MemoryBuffer::getFile(Filename);
  if (!In || (*In)->getBufferSize() > 2 * 1024 * 1024)
    return false;
  llvm::SmallVector<llvm::StringRef> Lines;
  (*In)->getBuffer().split(Lines, '\n', -1, false);
  if (Lines.size() < 2 || Lines.size() > 129)
    return false;
  Edit.Slot = Lines.front().str();
  for (auto Row : llvm::ArrayRef<llvm::StringRef>(Lines).drop_front()) {
    auto [Name, Rest] = Row.split('\t');
    auto [ABI, Export] = Rest.split('\t');
    if (Name.empty() || ABI.empty() ||
        Export != "UEClingHelper_" + reload::hash(Edit.Slot + Name.str() + ABI.str()) ||
        !Edit.Supplied.emplace(Name.str(), reload::Helper{ABI.str(), Export.str()}).second)
      return false;
  }
  return true;
}

static bool emitCompanion(clang::CompilerInstance &CI, llvm::Module &M,
                          const reload::MethodEdit &Edit, const std::string &Output) {
  if (Edit.Offered.empty())
    return true;
  auto Copy = llvm::CloneModule(M);
  llvm::GlobalVariable *Table = nullptr;
  for (auto &G : Copy->globals()) {
    if (G.getName() == "UEClingDelta_" + Edit.Slot) {
      if (Table)
        return false;
      Table = &G;
    } else if (G.isThreadLocal() || (!G.isConstant() && G.hasInitializer()))
      return false;
  }
  if (!Table || !Table->hasInitializer())
    return false;
  // The patch OBJ owns the table. Its companion can refer to this table
  // through the linker but must never install a second copy.
  Table->setInitializer(nullptr);
  Table->setDLLStorageClass(llvm::GlobalValue::DefaultStorageClass);
  Table->removeDeadConstantUsers();
  unsigned Retained = 0, Removed = 0;
  for (auto &F : llvm::make_early_inc_range(*Copy)) {
    if (F.isDeclaration())
      continue;
    auto Key = F.getName();
    if (!Key.consume_front("UEClingChange."))
      return false;
    auto It = Edit.Offered.find(Key.str());
    if (It == Edit.Offered.end()) {
      F.removeDeadConstantUsers();
      if (!F.use_empty())
        return false;
      F.eraseFromParent();
      ++Removed;
    } else {
      F.setLinkage(llvm::GlobalValue::ExternalLinkage);
      F.setName(It->second.Export);
      if (F.getName() != It->second.Export)
        return false;
      ++Retained;
    }
  }
  if (Retained != Edit.Offered.size() || Removed != 1 || llvm::verifyModule(*Copy, Edit.Report))
    return false;
  std::error_code EC;
  auto Out = std::make_unique<llvm::raw_fd_ostream>(Output + ".helper.obj", EC);
  if (EC)
    return false;
  clang::emitBackendOutput(CI, CI.getCodeGenOpts(), CI.getTarget().getDataLayoutString(),
                           Copy.get(), clang::Backend_EmitObj, CI.getVirtualFileSystemPtr(), std::move(Out));
  if (CI.getDiagnostics().hasErrorOccurred())
    return false;
  llvm::raw_fd_ostream Index(Output + ".helper.tsv", EC);
  if (EC)
    return false;
  Index << Edit.Slot << "\n";
  for (const auto &[Name, Entry] : Edit.Offered)
    Index << Name << "\t" << Entry.ABI << "\t" << Entry.Export << "\n";
  Index.close();
  bool OK = !Index.has_error();
  Index.clear_error();
  return OK;
}
} // namespace uecling::methods
