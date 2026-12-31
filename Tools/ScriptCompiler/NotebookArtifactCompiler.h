#pragma once

#include "llvm/Support/JSON.h"
#include <memory>

llvm::json::Object LinkNotebookArtifact(const llvm::json::Object& Request);

class NotebookArtifactCompiler
{
public:
    NotebookArtifactCompiler();
    ~NotebookArtifactCompiler();
    llvm::json::Object Run(const llvm::json::Object& Request);
    void AppendObject(std::string& Reply);

private:
    struct State;
    std::unique_ptr<State> Compiler;
};
