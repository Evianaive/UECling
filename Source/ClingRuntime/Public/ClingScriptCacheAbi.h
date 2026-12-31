#pragma once

#include <stdint.h>

namespace UECling::ScriptCache
{
inline constexpr uint32_t CatalogVersion = 1;
inline constexpr uint32_t CatalogWithIntPropertiesVersion = 2;
inline constexpr uint32_t CatalogWithActorComponentsVersion = 3;
inline constexpr uint32_t MaxSceneComponentCount = 64;

enum class EParentKind : int32_t
{
    Object = 0,
    Actor = 1
};

// A Win64 DLL exports an extern "C" function that returns this catalog.
// Catalog storage and callable entries must remain valid while its DLL is loaded.
// A generation declaring "retire_on_idle": true runs evaluators synchronously.
// Its modules cannot leave work, callbacks, or native objects behind that can
// reference the DLL after the evaluator returns. The host may unload them after
// replacing the generation and waiting for its last call to return.
struct FTypeDescriptor
{
    const char* Name;
    EParentKind ParentKind;
    int32_t DefaultValue;
    int32_t (*Evaluate)(int32_t);
};

struct FCatalog
{
    uint32_t Version;
    uint32_t Count;
    const FTypeDescriptor* Types;
};

struct FIntPropertyDescriptor
{
    const char* Name;
    int32_t DefaultValue;
};

struct FTypeDescriptorV2
{
    FTypeDescriptor Base;
    uint32_t IntPropertyCount;
    const FIntPropertyDescriptor* IntProperties;
};

struct FCatalogV2
{
    uint32_t Version;
    uint32_t Count;
    const FTypeDescriptorV2* Types;
};

// The first component is the actor root and has an attach parent index of -1.
// Each subsequent component attaches to an earlier component in the array.
struct FSceneComponentDescriptor
{
    const char* Name;
    int32_t AttachParentIndex;
    double RelativeX;
    double RelativeY;
    double RelativeZ;
};

struct FTypeDescriptorV3
{
    FTypeDescriptorV2 Base;
    // Only Actor types use V3. The legacy Evaluate entry is null. The host
    // passes the live AActor pointer as an opaque, borrowed call argument.
    int32_t (*EvaluateActor)(void*, int32_t);
    uint32_t SceneComponentCount;
    const FSceneComponentDescriptor* SceneComponents;
};

struct FCatalogV3
{
    uint32_t Version;
    uint32_t Count;
    const FTypeDescriptorV3* Types;
};

// Exports return a pointer with FCatalog's version prefix. The consumer reads
// Version before interpreting the remainder as the matching catalog type.
using FGetCatalog = const FCatalog* (*)();
}
