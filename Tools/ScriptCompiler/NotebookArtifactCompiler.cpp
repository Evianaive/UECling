#include "NotebookArtifactCompiler.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/SourceManager.h"
#include "clang/CodeGen/BackendUtil.h"
#include "clang/Frontend/CompilerInstance.h"
#include "clang/Interpreter/IncrementalExecutor.h"
#include "clang/Interpreter/Interpreter.h"
#include "clang/Interpreter/PartialTranslationUnit.h"
#include "clang/Lex/PreprocessorOptions.h"
#include "lld/Common/Driver.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/Support/CrashRecoveryContext.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SHA256.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/WindowsDriver/MSVCPaths.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <vector>
#include <windows.h>

LLD_HAS_DRIVER(coff);

namespace
{
using llvm::json::Array;
using llvm::json::Object;
using Clock = std::chrono::steady_clock;

double MillisecondsSince(Clock::time_point Start)
{
    return std::chrono::duration<double, std::milli>(Clock::now() - Start).count();
}

Object Fail(llvm::StringRef Text)
{
    return Object{{"ok", false}, {"diagnostics", Text.str()}};
}

bool ReadStrings(const Array* Input, std::vector<std::string>& Values)
{
    if (!Input)
        return false;
    Values.clear();
    for (const auto& Entry : *Input)
    {
        const auto Text = Entry.getAsString();
        if (!Text || Text->contains('\0'))
            return false;
        Values.push_back(Text->str());
    }
    return true;
}

class Diagnostics final : public clang::DiagnosticConsumer
{
public:
    void HandleDiagnostic(clang::DiagnosticsEngine::Level Level, const clang::Diagnostic& Info) override
    {
        clang::DiagnosticConsumer::HandleDiagnostic(Level, Info);
        llvm::SmallString<256> Message;
        Info.FormatDiagnostic(Message);
        if (Info.hasSourceManager() && Info.getLocation().isValid())
        {
            const auto Location = Info.getSourceManager().getPresumedLoc(Info.getLocation());
            if (Location.isValid())
                Text += std::string(Location.getFilename()) + ":" + std::to_string(Location.getLine()) +
                        ":" + std::to_string(Location.getColumn()) + ": ";
        }
        Text += Level == clang::DiagnosticsEngine::Fatal ? "fatal error: " :
                Level == clang::DiagnosticsEngine::Error ? "error: " :
                Level == clang::DiagnosticsEngine::Warning ? "warning: " : "note: ";
        Text += Message.str().str();
        Text += '\n';
    }

