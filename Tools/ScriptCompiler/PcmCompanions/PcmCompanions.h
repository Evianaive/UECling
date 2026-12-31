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
// A prefix parent freezes a single request. A disposable child publishes
// any receipt in its own output folder, never in the parent's session.
class Session {
public:
  explicit Session(llvm::StringRef Output);
  ~Session();
  Session(const Session &) = delete;
  Session &operator=(const Session &) = delete;
  void finish(llvm::StringRef Output);
};

bool takeType(const clang::RecordDecl *);
bool provideType(const clang::RecordDecl *);
void observeDefinition(const clang::RecordDecl *);
bool takeMethod(const clang::Decl *, const llvm::GlobalValue *);
} // namespace uecling::pcm
