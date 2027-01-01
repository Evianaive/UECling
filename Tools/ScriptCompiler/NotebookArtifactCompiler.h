#pragma once

#include "llvm/Support/JSON.h"
#include <memory>

llvm::json::Object LinkNotebookArtifact(const llvm::json::Object& Request);

namespace UEClingIPC { class FChannel; }

class NotebookArtifactCompiler
{
public:
    NotebookArtifactCompiler();
    ~NotebookArtifactCompiler();
    llvm::json::Object Run(const llvm::json::Object& Request);
    void BindChannel(UEClingIPC::FChannel& Channel, long Tag) { Wire = &Channel; Sequence = Tag; }
    void AppendObject(std::string& Reply);

private:
    UEClingIPC::FChannel* Wire = nullptr;
    long Sequence = 0;
    struct State;
    std::unique_ptr<State> Compiler, Prepared;
};
