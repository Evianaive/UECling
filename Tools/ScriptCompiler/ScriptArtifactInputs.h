// Inputs for a single, self-contained Script Blueprint DLL. Nothing from
// an incremental Notebook session is replayed. Lack of evidence is a miss.
#pragma once

#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/Preprocessor.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/BLAKE3.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "ScriptInputJournal.h"

namespace uecling::sbp {
using namespace llvm;

inline std::string digest(StringRef Data) {
  return toHex(BLAKE3::hash(arrayRefFromStringRef(Data)));
}

inline bool hex(StringRef Text, size_t Size = 64) {
  return Text.size() == Size && llvm::all_of(Text, [](char C) { return isHexDigit(C); });
}

inline bool missing(std::error_code EC) {
  return EC == std::errc::no_such_file_or_directory || EC == std::errc::not_a_directory;
}

inline std::string absolute(const Twine &Path) {
  SmallString<256> Full;
  Path.toVector(Full);
  if (Full.empty() || sys::fs::make_absolute(Full) || Full.size() > 32767 ||
      StringRef(Full).contains('\0') || !json::isUTF8(Full))
    return {};
  sys::path::native(Full);
  return Full.str().str();
}

// Preserve file identity as well as bytes. Two equal headers becoming aliases
// can change the behaviour of #pragma once.
inline std::string identity(sys::fs::UniqueID ID) {
  return std::to_string(ID.getDevice()) + "-" + std::to_string(ID.getFile());
}

struct Observation {
  std::string Kind, Hash;
};

// Optional read-only checks in a non-cloning service. It never receives
// script code or a write destination. A transport miss runs the same checks
// in the calling thread as before.
struct PathCheck {
  StringRef Full, Kind, Hash;
};
struct CheckService {
  virtual ~CheckService() = default;
  virtual std::optional<size_t> firstMismatch(ArrayRef<PathCheck> Paths) = 0;
};

struct Inputs {
  static constexpr size_t MaxPaths = 300000, MaxBytes = 64 * 1024 * 1024;
  struct BinaryProof {
    std::string Hash, Stamp;
  };
  using BinaryProofs = StringMap<BinaryProof>;
  StringMap<Observation> Paths;
  BinaryProofs Verified;
  size_t Reused = 0;
  std::string Reason;
  bool Active = false;

  void stop(StringRef Why) {
    Active = false;
    if (Reason.empty())
      Reason = Why.str();
  }

  void observe(StringRef Full, StringRef Kind, StringRef Hash = {}) {
    if (!Active)
      return;
    if (Full.empty() || Paths.size() >= MaxPaths) {
      stop("path-limit");
      return;
    }
    auto &Item = Paths[Full];
    if ((!Item.Kind.empty() && Item.Kind != Kind) ||
        (!Hash.empty() && !Item.Hash.empty() && Item.Hash != Hash)) {
      stop("unstable-input");
      return;
    }
    Item.Kind = Kind.str();
    if (!Hash.empty())
      Item.Hash = Hash.str();
  }

  void record(StringRef Full, const ErrorOr<vfs::Status> &Status) {
    // IncrementalCompilerBuilder remaps this reserved, invalid Windows
    // filename to an in-memory buffer. Its contents belong to the code key.
    if (sys::path::filename(Full) == "<<< inputs >>>")
      return;
    if (!Status) {
      // Some Windows VFS paths fail open with EINVAL (e.g. a probe
      // relative to the in-memory TU). Only accept a physical ENOENT.
      sys::fs::file_status Disk;
      if (missing(Status.getError()) ||
          (Status.getError() == std::errc::invalid_argument && missing(sys::fs::status(Full, Disk))))
        observe(Full, "-");
      else
        stop((Twine("inaccessible-input:") + Twine(Status.getError().value()) + ":" + Full).str());
    } else if (Status->isDirectory())
      observe(Full, "d");
    else if (Status->isRegularFile())
      observe(Full, identity(Status->getUniqueID()));
    else
      stop("unsupported-input");
  }

