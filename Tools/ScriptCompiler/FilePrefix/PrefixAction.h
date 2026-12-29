// Pause on a main-file identifier at the head of a declaration. Completed
// definitions in the frozen byte range are reusable. No token after that
// identifier can reach the parser before dispatch.
#pragma once
#include "PrefixSpan.h"
#include "clang/Lex/Lexer.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/Support/MemoryBuffer.h"
#include <cstring>

namespace uecling::prefix {
using namespace clang;

inline bool mapInput(CompilerInvocation &Plan, llvm::StringRef Source, FilePrefix &Job) {
  const auto Size = Job.Initial.size();
  const auto &CodeGen = Plan.getCodeGenOpts();
  if (!CodeGen.EmitCodeView || CodeGen.EmbedSource || !CodeGen.DebugPrefixMap.empty() ||
      Size >= 64u * 1024u * 1024u || Job.Fixed.empty() ||
      !llvm::StringRef(Job.Initial).starts_with(Job.Fixed))
    return false;
  Job.Initial.resize(Size + span::Extra, '\0');
  span::Target = Job.Initial.data();
  auto File = llvm::MemoryBuffer::getMemBuffer({span::Target, Size}, Source);
  Plan.getPreprocessorOpts().addRemappedFile(Source, File.release());
  return true;
}

// Keep successful probes as well as .d files. For instance a positive
// __has_include can influence preprocessing without actually reading a file.
struct Observed {
  llvm::StringSet<> Names;
  bool Volatile = false, Frozen = false;
  void add(const llvm::Twine &Path) {
    if (Frozen || Volatile)
      return;
    auto Name = Path.str();
    if (Names.size() >= 32768 || Name.size() > 32768 || !llvm::json::isUTF8(Name))
      Volatile = true;
    else
      Names.insert(Name);
  }

