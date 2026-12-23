// Optional diagnostics for typed file compilation, never cache authority.
#pragma once

#include "clang/Basic/Module.h"
#include "clang/Basic/SourceManager.h"
#include "clang/CodeGen/CodeGenAction.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Lex/PPCallbacks.h"
#include "clang/Lex/Preprocessor.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/VirtualFileSystem.h"

namespace uecling {
namespace trace {

// Keep failed filesystem operations separate from directives. A directory or
// header search cache can answer a query without issuing a filesystem call.
struct Record {
  llvm::json::Array Includes, Misses;
  bool Truncated = false;
  size_t Remaining = 4 * 1024 * 1024;

  bool accept(llvm::StringRef Text) {
    if (Truncated || Text.size() > Remaining || !llvm::json::isUTF8(Text)) {
      Truncated = true;
      return false;
    }
    Remaining -= Text.size();
    return true;
  }

  void miss(const llvm::Twine &Path, const char *Operation, std::error_code Error) {
    if (Misses.size() >= 8192) {
      Truncated = true;
      return;
    }
    auto Name = Path.str();
    if (accept(Name))
      Misses.emplace_back(llvm::json::Object{
          {"op", Operation}, {"path", std::move(Name)}, {"error", Error.value()}});
  }

  void write(llvm::StringRef Source, llvm::StringRef Output, bool Success) {
    llvm::SmallString<256> Path(llvm::sys::path::parent_path(Output));
    llvm::sys::path::append(Path, "compile-includes.json");
    std::error_code Error;
    llvm::raw_fd_ostream Stream(Path, Error);
    if (Error)
      return;
    Stream << llvm::json::Value(llvm::json::Object{
        {"version", 1}, {"source", Source.str()}, {"success", Success},
        {"truncated", Truncated}, {"includes", std::move(Includes)},
        {"misses", std::move(Misses)}}) << '\n';
    Stream.close();
    Stream.clear_error(); // Optional diagnostics must not break compilation.
  }
};

class Files final : public llvm::vfs::ProxyFileSystem {
  Record &Log;
public:
  Files(llvm::IntrusiveRefCntPtr<llvm::vfs::FileSystem> FS, Record &Log)
      : ProxyFileSystem(std::move(FS)), Log(Log) {}

  llvm::ErrorOr<llvm::vfs::Status> status(const llvm::Twine &Name) override {
    auto R = ProxyFileSystem::status(Name);
    if (!R)
      Log.miss(Name, "status", R.getError());
    return R;
  }
  llvm::ErrorOr<std::unique_ptr<llvm::vfs::File>> openFileForRead(const llvm::Twine &Name) override {
    auto R = ProxyFileSystem::openFileForRead(Name);
    if (!R)
      Log.miss(Name, "open", R.getError());
    return R;
  }
};

class Includes final : public clang::PPCallbacks {
  clang::SourceManager &SM;
  Record &Log;

  void event(clang::SourceLocation Loc, llvm::StringRef Kind, llvm::StringRef Name,
             bool Angled, clang::OptionalFileEntryRef File, llvm::StringRef Root,
             const clang::Module *Module, bool Imported) {
    if (Loc.isInvalid() || Log.Includes.size() >= 32768) {
      Log.Truncated = true;
      return;
    }
    auto Site = SM.getExpansionLoc(Loc);
    auto Parent = SM.getFileEntryRefForID(SM.getFileID(Site));
    if (!Log.accept(Name) || !Log.accept(Root) || !Log.accept(Kind) ||
        (Parent && !Log.accept(Parent->getName())) || (File && !Log.accept(File->getName())))
      return;
    llvm::json::Object Item{
        {"kind", Kind.str()}, {"name", Name.str()}, {"angled", Angled},
        {"from", Parent ? Parent->getName().str() : ""},
        {"line", SM.getSpellingLineNumber(Site)}, {"root", File ? Root.str() : ""},
        {"file", File ? File->getName().str() : ""}, {"imported", Imported}};
    if (Module) {
      auto FullName = Module->getFullModuleName();
      if (!Log.accept(FullName))
        return;
      Item["module"] = std::move(FullName);
      if (auto PCM = Module->getASTFile()) {
        if (!Log.accept(PCM->getName()))
          return;
        Item["pcm"] = PCM->getName().str();
      }
    }
    Log.Includes.emplace_back(std::move(Item));
  }
public:
  Includes(clang::SourceManager &SM, Record &Log) : SM(SM), Log(Log) {}
  void InclusionDirective(clang::SourceLocation Loc, const clang::Token &Tok, llvm::StringRef Name,
                          bool Angled, clang::CharSourceRange, clang::OptionalFileEntryRef File,
                          llvm::StringRef Root, llvm::StringRef, const clang::Module *Module,
                          bool Imported, clang::SrcMgr::CharacteristicKind) override {
    event(Loc, Tok.getIdentifierInfo() ? Tok.getIdentifierInfo()->getName() : "include",
          Name, Angled, File, Root, Module, Imported);
  }
  void HasInclude(clang::SourceLocation Loc, llvm::StringRef Name, bool Angled,
                  clang::OptionalFileEntryRef File, clang::SrcMgr::CharacteristicKind) override {
    event(Loc, "has_include", Name, Angled, File, {}, nullptr, false);
  }
  void HasEmbed(clang::SourceLocation, llvm::StringRef, bool, clang::OptionalFileEntryRef) override {
    Log.Truncated = true;
  }
  void EmbedDirective(clang::SourceLocation, llvm::StringRef, bool, clang::OptionalFileEntryRef,
                      const clang::LexEmbedParametersResult &) override {
    Log.Truncated = true;
  }
  void moduleImport(clang::SourceLocation Loc, clang::ModuleIdPath,
                    const clang::Module *Imported) override {
    event(Loc, "module", {}, false, {}, {}, Imported, Imported != nullptr);
  }
};

class Action final : public clang::EmitObjAction {
  Record &Log;
  bool BeginSourceFileAction(clang::CompilerInstance &CI) override {
    if (!EmitObjAction::BeginSourceFileAction(CI))
      return false;
    CI.getPreprocessor().addPPCallbacks(std::make_unique<Includes>(CI.getSourceManager(), Log));
    return true;
  }
public:
  explicit Action(Record &Log) : Log(Log) {}
};

} // namespace trace
} // namespace uecling
