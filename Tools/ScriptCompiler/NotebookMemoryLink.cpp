// Optional Win64 Notebook linker. This target contains no Clang frontend.
// The owner serializes publication and activation on the Editor game thread.
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/RTDyldObjectLinkingLayer.h"
#include "llvm/Object/COFF.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/TargetSelect.h"
#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

void* FindUEAllocationOperator(const char* Name);

namespace
{
using namespace llvm;
using namespace llvm::orc;

constexpr const char* AllocationOperators[] = {
#define UECLING_WIN64_OPERATOR(Name) Name,
#include "../../Source/ThirdParty/ClingLibrary/Public/ClingWin64Operators.inl"
#undef UECLING_WIN64_OPERATOR
};

std::string Validate(MemoryBufferRef Buffer, StringRef Digest, bool Editor)
{
    auto Actual = SHA256::hash(arrayRefFromStringRef(Buffer.getBuffer()));
    if (!Digest.equals_insensitive(toHex(Actual)))
        return "Notebook object checksum mismatch.";
    auto Parsed = object::COFFObjectFile::create(Buffer);
    if (!Parsed)
        return toString(Parsed.takeError());
    auto& File = **Parsed;
    if (File.getMachine() != COFF::IMAGE_FILE_MACHINE_AMD64 || File.getPE32PlusHeader() || File.getPE32Header())
        return "The memory linker requires an x64 COFF object.";
    if (Editor)
    {
        // A cell is first in its own search order. Do not let it shadow
        // one member of the global allocation family with a local definition.
        for (auto Symbol : File.symbols())
        {
            auto Flags = Symbol.getFlags();
            if (!Flags)
                return toString(Flags.takeError());
            if (*Flags & object::SymbolRef::SF_Undefined)
                continue;
            auto Name = Symbol.getName();
            if (!Name)
                return toString(Name.takeError());
            if (llvm::is_contained(AllocationOperators, *Name))
                return "Notebook cells cannot replace a UE global allocation operator: " + Name->str();
        }
    }
    for (auto Section : File.sections())
    {
        auto Name = Section.getName();
        if (!Name)
            return toString(Name.takeError());
        // The Notebook compiler extracts global ctors/dtors into explicit
        // calls. Do not run unhandled CRT tables or thread-local initializers.
        if (Name->starts_with(".CRT") || Name->starts_with(".tls"))
            return "CRT tables and TLS require the normal DLL linker.";
        for (auto Reloc : Section.relocations())
        {
            const auto Type = Reloc.getType();
            if (Type != COFF::IMAGE_REL_AMD64_ADDR64 && Type != COFF::IMAGE_REL_AMD64_ADDR32NB &&
                Type != COFF::IMAGE_REL_AMD64_SECREL && Type != COFF::IMAGE_REL_AMD64_SECTION &&
                !(Type >= COFF::IMAGE_REL_AMD64_REL32 && Type <= COFF::IMAGE_REL_AMD64_REL32_5))
                return "Unsupported COFF relocation. Use the normal DLL linker.";
            if (Reloc.getSymbol() == File.symbol_end())
                return "The COFF relocation has no symbol.";
        }
    }
    return {};
}

struct Session
{
    std::string Errors;
    std::unique_ptr<LLJIT> Jit;
    std::vector<JITDylib*> Published;
    bool Editor = false;

    std::string Open(bool InEditor)
    {
        static std::once_flag Targets;
        std::call_once(Targets, [] {
            InitializeNativeTarget();
            InitializeNativeTargetAsmPrinter();
            InitializeNativeTargetAsmParser();
        });
        LLJITBuilder Builder;
        Builder.setNumCompileThreads(0);
        Builder.setPlatformSetUp(setUpInactivePlatform);
        auto Created = Builder.create();
        if (!Created)
            return toString(Created.takeError());
        Jit = std::move(*Created);
        Jit->getExecutionSession().setErrorReporter([this](Error E) { Errors += toString(std::move(E)) + "\n"; });
        if (!isa<RTDyldObjectLinkingLayer>(Jit->getObjLinkingLayer()) || !Jit->getProcessSymbolsJITDylib())
            return "This Notebook requires the tested RuntimeDyld COFF backend.";
        Editor = InEditor;
        if (Editor)
        {
            // Process-wide lookup can find a different plugin's allocator.
            // Pin each UE entry before the first cell can run an initializer.
            SymbolMap Symbols;
            for (const char* Name : AllocationOperators)
            {
                auto Address = FindUEAllocationOperator(Name);
                if (!Address)
                    return std::string("Rebuild ClingLoadModule. Missing UE allocation operator: ") + Name;
                Symbols[Jit->mangleAndIntern(Name)] = ExecutorSymbolDef(ExecutorAddr::fromPtr(Address),
                    JITSymbolFlags::Exported | JITSymbolFlags::Callable);
            }
            if (auto E = Jit->getMainJITDylib().define(absoluteSymbols(std::move(Symbols))))
                return toString(std::move(E));
        }
        return {};
    }

