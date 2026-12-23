#pragma once
#include "llvm/ADT/StringRef.h"

namespace clang {
class RecordDecl;
class Decl;
}
namespace llvm {
class GlobalValue;
}

namespace uecling::pcm {
// Only used inside a single disposable file child. The parent never owns AST pointers.
class Session {
public:
  explicit Session(llvm::StringRef Output);
  ~Session();
  Session(const Session &) = delete;
  Session &operator=(const Session &) = delete;
  void finish();
};

bool takeType(const clang::RecordDecl *);
bool provideType(const clang::RecordDecl *);
void observeDefinition(const clang::RecordDecl *);
bool takeMethod(const clang::Decl *, const llvm::GlobalValue *);
} // namespace uecling::pcm
