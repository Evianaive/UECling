#pragma once
#include "llvm/ADT/StringRef.h"

namespace clang {
class ASTContext;
class CodeGenerator;
}
namespace llvm {
class Module;
namespace json { class Object; }
}

namespace uecling::reload {
struct Session {
  llvm::StringRef Output;
  const std::string *ChildOutput;
  Session(llvm::StringRef Output, const std::string *ChildOutput);
  ~Session();
  Session(const Session &) = delete;
  Session &operator=(const Session &) = delete;
};

void process(clang::ASTContext &, clang::CodeGenerator &, llvm::Module &, bool Optimized);
void functions(clang::ASTContext &, clang::CodeGenerator &, llvm::Module &,
               const llvm::json::Object &, llvm::json::Object &);
} // namespace uecling::reload