  // A successful __has_include need not read the file. Hash it too, and check
  // actual Clang buffers against the final filesystem before publishing.
  static bool check(StringRef Full, Observation &Item, std::string *Capture = nullptr,
                    StringRef ExpectedStamp = {}, size_t *Hits = nullptr,
                    const BinaryProof *Prior = nullptr) {
    // Windows access() uses GetFileAttributesW. The Exist mode turns
    // permission errors into ENOENT, so use the error-preserving query.
    if (Item.Kind == "-")
      return missing(sys::fs::access(Full, sys::fs::AccessMode::Execute));
    sys::fs::file_status Status;
    BinaryInput Binary;
    const bool Open = Item.Kind != "d" && (Capture || !ExpectedStamp.empty()) && Binary.open(Full);
    if (Open ? sys::fs::status(Binary.File, Status) : sys::fs::status(Full, Status))
      return false;
    if (Item.Kind == "d")
      return sys::fs::is_directory(Status);
    if (!sys::fs::is_regular_file(Status) || Item.Kind != identity(Status.getUniqueID()))
      return false;
    const std::string Stamp = Open ? Binary.stamp() : std::string();
    // The partial edit already checked the previous image in this child.
    // Reopen without writers and recheck file identity AND the current stamp
    // before carrying the same digest into the next receipt. A byte hash
    // observed by Clang itself always has to agree, even on this path.
    if (Prior && Capture && !Stamp.empty() && Stamp == Prior->Stamp) {
      if (!Item.Hash.empty() && Item.Hash != Prior->Hash)
        return false;
      Item.Hash = Prior->Hash;
      *Capture = Stamp;
      if (Hits)
        ++*Hits;
      return true;
    }
    if (!Stamp.empty() && Stamp == ExpectedStamp && !Item.Hash.empty()) {
      if (Hits)
        ++*Hits;
      return true;
    }
    auto Data = Open ? MemoryBuffer::getOpenFile(Binary.File, Full, Status.getSize(), false)
                     : MemoryBuffer::getFile(Full, false, false);
    if (!Data)
      return false;
    const auto Hash = digest((*Data)->getBuffer());
    if (Item.Hash.empty())
      Item.Hash = Hash;
    if (Capture && !Stamp.empty() && Item.Hash == Hash && Stamp == Binary.stamp())
      *Capture = Stamp;
    return Item.Hash == Hash;
  }

  static const PathCheck *firstMismatch(ArrayRef<PathCheck> Rows, CheckService *Service) {
    if (Service && Rows.size() >= 384) {
      if (auto At = Service->firstMismatch(Rows); At && *At <= Rows.size())
        return *At == Rows.size() ? nullptr : &Rows[*At];
    }
    for (const PathCheck &Row : Rows) {
      Observation Item{Row.Kind.str(), Row.Hash.str()};
      if (!check(Row.Full, Item))
        return &Row;
    }
    return nullptr;
  }

  // LLD is invoked separately. Bind the ordered library list and the actual
  // import libraries, including earlier candidates that did not exist.
  void libraries(const std::vector<std::string> &Search, const std::vector<std::string> &Imports) {
    auto FS = vfs::getRealFileSystem();
    auto add = [&](const Twine &Name) {
      const auto Full = absolute(Name);
      auto Status = FS->status(Full);
      record(Full, Status);
      return Status && Status->isRegularFile();
    };
    for (const auto &Name : Imports)
      if (!sys::path::is_absolute(Name) || !add(Name))
        return stop("unresolved-import");
    for (StringRef Name : {"msvcrt.lib", "vcruntime.lib", "ucrt.lib", "msvcprt.lib", "kernel32.lib"}) {
      if (add(Name))
        continue;
      bool Found = false;
      for (StringRef Arg : Search) {
        if (!Arg.consume_front("/libpath:"))
          return stop("link-argument");
        SmallString<256> File(Arg);
        sys::path::append(File, Name);
        if (add(File)) {
          Found = true;
          break;
        }
      }
      if (!Found)
        return stop("unresolved-runtime");
    }
  }

  static std::string linkKey(const std::vector<std::string> &Search,
                             const std::vector<std::string> &Imports) {
    std::string List;
    SmallString<256> Cwd;
    if (sys::fs::current_path(Cwd))
      return {};
    List.append(Cwd.str().str());
    for (auto *Group : {&Search, &Imports})
      for (const auto &Arg : *Group) {
        List.push_back('\0');
        List += Arg;
      }
    return digest(List);
  }

