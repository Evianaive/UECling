#pragma once

#include <cstddef>

namespace UEClingClone
{
// Native layout used by the Win64 Worker self-clone paths.
struct NativeCloneInfo
{
    ULONG Length;
    HANDLE Process;
    HANDLE Thread;
    HANDLE ProcessId;
    HANDLE ThreadId;
    alignas(void*) unsigned char ImageInformation[64];
};

static_assert(sizeof(NativeCloneInfo) == 0x68);
static_assert(offsetof(NativeCloneInfo, Process) == 0x8);
static_assert(offsetof(NativeCloneInfo, ImageInformation) == 0x28);

using CloneUserProcess = LONG(NTAPI*)(ULONG, PSECURITY_DESCRIPTOR, PSECURITY_DESCRIPTOR, HANDLE, NativeCloneInfo*);
using TerminateSelf = LONG(NTAPI*)(HANDLE, LONG);
constexpr ULONG CreateSuspended = 1;
constexpr LONG StatusProcessCloned = 0x129;
}