    std::string Text;
};

class CompilerOnlyInterpreter final : public clang::Interpreter
{
public:
    CompilerOnlyInterpreter(std::unique_ptr<clang::CompilerInstance> Compiler, llvm::Error& Error)
        : clang::Interpreter(std::move(Compiler), Error)
    {
    }
};

std::vector<std::string> FindLinkSearchPaths()
{
    auto& Files = *llvm::vfs::getRealFileSystem();
    std::vector<std::string> Paths;
    constexpr auto Arch = llvm::Triple::x86_64;
    llvm::ToolsetLayout Layout = llvm::ToolsetLayout::VS2017OrNewer;
    std::string VC;
    if (llvm::findVCToolChainViaEnvironment(Files, VC, Layout) ||
        llvm::findVCToolChainViaSetupConfig(Files, std::nullopt, VC, Layout) ||
        llvm::findVCToolChainViaRegistry(VC, Layout))
    {
        Paths.push_back("/libpath:" + llvm::getSubDirectoryPath(llvm::SubDirectoryType::Lib, Layout, VC, Arch));
    }
    std::string SDK, IncludeVersion, LibVersion, UCRT, UCRTVersion;
    int SDKMajor = 0;
    if (llvm::getWindowsSDKDir(Files, std::nullopt, std::nullopt, std::nullopt, SDK, SDKMajor, IncludeVersion, LibVersion))
    {
        llvm::SmallString<128> WindowsLib(SDK);
        llvm::sys::path::append(WindowsLib, "Lib", LibVersion, "um", "x64");
        Paths.push_back("/libpath:" + WindowsLib.str().str());
    }
    if (llvm::getUniversalCRTSdkDir(Files, std::nullopt, std::nullopt, std::nullopt, UCRT, UCRTVersion))
    {
        llvm::SmallString<128> CRTLib(UCRT);
        llvm::sys::path::append(CRTLib, "Lib", UCRTVersion, "ucrt", "x64");
        Paths.push_back("/libpath:" + CRTLib.str().str());
    }
    return Paths;
}

std::string ArtifactPath(llvm::StringRef Directory, unsigned Generation, llvm::StringRef Extension)
{
    llvm::SmallString<260> Path(Directory);
    const auto Session = llvm::sys::path::filename(Directory);
    llvm::sys::path::append(Path, Session.str() + "-Cell" + std::to_string(Generation) + Extension.str());
    return Path.str().str();
}

// Move incremental top-level initialization out of DllMain. The Editor calls
// this entry on the game thread once the image and its dependencies are loaded.
void EmitInitializers(llvm::Module& Module, llvm::StringRef Entry, llvm::StringRef Table, bool Reverse)
{
    auto* Type = llvm::FunctionType::get(llvm::Type::getVoidTy(Module.getContext()), false);
    auto* EntryPoint = llvm::Function::Create(Type, llvm::GlobalValue::ExternalLinkage, Entry, Module);
    EntryPoint->setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
    llvm::IRBuilder<> Builder(llvm::BasicBlock::Create(Module.getContext(), "entry", EntryPoint));
    if (auto* Global = Module.getNamedGlobal(Table))
    {
        llvm::SmallVector<std::pair<uint64_t, llvm::Constant*>> Calls;
        if (const auto* Array = llvm::dyn_cast<llvm::ConstantArray>(Global->getInitializer()))
        {
            for (const auto& Element : Array->operands())
            {
                const auto* Item = llvm::cast<llvm::ConstantStruct>(Element.get());
                auto* Function = Item->getOperand(1);
                if (!Function->isNullValue())
                    Calls.emplace_back(llvm::cast<llvm::ConstantInt>(Item->getOperand(0))->getZExtValue(), Function);
            }
        }
        std::stable_sort(Calls.begin(), Calls.end(), [Reverse](const auto& A, const auto& B)
        {
            return Reverse ? A.first > B.first : A.first < B.first;
        });
        for (const auto& Call : Calls)
            Builder.CreateCall(Type, Call.second);
        Global->eraseFromParent();
    }
    Builder.CreateRetVoid();
}

bool WriteObject(CompilerOnlyInterpreter& Interpreter, llvm::Module& Module, llvm::StringRef Object,
    llvm::SmallVectorImpl<char>* Bytes, std::string& Error)
{
    auto& CI = *Interpreter.getCompilerInstance();
    std::error_code OpenError;
    std::unique_ptr<llvm::raw_pwrite_stream> Output;
    if (Bytes)
        Output = std::make_unique<llvm::raw_svector_ostream>(*Bytes);
    else
        Output = std::make_unique<llvm::raw_fd_ostream>(Object, OpenError, llvm::sys::fs::OF_None);
    if (OpenError)
    {
        Error += OpenError.message();
        return false;
    }
    clang::emitBackendOutput(CI, CI.getCodeGenOpts(), CI.getTarget().getDataLayoutString(), &Module,
        clang::Backend_EmitObj, CI.getVirtualFileSystemPtr(), std::move(Output));
    return !CI.getDiagnostics().hasErrorOccurred();
}

bool Link(const std::vector<std::string>& Arguments, std::string& Error)
{
    std::vector<const char*> Argv;
    for (const auto& Argument : Arguments)
        Argv.push_back(Argument.c_str());
    llvm::raw_string_ostream Diagnostics(Error);
    const lld::DriverDef Drivers[] = {{lld::WinLink, &lld::coff::link}};
    llvm::CrashRecoveryContext::Enable();
    const lld::Result Result = lld::lldMain(Argv, Diagnostics, Diagnostics, Drivers);
    if (!Result.canRunAgain)
        std::_Exit(126);
    Diagnostics.flush();
    return Result.retCode == 0;
}
}