  std::string save(StringRef Path, StringRef Key, StringRef Link, CheckService *Service = nullptr) {
    if (!Active || Paths.empty() || !hex(Key) || Link.empty())
      return {};
    json::Array Rows;
    json::Object Stamps;
    SmallVector<PathCheck, 0> Deferred;
    for (auto &Pair : Paths) {
      auto &Item = Pair.getValue();
      std::string Stamp;
      auto I = Verified.find(Pair.getKey());
      const auto *Prior = I == Verified.end() ? nullptr : &I->getValue();
      // Only defer immutable comparisons. Digest capture and NTFS proofs
      // (including the recheck after a compile) remain in this process.
      if (Service && (Item.Kind == "-" || Item.Kind == "d"))
        Deferred.push_back({Pair.getKey(), Item.Kind, Item.Hash});
      else if (!check(Pair.getKey(), Item, &Stamp, {}, &Reused, Prior)) {
        stop((Twine("changed-during-compile:") + Pair.getKey()).str());
        return {};
      }
      if (!Stamp.empty())
        Stamps[Pair.getKey()] = std::move(Stamp);
      Rows.push_back(json::Array{Pair.getKey().str(), Item.Kind, Item.Hash});
    }
    if (auto *Bad = firstMismatch(Deferred, Service)) {
      stop((Twine("changed-during-compile:") + Bad->Full).str());
      return {};
    }
    std::string Bytes;
    json::Object Manifest{{"version", 1}, {"key", Key.str()}, {"link", Link.str()}, {"paths", std::move(Rows)}};
    // All hints are covered by the existing receipt hash. Old receipts and
    // volumes with no readable journal retain the full check.
    if (!Stamps.empty())
      Manifest["binary_usn"] = std::move(Stamps);
    raw_string_ostream(Bytes) << json::Value(std::move(Manifest));
    if (Bytes.size() > MaxBytes) {
      stop("manifest-limit");
      return {};
    }
    std::error_code EC;
    raw_fd_ostream Out(Path, EC);
    if (EC) {
      stop("manifest-create");
      return {};
    }
    Out << Bytes;
    Out.close();
    if (Out.has_error()) {
      Out.clear_error();
      stop("manifest-write");
      return {};
    }
    return digest(Bytes);
  }