  bool freeze(trace::Record &Log, llvm::StringRef Output) {
    if (Volatile || Log.Truncated)
      return false;
    Frozen = true;
    llvm::json::Array Paths;
    for (const auto &Name : Names)
      Paths.push_back(Name.getKey().str());
    std::error_code EC;
    llvm::raw_fd_ostream Out((Output + ".inputs").str(), EC);
    if (EC)
      return false;
    Out << llvm::json::Value(llvm::json::Object{
        {"version", 1}, {"paths", std::move(Paths)}, {"misses", llvm::json::Array(Log.Misses)}}) << '\n';
    Out.close();
    bool OK = !Out.has_error();
    Out.clear_error();
    Names.clear();
    return OK;
  }
};

class Files final : public llvm::vfs::ProxyFileSystem {
  Observed &Seen;
public:
  Files(llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> FS, Observed &Seen)
      : ProxyFileSystem(std::move(FS)), Seen(Seen) {}
  llvm::ErrorOr<llvm::vfs::Status> status(const llvm::Twine &Name) override {
    auto Result = ProxyFileSystem::status(Name);
    if (Result)
      Seen.add(Name);
    return Result;
  }
  llvm::ErrorOr<std::unique_ptr<llvm::vfs::File>> openFileForRead(const llvm::Twine &Name) override {
    auto Result = ProxyFileSystem::openFileForRead(Name);
    if (Result)
      Seen.add(Name);
    return Result;
  }
  bool exists(const llvm::Twine &Name) override {
    if (Seen.Frozen)
      return ProxyFileSystem::exists(Name);
    auto Result = status(Name);
    if (!Result)
      Seen.Volatile = true;
    return Result && Result->exists();
  }
};

class TimeMacros final : public PPCallbacks {
  Observed &Seen;
public:
  explicit TimeMacros(Observed &Seen) : Seen(Seen) {}
  void MacroExpands(const Token &Tok, const MacroDefinition &, SourceRange,
                    const MacroArgs *) override {
    auto *ID = Tok.getIdentifierInfo();
    if (ID && ID->getName() == "__TIMESTAMP__")
      Seen.Volatile = true;
  }
};

template <typename Frontend = EmitObjAction> class Suspension : public Frontend {
protected:
  FilePrefix &Job;
  virtual bool prepare(CompilerInstance &) { return true; }
  virtual bool resume(CompilerInstance &) { return true; }
private:
  trace::Record &Log;
  Observed &Seen;
  llvm::StringRef Output;
  bool Tried = false;

  void stop(CompilerInstance &CI, const Token &Tok) {
    auto &SM = CI.getSourceManager();
    auto &PP = CI.getPreprocessor();
    const auto Loc = Tok.getLocation();
    if (Tried || !Loc.isFileID() || Tok.isAnnotation() || !SM.isWrittenInMainFile(Loc))
      return;
    const size_t Cut = Job.Fixed.size();
    const size_t Offset = SM.getFileOffset(Loc) + Tok.getLength();
    if (Offset + 1 != Cut)
      return;
    Tried = true;
    const auto FID = SM.getMainFileID();
    auto Entry = SM.getFileEntryRefForID(FID);
    auto *Current = PP.getCurrentLexer();
    auto Old = SM.getBufferData(FID);
    if (!Entry || !Current || Current != PP.getCurrentFileLexer() || Current->getFileID() != FID ||
        CI.getDiagnostics().hasErrorOccurred() || PP.SawDateOrTime() ||
        &SM.getSLocEntry(FID).getFile().getContentCache() != span::Reserved ||
        Old.data() != span::Target || SM.getFileIDSize(FID) != Old.size())
      return;
    auto *Lex = static_cast<Lexer *>(Current);
    if (Lex->isPragmaLexer() || Lex->getBuffer().data() != Old.data() ||
        Lex->getBuffer().size() != Old.size() || Lex->getCurrentBufferOffset() != Offset)
      return;

    if (!prepare(CI) || CI.getDiagnostics().hasErrorOccurred())
      return;
    // File handles opened during prewarming are local to the owner process.
    llvm::SmallVector<OptionalFileEntryRef, 128> Entries;
    CI.getFileManager().GetUniqueIDMapping(Entries);
    for (auto &File : Entries)
      if (File)
        File->closeFile();
    if (!Seen.freeze(Log, Output))
      return;
    Job.AwaitChild();
    if (!resume(CI))
      return;
    // Only the child gets here. Do not change the saved token, its following
    // whitespace, or the address of the buffer held by the active lexer.
    llvm::StringRef Next(Job.Edit);
    if (!Next.starts_with(Job.Fixed) || Next.size() > Job.Initial.size() || Next.contains('\0'))
      return;
    const unsigned Actual = unsigned(Next.size());
    std::memcpy(Job.Initial.data() + Cut, Next.data() + Cut, Actual - Cut);
    Job.Initial.data()[Actual] = '\0';
    llvm::StringRef Now(span::Target, Actual);
    Entry->updateFileEntryBufferSize(Actual);
    SM.overrideFileContents(*Entry, llvm::MemoryBuffer::getMemBuffer(Now, Entry->getName()));
    span::End = Now.end();
    Lex->seek(unsigned(Offset), false);
    span::End = nullptr;
    Job.Accepted = SM.getFileIDSize(FID) == Actual && SM.getBufferData(FID).size() == Actual &&
        Entry->getSize() == Actual && Lex->getBuffer().size() == Actual &&
        SM.getFileOffset(SM.getLocForEndOfFile(FID)) == Actual;
    span::MainSize = Actual;
    span::ObjectPath = Job.Output.c_str();
  }

protected:
  bool BeginSourceFileAction(CompilerInstance &CI) override {
    if (!Frontend::BeginSourceFileAction(CI))
      return false;
    auto &PP = CI.getPreprocessor();
    PP.addPPCallbacks(std::make_unique<trace::Includes>(CI.getSourceManager(), Log));
    PP.addPPCallbacks(std::make_unique<TimeMacros>(Seen));
    PP.setTokenWatcher([this, &CI](const Token &Tok) { stop(CI, Tok); });
    return true;
  }
public:
  Suspension(FilePrefix &Job, trace::Record &Log, Observed &Seen, llvm::StringRef Output)
      : Job(Job), Log(Log), Seen(Seen), Output(Output) {}
};
using Action = Suspension<>;
} // namespace uecling::prefix