    std::string Add(std::unique_ptr<MemoryBuffer> Buffer, unsigned Generation, bool Evaluate, void*& Init, void*& Value)
    {
        if (Generation != Published.size() + 1)
            return "Out-of-order Notebook object.";
        const auto Suffix = std::to_string(Generation);
        auto Cell = Jit->createJITDylib("Cell" + Suffix);
        if (!Cell)
            return toString(Cell.takeError());
        JITDylibSearchOrder Search;
        if (Editor)
            Search.push_back({&Jit->getMainJITDylib(), JITDylibLookupFlags::MatchExportedSymbolsOnly});
        for (auto It = Published.rbegin(); It != Published.rend(); ++It)
            Search.push_back({*It, JITDylibLookupFlags::MatchExportedSymbolsOnly});
        Search.push_back({Jit->getProcessSymbolsJITDylib().get(), JITDylibLookupFlags::MatchExportedSymbolsOnly});
        Cell->setLinkOrder(std::move(Search));
        if (auto E = Jit->addObjectFile(*Cell, std::move(Buffer)))
            return toString(std::move(E));
        auto Entry = Jit->lookup(*Cell, "UEClingNotebookInitialize");
        if (!Entry)
            return Errors + toString(Entry.takeError());
        if (Evaluate)
        {
            auto Eval = Jit->lookup(*Cell, "UEClingNotebookValue" + Suffix);
            if (!Eval)
                return Errors + toString(Eval.takeError());
            Value = Eval->toPtr<void*>();
        }
        if (!Errors.empty())
            return Errors;
        Init = Entry->toPtr<void*>();
        Published.push_back(&*Cell);
        return {};
    }
};
}

// The only cross-module values are PODs and opaque handles. The DLL and
// published images stay mapped: UE may keep delegates into an older cell.
static int LinkObject(bool Editor, void** Owner, unsigned Generation,
    const void* Data, unsigned Size, const char* Checksum, int Evaluate, void** Init, void** Value,
    char* Error, unsigned Capacity)
{
    if (!Owner || !Data || !Size || Size > 16 * 1024 * 1024 || !Checksum || !Init || !Value || !Error || Capacity < 2)
        return 0;
    *Init = *Value = nullptr;
    auto Fail = [&](const std::string& Text) {
        const auto Bytes = std::min<size_t>(Capacity - 1, Text.size());
        std::memcpy(Error, Text.data(), Bytes);
        Error[Bytes] = 0;
        return 0;
    };
    auto Buffer = llvm::MemoryBuffer::getMemBufferCopy({static_cast<const char*>(Data), Size}, "Notebook.obj");
    auto Problem = Validate(Buffer->getMemBufferRef(), Checksum, Editor);
    if (!Problem.empty())
        return Fail(Problem);
    std::unique_ptr<Session> First;
    auto* Current = static_cast<Session*>(*Owner);
    if (!Current)
    {
        First = std::make_unique<Session>();
        Current = First.get();
        if (auto Message = Current->Open(Editor); !Message.empty())
            return Fail(Message);
    }
    if (Current->Editor != Editor)
        return Fail("Cannot change the allocation provider of an existing Notebook session.");
    if (auto Message = Current->Add(std::move(Buffer), Generation, Evaluate != 0, *Init, *Value); !Message.empty())
        return Fail(Message);
    if (First)
        *Owner = First.release();
    return 1;
}

// The standalone tools use V1 without an Editor. An updated Editor requires
// V2 so that it cannot silently run with a linker that lacks UE allocation support.
extern "C" __declspec(dllexport) int UEClingLinkObjectV1(void** Owner, unsigned Generation,
    const void* Data, unsigned Size, const char* Checksum, int Evaluate, void** Init, void** Value,
    char* Error, unsigned Capacity)
{
    return LinkObject(false, Owner, Generation, Data, Size, Checksum, Evaluate, Init, Value, Error, Capacity);
}

extern "C" __declspec(dllexport) int UEClingLinkObjectV2(void** Owner, unsigned Generation,
    const void* Data, unsigned Size, const char* Checksum, int Evaluate, void** Init, void** Value,
    char* Error, unsigned Capacity)
{
    return LinkObject(true, Owner, Generation, Data, Size, Checksum, Evaluate, Init, Value, Error, Capacity);
}

extern "C" __declspec(dllexport) void* UEClingFindObjectExportV1(void* Owner, const char* Name)
{
    auto* Current = static_cast<Session*>(Owner);
    if (!Current || !Name || Current->Published.empty())
        return nullptr;
    auto Symbol = Current->Jit->lookup(*Current->Published.back(), Name);
    if (!Symbol)
    {
        llvm::consumeError(Symbol.takeError());
        return nullptr;
    }
    return Symbol->toPtr<void*>();
}