Object LinkNotebookArtifact(const Object& Request)
{
    std::vector<std::string> Args;
    if (!ReadStrings(Request.getArray("arguments"), Args) || Args.size() < 2 || Args.front() != "lld-link")
        return Fail("Missing Notebook link arguments.");
    std::string Messages;
    const bool Measure = Request.getBoolean("measure_phases").value_or(false);
    const auto Start = Measure ? Clock::now() : Clock::time_point{};
    if (!Link(Args, Messages))
        return Fail(Messages);
    Object Reply{{"ok", true}, {"diagnostics", Messages}};
    if (Measure)
        Reply["link_ms"] = MillisecondsSince(Start);
    return Reply;
}

struct NotebookArtifactCompiler::State
{
    Object Create(const Object& Request)
    {
        std::vector<std::string> Args;
        if (Interpreter || !ReadStrings(Request.getArray("arguments"), Args))
            return Fail("The incremental compiler already exists or its arguments were missing.");
        Args.push_back("-fno-delayed-template-parsing");
        std::vector<const char*> Argv;
        for (const auto& Arg : Args)
            Argv.push_back(Arg.c_str());
        llvm::InitializeNativeTarget();
        llvm::InitializeNativeTargetAsmPrinter();
        llvm::InitializeNativeTargetAsmParser();
        clang::IncrementalCompilerBuilder Builder;
        Builder.SetCompilerArgs(Argv);
        auto CI = Builder.CreateCpp();
        if (!CI)
            return Fail(llvm::toString(CI.takeError()));
        Messages = new Diagnostics;
        (*CI)->getDiagnostics().setClient(Messages);
        llvm::Error Error = llvm::Error::success();
        Interpreter = std::make_unique<CompilerOnlyInterpreter>(std::move(*CI), Error);
        if (Error)
        {
            const auto Message = llvm::toString(std::move(Error));
            Interpreter.reset();
            Messages = nullptr;
            return Fail(Message);
        }
        SystemLibraries = FindLinkSearchPaths();
        return Identity();
    }

    Object Attach(const Object& Request)
    {
        const auto Path = Request.getString("directory");
        if (!Interpreter || !Directory.empty() || !Path || Path->empty() || Path->contains('\0') ||
            !ReadStrings(Request.getArray("libraries"), EngineLibraries))
            return Fail("The compiler session could not attach its output directory or library list.");
        Directory = Path->str();
        bMemory = Request.getBoolean("memory_link").value_or(false);
        if (auto Error = llvm::sys::fs::create_directories(Directory))
            return Fail(Error.message());
        return Identity();
    }

    Object Scope(llvm::StringRef QualifiedName)
    {
        const clang::DeclContext* Context = Interpreter->getASTContext().getTranslationUnitDecl();
        const clang::NamedDecl* Scope = nullptr;
        for (auto Path = QualifiedName; !Path.empty();)
        {
            const auto Parts = Path.split("::");
            Path = Parts.second;
            if (Parts.first.empty())
                continue;
            const auto Identifier = clang::DeclarationName(&Interpreter->getASTContext().Idents.get(Parts.first));
            Scope = nullptr;
            for (const auto* Decl : Context->lookup(Identifier))
            {
                if (llvm::isa<clang::NamespaceDecl, clang::TagDecl, clang::TypedefNameDecl, clang::TemplateDecl>(Decl))
                {
                    Scope = Decl;
                    break;
                }
            }
            if (!Scope || Path.empty())
                break;
            Context = llvm::dyn_cast<clang::DeclContext>(Scope);
            if (!Context)
                return Object{{"ok", true}, {"scope", 0}};
        }
        if (!Scope)
            return Object{{"ok", true}, {"scope", 0}};
        const auto Name = Scope->getNameAsString();
        const auto Found = ScopeTokens.find(QualifiedName);
        if (Found != ScopeTokens.end())
            return Object{{"ok", true}, {"scope", Found->second}, {"name", Name}};
        ScopeNames.push_back(Name);
        const int64_t Token = ScopeNames.size();
        ScopeTokens.insert({QualifiedName, Token});
        return Object{{"ok", true}, {"scope", Token}, {"name", Name}};
    }

