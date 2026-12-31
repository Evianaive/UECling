// One process handles a serial stream of independent clang -M jobs. Only
// immutable VFS observations survive. No preprocessor or AST state survives.
#include "FileFrontend.h"
#include "clang/Driver/Driver.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Frontend/CompilerInvocation.h"
#include "clang/Frontend/FrontendActions.h"
#include "clang/Frontend/TextDiagnosticBuffer.h"
#include "clang/Frontend/Utils.h"
#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/Preprocessor.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/Allocator.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/VirtualFileSystem.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <iostream>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>
#include <windows.h>

namespace {
using namespace clang;
namespace vfs = llvm::vfs;
namespace fs = std::filesystem;
using Buffer = std::unique_ptr<llvm::MemoryBuffer>;
using File = std::unique_ptr<vfs::File>;
using Status = vfs::Status;
using Vfs = llvm::IntrusiveRefCntPtr<vfs::FileSystem>;
using Clock = std::chrono::steady_clock;

// Bounds are per process and per Editor session, not per input.
constexpr size_t MaxPaths = 32768;
constexpr size_t MaxBytes = 64 * 1024 * 1024;

struct CachedFile {
  Status Info;
  std::string Name;
  Buffer Data;
};

class Snapshot final : public vfs::File {
  const CachedFile &Entry;
  Status Info;
public:
  explicit Snapshot(const CachedFile &E) : Entry(E), Info(E.Info) {}
  llvm::ErrorOr<Status> status() override { return Info; }
  llvm::ErrorOr<std::string> getName() override { return Entry.Name; }
  void setPath(const llvm::Twine &Path) override { Info = Status::copyWithNewName(Info, Path); }
  std::error_code close() override { return {}; }
  llvm::ErrorOr<Buffer> getBuffer(const llvm::Twine &Name, int64_t, bool, bool Volatile) override {
    if (Volatile)
      return vfs::getRealFileSystem()->getBufferForFile(Entry.Info.getName(), -1, true, true);
    // The snapshot is owned by the service until after CompilerInstance teardown.
    return llvm::MemoryBuffer::getMemBuffer(Entry.Data->getBuffer(), Name.str());
  }
};

class NativeFiles final : public vfs::ProxyFileSystem {
  std::vector<std::string> Roots;
  llvm::StringMap<llvm::ErrorOr<Status>> Stats;
  llvm::StringMap<CachedFile> Files;
  std::unordered_set<uint64_t> Ids;
  size_t Bytes = 0;

  // Never normalize '..', resolve aliases or change the spelling given to
  // Clang. Use the original spelling as the key and skip uncertain paths.
  bool tracked(llvm::StringRef Path) const {
    if (Roots.empty() || Path.size() < 4 || Path[1] != ':' || Path.size() >= 248)
      return false;
    std::string Name = Path.str();
    std::replace(Name.begin(), Name.end(), '\\', '/');
    llvm::StringRef P(Name);
    if (P[2] != '/' || P.contains("//") || P.contains("./") || P.contains(" /") ||
        P.ends_with(".") || P.ends_with(" ") || P.drop_front(2).find_first_of(":~?*") != P.npos)
      return false;
    for (const auto &Prefix : Roots)
      if (P.starts_with(Prefix))
        return true;
    return false;
  }