  // Valid only for a single verification request. An entry from a second
  // unit can share a read only when the recorded identity AND bytes agree.
  // Always check the digest, key and ordered link inputs of each manifest.
  static StringRef verify(StringRef Path, StringRef Key, StringRef Link, StringRef Expected,
                          size_t &Count, StringMap<Observation> *Checked = nullptr, size_t *Hits = nullptr,
                          BinaryProofs *Candidates = nullptr, CheckService *Service = nullptr) {
    uint64_t Size;
    if (!hex(Key) || !hex(Expected) || Link.empty() || sys::fs::file_size(Path, Size) ||
        !Size || Size > MaxBytes)
      return "no-manifest";
    auto File = MemoryBuffer::getFile(Path);
    if (!File || digest((*File)->getBuffer()) != Expected)
      return "manifest-hash";
    auto Parsed = json::parse((*File)->getBuffer());
    if (!Parsed) {
      consumeError(Parsed.takeError());
      return "manifest-json";
    }
    auto *Root = Parsed->getAsObject();
    auto *Rows = Root ? Root->getArray("paths") : nullptr;
    if (!Rows || Rows->empty() || Rows->size() > MaxPaths || Root->getInteger("version") != 1 ||
        Root->getString("key") != Key || Root->getString("link") != Link)
      return "environment";
    auto *Stamps = Root->getObject("binary_usn");
    SmallVector<PathCheck, 0> Deferred;
    for (const auto &Value : *Rows) {
      auto *Row = Value.getAsArray();
      if (!Row || Row->size() != 3)
        return "invalid-entry";
      auto Full = (*Row)[0].getAsString(), Kind = (*Row)[1].getAsString(), Hash = (*Row)[2].getAsString();
      if (!Full || !Kind || !Hash || Full->contains('\0') || !sys::path::is_absolute(*Full) ||
          ((*Kind == "-" || *Kind == "d") ? !Hash->empty() : !hex(*Hash)))
        return "invalid-path";
      Observation Item{Kind->str(), Hash->str()};
      if (Checked) {
        auto I = Checked->find(*Full);
        if (I != Checked->end()) {
          if (I->second.Kind != Item.Kind || I->second.Hash != Item.Hash)
            return "inconsistent-input";
          continue;
        }
        if (Checked->size() >= MaxPaths)
          return "path-limit";
      }
      ++Count;
      const StringRef Stamp = Stamps ? Stamps->getString(*Full).value_or("") : StringRef();
      const size_t Before = Hits ? *Hits : 0;
      if (Service && Stamp.empty())
        Deferred.push_back({*Full, *Kind, *Hash});
      else if (!check(*Full, Item, nullptr, Stamp, Hits))
        return *Kind == "-" ? "new-include" : "changed-input";
      if (Candidates && Hits && *Hits != Before)
        Candidates->try_emplace(*Full, BinaryProof{Item.Hash, Stamp.str()});
      if (Checked)
        Checked->try_emplace(*Full, std::move(Item));
    }
    if (auto *Bad = firstMismatch(Deferred, Service))
      return Bad->Kind == "-" ? "new-include" : "changed-input";
    return "hit";
  }
};

class File final : public vfs::File {
  std::unique_ptr<vfs::File> Base;
  Inputs &Seen;
  std::string Full;
public:
  File(std::unique_ptr<vfs::File> Base, Inputs &Seen, std::string Full)
      : Base(std::move(Base)), Seen(Seen), Full(std::move(Full)) {}
  ErrorOr<vfs::Status> status() override { return Base->status(); }
  ErrorOr<std::string> getName() override { return Base->getName(); }
  std::error_code close() override { return Base->close(); }
  ErrorOr<std::unique_ptr<MemoryBuffer>> getBuffer(const Twine &Name, int64_t Size,
                                                  bool Null, bool Volatile) override {
    auto Buffer = Base->getBuffer(Name, Size, Null, Volatile);
    if (Seen.Active) {
      auto Info = Base->status();
      if (Info && Buffer)
        Seen.observe(Full, identity(Info->getUniqueID()), digest((*Buffer)->getBuffer()));
      else
        Seen.stop("read-error");
    }
    return Buffer;
  }
};

class Files final : public vfs::ProxyFileSystem {
  Inputs &Seen;
public:
  Files(IntrusiveRefCntPtr<vfs::FileSystem> Base, Inputs &Seen)
      : ProxyFileSystem(std::move(Base)), Seen(Seen) {}
  ErrorOr<vfs::Status> status(const Twine &Path) override {
    auto Result = ProxyFileSystem::status(Path);
    if (Seen.Active)
      Seen.record(absolute(Path), Result);
    return Result;
  }
  bool exists(const Twine &Path) override {
    if (!Seen.Active)
      return ProxyFileSystem::exists(Path);
    auto Info = status(Path);
    return Info && Info->exists();
  }
  ErrorOr<std::unique_ptr<vfs::File>> openFileForRead(const Twine &Path) override {
    auto Result = ProxyFileSystem::openFileForRead(Path);
    if (!Seen.Active)
      return Result;
    const auto Full = absolute(Path);
    if (!Result) {
      Seen.record(Full, Result.getError());
      return Result;
    }
    Seen.record(Full, (*Result)->status());
    *Result = std::make_unique<File>(std::move(*Result), Seen, Full);
    return Result;
  }
  vfs::directory_iterator dir_begin(const Twine &Dir, std::error_code &EC) override {
    if (Seen.Active)
      Seen.stop("directory-enumeration");
    return ProxyFileSystem::dir_begin(Dir, EC);
  }
};

class TimeMacros final : public clang::PPCallbacks {
  Inputs &Seen;
public:
  explicit TimeMacros(Inputs &Seen) : Seen(Seen) {}
  void MacroExpands(const clang::Token &Tok, const clang::MacroDefinition &,
                    clang::SourceRange, const clang::MacroArgs *) override {
    const auto *ID = Tok.getIdentifierInfo();
    if (ID && (ID->getName() == "__TIMESTAMP__" || ID->getName() == "__TIME__" ||
               ID->getName() == "__DATE__"))
      Seen.stop("time-macro");
  }
};
} // namespace uecling::sbp