    Object Build(llvm::StringRef Code, bool Evaluate, const Object& Request)
    {
        if (Directory.empty() || Code.contains('\0') || bFailed || bPending)
            return Fail("The interpreter output session is unavailable. Restart the Notebook to replay its cells.");
        const unsigned Next = Generation + 1;
        const std::string Entry = "UEClingNotebookValue" + std::to_string(Next);
        const std::string Input = Evaluate ?
            "extern \"C\" __declspec(dllexport) long long " + Entry + "(){ return static_cast<long long>((" + Code.str() + ")); }" : Code.str();
        Messages->Text.clear();
        const bool Measure = Request.getBoolean("measure_phases").value_or(false);
        const bool Trace = Request.getBoolean("trace_frontend").value_or(false) && !llvm::timeTraceProfilerEnabled();
        if (Trace)
            llvm::timeTraceProfilerInitialize(250, "UECling Notebook frontend", true);
        const auto ParseStart = Measure ? Clock::now() : Clock::time_point{};
        auto Unit = Interpreter->Parse(Input);
        const double FrontendMs = Measure ? MillisecondsSince(ParseStart) : 0.0;
        Object Phases;
        if (Measure)
        {
            Phases["measure_phases"] = true;
            Phases["frontend_ms"] = FrontendMs;
            Phases["pch"] = Interpreter->getCompilerInstance()->getPreprocessorOpts().ImplicitPCHInclude;
        }
        if (Trace)
        {
            const auto Path = ArtifactPath(Directory, Next, "-frontend.json");
            if (auto Error = llvm::timeTraceProfilerWrite(Path, ""))
                Phases["trace_error"] = llvm::toString(std::move(Error));
            else
                Phases["trace_path"] = Path;
            llvm::timeTraceProfilerCleanup();
        }
        if (!Unit)
        {
            Phases["ok"] = false;
            Phases["diagnostics"] = Messages->Text + llvm::toString(Unit.takeError());
            return Phases;
        }
        if (!Unit->TheModule)
            return Fail("The compiler did not produce an incremental translation unit.");

        auto& Module = *Unit->TheModule;
        std::vector<std::string> Exports;
        for (auto& Value : Module.global_values())
        {
            if (Value.isDeclaration() && Exported.contains(Value.getName()))
            {
                Value.setDSOLocal(false);
                Value.setDLLStorageClass(llvm::GlobalValue::DLLImportStorageClass);
            }
            if (!Value.isDeclaration() && Value.hasExternalLinkage() && !Value.getName().starts_with("llvm.") &&
                !Value.getName().starts_with("UEClingNotebookValue"))
            {
                Value.setDLLStorageClass(llvm::GlobalValue::DLLExportStorageClass);
                Exports.push_back(Value.getName().str());
            }
        }
        EmitInitializers(Module, "UEClingNotebookInitialize", "llvm.global_ctors", false);
        EmitInitializers(Module, "UEClingNotebookFinalize", "llvm.global_dtors", true);
        const auto Obj = ArtifactPath(Directory, Next, ".obj");
        const auto Dll = ArtifactPath(Directory, Next, ".dll");
        const auto Lib = ArtifactPath(Directory, Next, ".lib");
        const auto Pdb = ArtifactPath(Directory, Next, ".pdb");
        std::vector<std::string> Arguments{"lld-link", "/nologo", "/dll", "/nodefaultlib", "/machine:x64", "/threads:1",
            "/debug:full", "/out:" + Dll, "/implib:" + Lib, "/pdb:" + Pdb, Obj, "msvcrt.lib", "vcruntime.lib", "ucrt.lib", "msvcprt.lib", "kernel32.lib"};
        Arguments.insert(Arguments.end(), SystemLibraries.begin(), SystemLibraries.end());
        Arguments.insert(Arguments.end(), EngineLibraries.begin(), EngineLibraries.end());
        Arguments.insert(Arguments.end(), PreviousImports.begin(), PreviousImports.end());
        std::string Errors;
        const auto CodegenStart = Measure ? Clock::now() : Clock::time_point{};
        if (!WriteObject(*Interpreter, Module, Obj, bMemory ? &ObjectBytes : nullptr, Errors))
        {
            ObjectBytes.clear();
            // A failed native generation must never provide symbols to the next cell.
            bFailed = true;
            return Fail(Messages->Text + Errors);
        }
        if (Measure)
            Phases["coff_ms"] = MillisecondsSince(CodegenStart);
        bPending = true;
        PendingExports = std::move(Exports);
        PendingLibrary = Lib;
        Array LinkArgs;
        for (auto& Argument : Arguments)
            LinkArgs.push_back(std::move(Argument));
        Phases["ok"] = true;
        Phases["generation"] = static_cast<int64_t>(Next);
        Phases["diagnostics"] = Messages->Text;
        if (bMemory)
        {
            const llvm::StringRef Data(ObjectBytes.data(), ObjectBytes.size());
            Phases["object_bytes"] = static_cast<int64_t>(Data.size());
            Phases["object_sha256"] = llvm::toHex(llvm::SHA256::hash(llvm::arrayRefFromStringRef(Data)));
        }
        else
            Phases["arguments"] = std::move(LinkArgs);
        return Phases;
    }