  // LLVM's Windows UniqueID can be a hash of an NT path. A USN record
  // instead carries the real 64-bit file index, including its sequence.
  using Guard = std::unique_ptr<void, decltype(&CloseHandle)>;
  Guard guardFile(llvm::StringRef Path) {
    auto Wide = fs::u8path(Path.begin(), Path.end());
    // NTFS can coalesce several writes into one USN until the last writer
    // closes. As in BinaryUsn, a file open for writing cannot seed the cache.
    // No guard survives the read. A sharing violation just uses normal Clang.
    HANDLE H = CreateFileW(Wide.c_str(), GENERIC_READ, FILE_SHARE_READ,
                           nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    Guard Handle(H == INVALID_HANDLE_VALUE ? nullptr : H, CloseHandle);
    if (!Handle)
      return Handle;
    BY_HANDLE_FILE_INFORMATION Info{};
    BOOL Valid = GetFileInformationByHandle(H, &Info);
    if (!Valid || (Info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) || Info.nNumberOfLinks != 1)
      return Guard(nullptr, CloseHandle);
    uint64_t Id = (uint64_t(Info.nFileIndexHigh) << 32) | Info.nFileIndexLow;
    if (!Id)
      return Guard(nullptr, CloseHandle);
    Ids.insert(Id);
    return Handle;
  }

public:
  NativeFiles() : ProxyFileSystem(vfs::getRealFileSystem()) {}
  size_t StatHits = 0, FileHits = 0;
  size_t bytes() const { return Bytes; }
  size_t paths() const { return Stats.size() + Files.size(); }

  bool prepare(std::vector<std::string> Next, bool Reset, const llvm::json::Array &Changed) {
    if (!Reset && Next == Roots) {
      for (const auto &Value : Changed) {
        uint64_t Id = 0;
        auto Text = Value.getAsString();
        if (!Text || Text->getAsInteger(10, Id) || Ids.count(Id)) {
          Reset = true;
          break;
        }
      }
    } else {
      Reset = true;
    }
    if (Reset) {
      Files.clear();
      Stats.clear();
      Ids.clear();
      Bytes = 0;
      Roots = std::move(Next);
    }
    FileHits = StatHits = 0;
    return Reset;
  }

  llvm::ErrorOr<Status> status(const llvm::Twine &Name) override {
    const auto Key = Name.str();
    auto It = Stats.find(Key);
    if (It != Stats.end()) {
      ++StatHits;
      return It->second;
    }
    auto Result = ProxyFileSystem::status(Name);
    if (paths() >= MaxPaths || !tracked(Key))
      return Result;
    // Only remember negative lookups and directories. Positive file metadata
    // is kept only when the backing file can be identified on NTFS.
    if ((!Result && (Result.getError() == std::errc::no_such_file_or_directory ||
                     Result.getError() == std::errc::not_a_directory)) ||
        (Result && (Result->isDirectory() || (Result->isRegularFile() && guardFile(Key)))))
      Stats.try_emplace(Key, Result);
    return Result;
  }

  llvm::ErrorOr<File> openFileForRead(const llvm::Twine &Name) override {
    const auto Key = Name.str();
    auto It = Files.find(Key);
    if (It != Files.end()) {
      ++FileHits;
      return File(std::make_unique<Snapshot>(It->second));
    }
    auto Result = ProxyFileSystem::openFileForRead(Name);
    if (!Result || paths() >= MaxPaths || Bytes >= MaxBytes || !tracked(Key))
      return Result;
    auto &Open = *Result;
    auto Info = Open->status();
    if (!Info || !Info->isRegularFile() || Info->getSize() > MaxBytes - Bytes)
      return Result;
    auto RealName = Open->getName();
    auto Guarded = guardFile(Key);
    if (!RealName || !Guarded)
      return Result;
    auto Memory = Open->getBuffer(Key, Info->getSize(), true, true);
    if (!Memory || (*Memory)->getBufferSize() != Info->getSize())
      return ProxyFileSystem::openFileForRead(Name);
    // Volatile reads above avoid retaining a file mapping or any file handle.
    auto Copy = llvm::MemoryBuffer::getMemBufferCopy((*Memory)->getBuffer(), Key);
    Bytes += Copy->getBufferSize();
    auto Insert = Files.try_emplace(Key, CachedFile{*Info, *RealName, std::move(Copy)});
    return File(std::make_unique<Snapshot>(Insert.first->second));
  }
};

// A failed __has_include is absent from a make dependency list. Inspect
// the *expanded* spelling, including names produced by macro concatenation.
// The sidecar is evidence for reusing this discovery action, never an input
// to object code generation.
struct Evidence {
  bool Closed = true;
  int64_t Terminator = 0;
  llvm::json::Array Macros;
  llvm::json::Array UndefinedAtEnd;
  llvm::json::Array Forbidden;
  llvm::json::Array Numbers;
  llvm::json::Array InactiveIdentifiers;

