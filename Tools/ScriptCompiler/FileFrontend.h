// Clang invocation setup shared by the scanner and typed file workers.
#pragma once

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include <memory>
#include <functional>
#include <string>

namespace clang {
class CompilerInvocation;
class DependencyCollector;
class DiagnosticConsumer;
class PCHContainerOperations;
} // namespace clang

namespace uecling {
// Present only for a dedicated, single-source parent. The callback waits
// for work in the parent and returns only in a newly dispatched child.
struct FilePrefix {
  std::string Initial, Fixed, Edit, Output;
  // A private method parent resumes at the end of one class. Its immutable
  // base resolver belongs to the original TU, not to the replayed prefix.
  bool Methods = false;
  std::function<void()> AwaitChild;
  bool Accepted = false;
};

std::shared_ptr<clang::CompilerInvocation>
fileInvocation(llvm::ArrayRef<const char *> Args, clang::DiagnosticConsumer &Messages);
std::shared_ptr<clang::PCHContainerOperations> fileContainers();
#ifdef UECLING_SCRIPT_RELOAD
// A cold PCM writer must collect the same evidence as later read-only clones.
int emitColdFile(llvm::ArrayRef<const char *> Args);
#endif
bool emitMainFile(const clang::CompilerInvocation &Plan, llvm::StringRef Source,
                  llvm::StringRef Output, clang::DiagnosticConsumer &Messages,
                  std::shared_ptr<clang::DependencyCollector> Dependencies,
                  llvm::SmallVectorImpl<char> &Bytes, FilePrefix *Prefix = nullptr);
} // namespace uecling