    Object Check(llvm::StringRef Code)
    {
        if (Code.contains('\0'))
            return Fail("Notebook source contains a null character.");
        Messages->Text.clear();
        auto Unit = Interpreter->Parse(Code);
        if (!Unit)
            return Fail(Messages->Text + llvm::toString(Unit.takeError()));
        return Object{{"ok", true}, {"diagnostics", Messages->Text}};
    }

    Object Commit(const Object& Request)
    {
        if (!bPending || Request.getInteger("generation") != static_cast<int64_t>(Generation + 1))
            return Fail("The link result did not match the pending Notebook generation.");
        for (const auto& Name : PendingExports)
            Exported.insert(Name);
        if (!bMemory && !PendingExports.empty())
            PreviousImports.push_back(PendingLibrary);
        PendingExports.clear();
        PendingLibrary.clear();
        bPending = false;
        ++Generation;
        return Object{{"ok", true}};
    }

    static Object Identity()
    {
        return Object{{"ok", true}, {"pid", static_cast<int64_t>(GetCurrentProcessId())}};
    }

    Diagnostics* Messages = nullptr;
    std::unique_ptr<CompilerOnlyInterpreter> Interpreter;
    std::string Directory;
    std::vector<std::string> SystemLibraries, EngineLibraries, PreviousImports, ScopeNames;
    std::vector<std::string> PendingExports;
    std::string PendingLibrary;
    llvm::StringSet<> Exported;
    llvm::StringMap<int64_t> ScopeTokens;
    unsigned Generation = 0;
    bool bFailed = false;
    bool bPending = false;
    bool bMemory = false;
    llvm::SmallVector<char, 0> ObjectBytes;
};

NotebookArtifactCompiler::NotebookArtifactCompiler() : Compiler(std::make_unique<State>()) {}
NotebookArtifactCompiler::~NotebookArtifactCompiler() = default;

void NotebookArtifactCompiler::AppendObject(std::string& Reply)
{
    auto& Bytes = Compiler->ObjectBytes;
    if (!Bytes.empty())
    {
        Reply.push_back('\0');
        Reply.append(Bytes.data(), Bytes.size());
        Bytes.clear();
    }
}

Object NotebookArtifactCompiler::Run(const Object& Request)
{
    const auto Operation = Request.getString("operation");
    if (Operation == "create")
        return Compiler->Create(Request);
    if (Operation == "attach")
        return Compiler->Attach(Request);
    if (Operation == "commit")
        return Compiler->Commit(Request);
    if (!Compiler->Interpreter || Compiler->Directory.empty())
        return Fail("The compiler has not been attached to a Notebook session.");
    if (Operation == "process" || Operation == "evaluate_integer")
    {
        const auto Code = Request.getString("code");
        return Code ? Compiler->Build(*Code, Operation == "evaluate_integer", Request) : Fail("Missing Notebook source.");
    }
    if (Operation == "get_scope")
    {
        const auto Name = Request.getString("name");
        return Name ? Compiler->Scope(*Name) : Fail("Missing Notebook scope name.");
    }
    if (Operation == "check_source")
    {
        const auto Code = Request.getString("code");
        return Code ? Compiler->Check(*Code) : Fail("Missing Notebook source.");
    }
    if (Operation == "get_name")
    {
        const auto Token = Request.getInteger("scope");
        if (Token && *Token > 0 && static_cast<uint64_t>(*Token) <= Compiler->ScopeNames.size())
            return Object{{"ok", true}, {"name", Compiler->ScopeNames[*Token - 1]}};
        return Fail("Unknown Notebook scope handle.");
    }
    return Fail("Unknown compiler session operation.");
}
