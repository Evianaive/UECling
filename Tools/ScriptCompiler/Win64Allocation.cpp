// Keep the Windows SDK's IMAGE_* macros out of the LLVM COFF reader.
#include <windows.h>

void* FindUEAllocationOperator(const char* Name)
{
    const auto Module = ::GetModuleHandleW(L"UnrealEditor-ClingLoadModule.dll");
    return Module ? reinterpret_cast<void*>(::GetProcAddress(Module, Name)) : nullptr;
}