  void check(llvm::StringRef Name) {
    if (Name.empty() || Name.starts_with("/") || Name.starts_with("\\") ||
        Name.contains(':') || Name.contains("..") || Name.contains('~'))
      Closed = false;
  }
};

class QueryObserver final : public PPCallbacks {
  Evidence &Info;
public:
  explicit QueryObserver(Evidence &E) : Info(E) {}
  void HasInclude(SourceLocation, StringRef Name, bool, OptionalFileEntryRef,
                  SrcMgr::CharacteristicKind) override {
    Info.check(Name);
  }
  void HasEmbed(SourceLocation, StringRef, bool, OptionalFileEntryRef) override {
    Info.Closed = false;
  }
  void EmbedDirective(SourceLocation, StringRef, bool, OptionalFileEntryRef,
                      const LexEmbedParametersResult &) override {
    Info.Closed = false;
  }
};

class DiscoveryAction final : public PreprocessOnlyAction {
  Evidence *Info;

  void ExecuteAction() override {
    if (!Info)
      return PreprocessOnlyAction::ExecuteAction();
    auto &PP = getCompilerInstance().getPreprocessor();
    auto &SM = PP.getSourceManager();
    PP.addPPCallbacks(std::make_unique<QueryObserver>(*Info));
    // Remember only final numeric tokens spelled directly in the main file.
    // Macro arguments, pasted tokens and replacement lists are ineligible.
    PP.setTokenWatcher([this, &SM](const Token &T) {
      // A name such as X in Vector.X may have been defined and then
      // undefined in a header. Record only directly spelled identifiers at
      // which Clang saw no active definition. EOF state alone is insufficient.
      if (!T.getLocation().isFileID() || T.needsCleaning())
        return;
      if (T.is(tok::identifier)) {
        const auto *II = T.getIdentifierInfo();
        if (II && II->hadMacroDefinition() && !II->hasMacroDefinition() &&
            !II->isPoisoned() && !T.isExpandDisabled() &&
            Info->InactiveIdentifiers.size() < 8192 &&
            SM.isWrittenInMainFile(T.getLocation()))
          Info->InactiveIdentifiers.emplace_back(
              static_cast<int64_t>(SM.getFileOffset(T.getLocation())));
        return;
      }
      if (!T.isOneOf(tok::numeric_constant, tok::semi, tok::r_brace) ||
          !SM.isWrittenInMainFile(T.getLocation()))
        return;
      const int64_t Offset = SM.getFileOffset(T.getLocation());
      if (!T.is(tok::numeric_constant)) {
        // The consumer also verifies the byte here and that only whitespace
        // follows in the old file. A brace in a comment or macro cannot
        // authorize appending a declaration.
        if (T.getLength() == 1)
          Info->Terminator = Offset + 1;
        return;
      }
      if (Info->Numbers.size() >= 32768)
        Info->Closed = false;
      else
        Info->Numbers.emplace_back(Offset);
    });
    PreprocessOnlyAction::ExecuteAction();
    PP.setTokenWatcher(nullptr);
    // Record names, never definitions. Even a macro never expanded by the
    // old source can become relevant in the very next body edit.
    if (Info->Closed) {
      size_t NameBytes = 0;
      for (const auto &Item : PP.macros(false)) {
        auto Name = Item.first->getName();
        NameBytes += Name.size();
        if (Info->Macros.size() >= 65536 || NameBytes > 1024 * 1024) {
          Info->Closed = false;
          break;
        }
        // This iterator walks macro history. A header may already have
        // undone its definition (e.g. a temporary Windows SDK workaround).
        // Keep the entire history for edits in the middle of the file.
        // Only an unchanged file with appended code may use the EOF state.
        if (!Item.first->hasMacroDefinition())
          Info->UndefinedAtEnd.emplace_back(Name.str());
        // The CompilerInstance and its IdentifierTable die before the reply.
        Info->Macros.emplace_back(Name.str());
      }
      // GCC poison is a property of the identifier, not the macro. It can
      // be set by an expanded pragma and outlive #undef. Never exempt these
      // names when checking a new statement at the end of the source.
      if (Info->Closed) {
        for (const auto &Entry : PP.getIdentifierTable()) {
          const IdentifierInfo *II = Entry.second;
          if (!II || !II->isPoisoned())
            continue;
          auto Name = II->getName();
          NameBytes += Name.size();
          if (Info->Forbidden.size() >= 65536 || NameBytes > 1024 * 1024) {
            Info->Closed = false;
            break;
          }
          Info->Forbidden.emplace_back(Name.str());
        }
      }
    }
  }

public:
  explicit DiscoveryAction(Evidence *E) : Info(E) {}
};

bool scanDependencies(llvm::StringRef Response, Vfs FS, Evidence *Info) {
  llvm::BumpPtrAllocator Storage;
  std::string FileArg = ("@" + Response).str();
  SmallVector<const char *, 256> Args{FileArg.c_str()};
  if (auto Err = driver::expandResponseFiles(Args, false, Storage)) {
    llvm::errs() << llvm::toString(std::move(Err)) << '\n';
    return false;
  }
  TextDiagnosticBuffer Messages;
  auto Invocation = uecling::fileInvocation(Args, Messages);
  if (!Invocation || Invocation->getFrontendOpts().ProgramAction != frontend::RunPreprocessorOnly)
    return false;
  // A one-shot cc1 may leak on exit. This process accepts more requests.
  Invocation->getFrontendOpts().DisableFree = false;
  CompilerInstance CI(std::move(Invocation), uecling::fileContainers());
  CI.createVirtualFileSystem(std::move(FS), &Messages);
  CI.createDiagnostics();
  Messages.FlushDiagnostics(CI.getDiagnostics());
  DiscoveryAction Action(Info);
  return CI.ExecuteAction(Action);
}
} // namespace

int RunDependencyScanSession() {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
  auto FS = llvm::makeIntrusiveRefCnt<NativeFiles>();
  llvm::outs() << "UEClingScan/1\n";
  llvm::outs().flush();
  std::string Line;
  while (std::getline(std::cin, Line)) {
    if (Line.size() > 4 * 1024 * 1024)
      return 65;
    auto Request = llvm::json::parse(Line);
    if (!Request) {
      llvm::consumeError(Request.takeError());
      return 65;
    }
    auto *Object = Request->getAsObject();
    if (!Object)
      return 65;
    auto Serial = Object->getInteger("serial");
    auto Response = Object->getString("response");
    auto Log = Object->getString("log");
    auto Reset = Object->getBoolean("reset");
    auto *Directories = Object->getArray("roots");
    auto *Changes = Object->getArray("changed");
    if (!Serial || !Response || !Log || !Reset || !Directories || !Changes)
      return 65;
    std::vector<std::string> Roots;
    for (auto &Value : *Directories) {
      auto Root = Value.getAsString();
      if (!Root || !Root->ends_with("/") || Root->size() <= 3)
        return 65;
      Roots.emplace_back(Root->str());
    }
    auto Trace = fs::u8path(Log->begin(), Log->end());
    FILE *Stream = nullptr;
    if (_wfreopen_s(&Stream, Trace.c_str(), L"wt", stderr) || !Stream)
      return 66;
    auto Start = Clock::now();
    bool Cold = FS->prepare(std::move(Roots), *Reset, *Changes);
    Evidence Info;
    bool Prove = Object->getBoolean("proof").value_or(false);
    bool Success = scanDependencies(*Response, FS, Prove ? &Info : nullptr);
    llvm::errs().flush();
    if (std::fflush(stderr) != 0 || _wfreopen_s(&Stream, L"NUL", L"wt", stderr))
      return 66;
    double Elapsed = std::chrono::duration<double, std::milli>(Clock::now() - Start).count();
    llvm::json::Object Result{{"serial", *Serial}, {"ok", Success}, {"reset", Cold},
                              {"paths", int64_t(FS->paths())}, {"bytes", int64_t(FS->bytes())},
                              {"status_hits", int64_t(FS->StatHits)}, {"file_hits", int64_t(FS->FileHits)},
                              {"ms", Elapsed}};
    if (Success && Prove)
      Result["proof"] = llvm::json::Object{{"closed", Info.Closed}, {"macros", std::move(Info.Macros)},
                                           {"undefined_at_end", std::move(Info.UndefinedAtEnd)},
                                           {"forbidden", std::move(Info.Forbidden)},
                                           {"inactive_identifiers", std::move(Info.InactiveIdentifiers)},
                                           {"terminator", Info.Terminator}, {"numbers", std::move(Info.Numbers)}};
    llvm::outs() << llvm::json::Value(std::move(Result)) << '\n';
    llvm::outs().flush();
  }
  return 0;
}
