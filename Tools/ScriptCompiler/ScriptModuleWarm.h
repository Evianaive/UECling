// Optional Script Blueprint warm start. No declarations or pointers are
// imported from a previous script. Only the engine's pinned module files
// may be opened, through Clang's existing ASTReader in a fresh interpreter.
#pragma once
#include "ScriptArtifactInputs.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Serialization/ASTReader.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringExtras.h"

namespace uecling::sbp {
struct ModuleWarm {
  static constexpr unsigned MaxModules = 64;
  std::string Context, Prefix;
  unsigned Count = 0, ViaDependency = 0;
  bool Verified = false;

  // A script with preprocessing of its own has to go through normal parsing.
  // The editor also checks the complete generated class and method signatures.
  static StringRef prefix(StringRef Code) {
    constexpr StringLiteral Begin("#include \"CoreMinimal.h\"\n#include \"UObject/Object.h\"\n");
    constexpr StringLiteral End("#ifdef UECLING_SBP_CONTAINER_PCM\n"
                                "#pragma clang module import UESBPContainerTemplates\n"
                                "#endif\n#pragma clang diagnostic error \"-Wreturn-type\"\n");
    StringRef Tail = Code;
    if (!Tail.consume_front(Begin))
      return {};
    while (!Tail.empty() && !Tail.starts_with(End)) {
      auto Pair = Tail.split('\n');
      Tail = Pair.second;
      StringRef Line = Pair.first.trim(" \t");
      if (Line.empty())
        continue;
      if (!Line.consume_front("#include \"") || !Line.consume_back("\"") ||
          Line.empty() || !llvm::all_of(Line, [](char C) {
            return llvm::isAlnum(C) || C == '_' || C == '-' || C == '/' || C == '.';
          }))
        return {};
    }
    if (!Tail.consume_front(End) || Tail.empty())
      return {};
    return Code.drop_back(Tail.size());
  }

  static json::Object learn(clang::CompilerInstance &CI, StringRef Code, StringRef Context) {
    const auto Text = prefix(Code);
    if (Text.empty() || !hex(Context) || !CI.getASTReader())
      return json::Object();
    const auto &Files = CI.getHeaderSearchOpts().PrebuiltModuleFiles;
    json::Array Names, Indirect;
    for (auto &MF : CI.getASTReader()->getModuleManager()) {
      if (!MF.isDirectlyImported())
        continue;
      auto I = Files.find(MF.ModuleName);
      if (Names.size() >= MaxModules || I == Files.end() ||
          absolute(I->second) != absolute(MF.FileName))
        return json::Object();
      // Clang keeps the file kind from its first read. A dependency of
      // an earlier PCM can also be imported directly later in the TU.
      if (MF.Kind == clang::serialization::MK_ImplicitModule &&
          !CI.getLangOpts().ImplicitModules && !MF.ImportedBy.empty())
        Indirect.push_back(MF.ModuleName);
      else if (MF.Kind != clang::serialization::MK_PrebuiltModule)
        return json::Object();
      Names.push_back(MF.ModuleName);
    }
    if (Names.empty())
      return json::Object();
    return json::Object{{"context", Context.str()}, {"prefix", digest(Text)},
                        {"modules", std::move(Names)}, {"via_dependency", std::move(Indirect)}};
  }

  bool load(clang::CompilerInstance &CI, Inputs &Seen, const json::Object &Plan) {
    Context = Plan.getString("context").value_or("").str();
    Prefix = Plan.getString("prefix").value_or("").str();
    auto *Names = Plan.getArray("modules");
    if (!Seen.Active || !hex(Context) || !hex(Prefix) || !Names ||
        Names->empty() || Names->size() > MaxModules)
      return false;
    const auto &Files = CI.getHeaderSearchOpts().PrebuiltModuleFiles;
    StringSet<> Unique, Indirect;
    if (Plan.get("via_dependency")) {
      auto *Deps = Plan.getArray("via_dependency");
      if (!Deps || Deps->size() >= Names->size() ||
          (!Deps->empty() && CI.getLangOpts().ImplicitModules))
        return false;
      for (const auto &V : *Deps) {
        auto N = V.getAsString();
        if (!N || N->empty() || !Indirect.insert(*N).second)
          return false;
      }
    }
    if (!CI.getASTReader())
      CI.createASTReader();
    for (const auto &Value : *Names) {
      auto Name = Value.getAsString();
      if (!Name || Name->empty() || !Unique.insert(*Name).second)
        return false;
      auto I = Files.find(Name->str());
      if (I == Files.end() || !sys::path::is_absolute(I->second) ||
          !StringRef(I->second).ends_with_insensitive(".pcm"))
        return false;
      if (Indirect.contains(*Name)) {
        // Do not force a different load kind or make the module visible
        // early. It must have arrived through the previous PCM already,
        // with precisely the same provider as the configured pin.
        auto &Manager = CI.getASTReader()->getModuleManager();
        if (!llvm::any_of(Manager, [&](const auto &MF) {
              return MF.ModuleName == *Name && !MF.ImportedBy.empty() &&
                     MF.Kind == clang::serialization::MK_ImplicitModule &&
                     absolute(MF.FileName) == absolute(I->second);
            }))
          return false;
        ++ViaDependency;
      } else if (CI.getASTReader()->ReadAST(I->second, clang::serialization::MK_PrebuiltModule, {}, 0) !=
                 clang::ASTReader::Success) {
        return false;
      }
      ++Count;
    }
    if (ViaDependency != Indirect.size())
      return false;
    return freeze(CI, Seen);
  }

  static bool freeze(clang::CompilerInstance &CI, Inputs &Seen) {
    SmallVector<clang::OptionalFileEntryRef, 128> Entries;
    CI.getFileManager().GetUniqueIDMapping(Entries);
    for (auto &F : Entries)
      if (F) F->closeFile();
    if (!Seen.Active || CI.getDiagnostics().hasErrorOccurred() || Seen.Paths.empty())
      return false;
    // Freeze status-only probes too. A later child must prove that the same
    // files and misses were present in an accepted compilation.
    for (auto &KV : Seen.Paths) {
      auto &Item = KV.second;
      if (Item.Hash.empty() && !Inputs::check(KV.getKey(), Item))
        return false;
    }
    return true;
  }

  bool matches(const Inputs &Seen, const StringMap<Observation> &Checked) const {
    if (!Count || !Seen.Active || Seen.Paths.empty() || Seen.Paths.size() > Checked.size())
      return false;
    for (const auto &KV : Seen.Paths) {
      auto I = Checked.find(KV.getKey());
      if (I == Checked.end() || I->second.Kind != KV.second.Kind || I->second.Hash != KV.second.Hash)
        return false;
    }
    return true;
  }

  bool accepts(StringRef Code, const json::Object &Request) const {
    if (!Verified || !Request.getBoolean("script_delta").value_or(false) ||
        !hex(Request.getString("script_key").value_or("")) ||
        Request.getString("script_context").value_or("") != Context ||
        Request.getBoolean("trace_frontend").value_or(false) || Request.get("script_scope"))
      return false;
    auto Text = prefix(Code);
    return !Text.empty() && digest(Text) == Prefix;
  }
};
} // namespace uecling::sbp
