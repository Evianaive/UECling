// Clang invocation setup shared by the scanner and typed file workers.
#pragma once

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include <memory>

namespace clang {
class CompilerInvocation;
class DependencyCollector;
class DiagnosticConsumer;
class PCHContainerOperations;
} // namespace clang

namespace uecling {
std::shared_ptr<clang::CompilerInvocation>
fileInvocation(llvm::ArrayRef<const char *> Args, clang::DiagnosticConsumer &Messages);
std::shared_ptr<clang::PCHContainerOperations> fileContainers();
bool emitMainFile(const clang::CompilerInvocation &Plan, llvm::StringRef Source,
                  llvm::StringRef Output, clang::DiagnosticConsumer &Messages,
                  std::shared_ptr<clang::DependencyCollector> Dependencies,
                  llvm::SmallVectorImpl<char> &Bytes);
} // namespace uecling
