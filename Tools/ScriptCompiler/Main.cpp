#include "CppInterOp/CppInterOp.h"
#include "lld/Common/Driver.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/CrashRecoveryContext.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/raw_ostream.h"
#include <windows.h>

#include <cstdlib>
#include <string>

LLD_HAS_DRIVER(coff)

int RunNotebookWarmCompiler(const char* ResponsePath, const char* AnchorPath);
int RunNotebookInterpreter();
int RunSharedNotebookInterpreter(const char* ChannelName, bool IsTemplate);
int RunSharedNotebookLinker(const char* ChannelName);
int RunTypedAst(const char* ResponsePath, int Count, char** Values);

int main(int Argc, char** Argv)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    llvm::InitLLVM Init(Argc, Argv);
    if (Argc == 2 && llvm::StringRef(Argv[1]) == "--notebook-interpreter")
    {
        return RunNotebookInterpreter();
    }
    if (Argc == 3 && llvm::StringRef(Argv[1]) == "--notebook-shared-interpreter")
    {
        return RunSharedNotebookInterpreter(Argv[2], false);
    }
    if (Argc == 3 && llvm::StringRef(Argv[1]) == "--notebook-interpreter-template")
    {
        return RunSharedNotebookInterpreter(Argv[2], true);
    }
    if (Argc == 3 && llvm::StringRef(Argv[1]) == "--notebook-artifact-linker")
    {
        return RunSharedNotebookLinker(Argv[2]);
    }
    if (Argc == 4 && llvm::StringRef(Argv[1]) == "--notebook-warm-worker")
    {
        return RunNotebookWarmCompiler(Argv[2], Argv[3]);
    }
    if (Argc >= 4 && llvm::StringRef(Argv[1]) == "--typed-ast" && *Argv[2])
    {
        return RunTypedAst(Argv[2], Argc - 3, Argv + 3);
    }
    if (Argc == 3 && llvm::StringRef(Argv[1]) == "--compile-only" && *Argv[2])
    {
        return CppImpl::CppInterpWrapper::CreatePCH(std::string("@") + Argv[2]);
    }
    if (Argc < 3 || Argc % 2 == 0 || llvm::StringRef(Argv[Argc - 2]) != "--link")
    {
        llvm::errs() << "Usage: UEClingScriptCompiler --compile <response> [...] --link <response>\n"
                     << "       UEClingScriptCompiler --compile-only <response>\n"
                     << "       UEClingScriptCompiler --typed-ast <response> <class> [...]\n"
                     << "       UEClingScriptCompiler --link <response>\n";
        return 2;
    }
    for (int Index = 1; Index < Argc - 2; Index += 2)
    {
        if (llvm::StringRef(Argv[Index]) != "--compile" || !*Argv[Index + 1])
        {
            llvm::errs() << "Expected --compile followed by a Clang response filename.\n";
            return 2;
        }
    }
    if (!*Argv[Argc - 1])
    {
        llvm::errs() << "Expected --link followed by an LLD response filename.\n";
        return 2;
    }

    for (int Index = 2; Index < Argc - 2; Index += 2)
    {
        // This CppInterOp API runs one cc1 job. It accepts both header and
        // object emission responses without starting an external compiler.
        const int Status = CppImpl::CppInterpWrapper::CreatePCH(std::string("@") + Argv[Index]);
        if (Status != 0)
        {
            llvm::errs() << "Clang failed for " << Argv[Index] << '\n';
            return Status;
        }
    }

    const std::string Response = std::string("@") + Argv[Argc - 1];
    const char* LinkArgv[] = {"lld-link", Response.c_str()};
    const lld::DriverDef Drivers[] = {{lld::WinLink, &lld::coff::link}};
    llvm::CrashRecoveryContext::Enable();
    const lld::Result Result = lld::lldMain(LinkArgv, llvm::outs(), llvm::errs(), Drivers);
    if (!Result.canRunAgain)
    {
        llvm::errs() << "LLD reported an unrecoverable error in the compiler worker.\n";
        llvm::errs().flush();
        llvm::outs().flush();
        std::_Exit(126);
    }
    return Result.retCode;
}
