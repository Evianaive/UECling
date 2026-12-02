#include "ClingScriptCache.h"
#include "HAL/Platform.h"

#if WITH_EDITOR && PLATFORM_WINDOWS && PLATFORM_CPU_X86_FAMILY

#include "ClingScriptCacheAbi.h"
#include "Components/SceneComponent.h"
#include "Containers/StringConv.h"
#include "Containers/Ticker.h"
#include "CoreGlobals.h"
#include "Dom/JsonObject.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "GameFramework/Actor.h"
#include "HAL/FileManager.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Logging/LogMacros.h"
#include "Math/UnrealMathUtility.h"
#include "Misc/App.h"
#include "Misc/EngineVersion.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "Misc/ScopeRWLock.h"
#include "Misc/SecureHash.h"
#include "Serialization/Archive.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "Templates/SharedPointer.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/Class.h"
#include "UObject/GarbageCollection.h"
#include "UObject/Package.h"
#include "UObject/Script.h"
#include "UObject/Stack.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"
#include "UObject/UObjectGlobals.h"
#include "Windows/WindowsHWrapper.h"

DEFINE_LOG_CATEGORY_STATIC(LogClingScriptCache, Log, All);

namespace ClingScriptCache
{
namespace
{
using UECling::ScriptCache::CatalogVersion;
using UECling::ScriptCache::CatalogWithActorComponentsVersion;
using UECling::ScriptCache::CatalogWithIntPropertiesVersion;
using UECling::ScriptCache::EParentKind;
using UECling::ScriptCache::FCatalog;
using UECling::ScriptCache::FCatalogV2;
using UECling::ScriptCache::FCatalogV3;
using UECling::ScriptCache::FGetCatalog;
using UECling::ScriptCache::FIntPropertyDescriptor;
using UECling::ScriptCache::FSceneComponentDescriptor;
using UECling::ScriptCache::FTypeDescriptor;
using UECling::ScriptCache::FTypeDescriptorV2;
using UECling::ScriptCache::FTypeDescriptorV3;

constexpr uint32 ManifestVersion = 1;
static_assert(sizeof(void*) == 8, "The cached script ABI is Win64.");
constexpr TCHAR TypePackageName[] = TEXT("/Script/UEClingCachedScripts");
const FName ScriptValueName(TEXT("ScriptValue"));
const FName EvaluateName(TEXT("EvaluateScriptValue"));

struct FCachedIntProperty
{
    FName Name;
    int32 DefaultValue;

    bool operator==(const FCachedIntProperty& Other) const
    {
        return Name.IsEqual(Other.Name, ENameCase::CaseSensitive) && DefaultValue == Other.DefaultValue;
    }
};

struct FCachedSceneComponent
{
    FName Name;
    int32 AttachParentIndex;
    FVector RelativeLocation;

    bool operator==(const FCachedSceneComponent& Other) const
    {
        return Name.IsEqual(Other.Name, ENameCase::CaseSensitive) &&
            AttachParentIndex == Other.AttachParentIndex && RelativeLocation == Other.RelativeLocation;
    }
};

struct FCachedType
{
    FName Name;
    EParentKind ParentKind;
    int32 DefaultValue;
    int32 (*Evaluate)(int32);
    int32 (*EvaluateActor)(void*, int32);
    TArray<FCachedIntProperty> IntProperties;
    TArray<FCachedSceneComponent> SceneComponents;
};

struct FLoadedModule
{
    FString PathKey;
    void* Handle;
};

struct FPendingGeneration
{
    TArray<FLoadedModule> OwnedModules;
    TArray<FCachedType> Types;
    int32 DllCount = 0;
    bool bRetireOnIdle = false;

    ~FPendingGeneration()
    {
        for (int32 Index = OwnedModules.Num() - 1; Index >= 0; --Index)
        {
            FPlatformProcess::FreeDllHandle(OwnedModules[Index].Handle);
        }
    }
};

struct FGenerationLifetime
{
    FString Id;
    TArray<FLoadedModule> OwnedModules;
};

using FGenerationLease = TSharedPtr<FGenerationLifetime, ESPMode::ThreadSafe>;

struct FTypeBinding
{
    FIntProperty* Value;
    EParentKind ParentKind;
    int32 OriginalDefaultValue;
    int32 (*Evaluate)(int32);
    int32 (*EvaluateActor)(void*, int32);
    TArray<FCachedIntProperty> IntProperties;
    FGenerationLease Lifetime;
};

struct FAdditiveClassChange
{
    UClass* OldClass;
    const FCachedType* Definition;
    FName RetiredName;
    FName StagingName;
    UClass* NewClass = nullptr;
};

FRWLock BindingsLock;
TMap<UClass*, FTypeBinding> Bindings;
// Component defaults belong to the rooted UClass and survive evaluator replacement.
// Holding a shared layout lets constructors release the lock before calling UObject APIs.
using FSceneComponentLayout = TSharedPtr<const TArray<FCachedSceneComponent>, ESPMode::ThreadSafe>;
TMap<UClass*, FSceneComponentLayout> SceneComponentLayouts;
FGenerationLease ActiveLifetime;

// The following state is owned by the game thread. Modules with the original
// lifetime contract remain pinned even after their bindings are replaced.
TMap<FString, void*> PinnedHandles;
TArray<FGenerationLease> RetiredGenerations;
FTSTicker::FDelegateHandle RetirementTicker;
FString InstalledGeneration;
bool bUpdatingGeneration = false;
bool bCollectingGenerations = false;
bool bReinstanceRequiresRestart = false;

FGenerationLease AcceptGeneration(FPendingGeneration& Pending, const FString& Id)
{
    if (Pending.bRetireOnIdle)
    {
        FGenerationLease Generation = MakeShared<FGenerationLifetime, ESPMode::ThreadSafe>();
        Generation->Id = Id;
        Generation->OwnedModules = MoveTemp(Pending.OwnedModules);
        return Generation;
    }
    for (FLoadedModule& Module : Pending.OwnedModules)
    {
        PinnedHandles.Add(MoveTemp(Module.PathKey), Module.Handle);
    }
    Pending.OwnedModules.Reset();
    return nullptr;
}

void CollectRetiredGenerations()
{
    if (!IsInGameThread() || bUpdatingGeneration || bCollectingGenerations)
    {
        return;
    }
    TGuardValue<bool> Collecting(bCollectingGenerations, true);
    for (int32 Index = RetiredGenerations.Num() - 1; Index >= 0; --Index)
    {
        if (!RetiredGenerations[Index].IsUnique())
        {
            continue;
        }
        // New calls cannot acquire this retired generation. No calls still own
        // the lease, so the game thread can release its DLL references now.
        FGenerationLease Generation = MoveTemp(RetiredGenerations[Index]);
        RetiredGenerations.RemoveAtSwap(Index);
        int32 ReleasedCount = 0;
        for (int32 ModuleIndex = Generation->OwnedModules.Num() - 1; ModuleIndex >= 0; --ModuleIndex)
        {
            const FLoadedModule& Module = Generation->OwnedModules[ModuleIndex];
            if (::FreeLibrary(static_cast<HMODULE>(Module.Handle)))
            {
                ++ReleasedCount;
            }
            else
            {
                const DWORD Error = ::GetLastError();
                UE_LOG(LogClingScriptCache, Warning,
                    TEXT("script_cache retire=release_failed generation=%s file=%s error=%lu"),
                    *Generation->Id, *Module.PathKey, Error);
            }
        }
        if (ReleasedCount == Generation->OwnedModules.Num())
        {
            UE_LOG(LogClingScriptCache, Display, TEXT("script_cache retire=released generation=%s dlls=%d"),
                *Generation->Id, ReleasedCount);
        }
    }
}

void RetireGeneration(FGenerationLease&& Previous)
{
    if (!Previous)
    {
        return;
    }
    RetiredGenerations.Add(MoveTemp(Previous));
    if (!RetirementTicker.IsValid())
    {
        RetirementTicker = FTSTicker::GetCoreTicker().AddTicker(
            TEXT("UEClingScriptCacheRetirement"), 0.1f,
            [](float)
            {
                CollectRetiredGenerations();
                if (RetiredGenerations.IsEmpty())
                {
                    RetirementTicker.Reset();
                    return false;
                }
                return true;
            });
    }
}

void* ResolveDllHandle(const FString& Path, FPendingGeneration& Pending)
{
    FString PathKey = Path.ToLower();
    if (!Pending.bRetireOnIdle)
    {
        if (void* Pinned = PinnedHandles.FindRef(PathKey))
        {
            return Pinned;
        }
    }

    // The UE Windows loader can return a borrowed handle for an already
    // mapped DLL. Use an owning load so every unpinned candidate can be freed.
    FString NativePath = Path;
    FPaths::MakePlatformFilename(NativePath);
    DWORD PreviousErrorMode = 0;
    const BOOL bSetErrorMode = ::SetThreadErrorMode(
        SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &PreviousErrorMode);
    HMODULE Handle = ::LoadLibraryExW(*NativePath, nullptr,
        LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (bSetErrorMode)
    {
        ::SetThreadErrorMode(PreviousErrorMode, nullptr);
    }
    if (Handle)
    {
        Pending.OwnedModules.Add({MoveTemp(PathKey), Handle});
    }
    return Handle;
}

FString GetCacheDirectory()
{
    return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/ScriptCache"));
}

bool IsAsciiLetter(TCHAR Character)
{
    return (Character >= TEXT('a') && Character <= TEXT('z')) ||
        (Character >= TEXT('A') && Character <= TEXT('Z'));
}

bool IsAsciiDigit(TCHAR Character)
{
    return Character >= TEXT('0') && Character <= TEXT('9');
}

bool IsLeafName(const FString& Name)
{
    if (Name.IsEmpty() || !(IsAsciiLetter(Name[0]) || IsAsciiDigit(Name[0])) || Name[Name.Len() - 1] == TEXT('.'))
    {
        return false;
    }
    for (TCHAR Character : Name)
    {
        if (!(IsAsciiLetter(Character) || IsAsciiDigit(Character) || Character == TEXT('.') ||
            Character == TEXT('_') || Character == TEXT('-')))
        {
            return false;
        }
    }
    return true;
}

bool IsIdentifier(const FString& Name)
{
    if (Name.IsEmpty() || !(IsAsciiLetter(Name[0]) || Name[0] == TEXT('_')))
    {
        return false;
    }
    for (TCHAR Character : Name)
    {
        if (!(IsAsciiLetter(Character) || IsAsciiDigit(Character) || Character == TEXT('_')))
        {
            return false;
        }
    }
    return true;
}

TSharedPtr<FJsonObject> ReadVersionedJson(const FString& Path)
{
    FString Text;
    if (!FFileHelper::LoadFileToString(Text, *Path, FFileHelper::EHashOptions::None, FILEREAD_Silent))
    {
        return nullptr;
    }
    TSharedPtr<FJsonObject> Object;
    double Version = 0;
    if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Object) ||
        !Object.IsValid() || !Object->TryGetNumberField(TEXT("version"), Version) || Version != ManifestVersion)
    {
        return nullptr;
    }
    return Object;
}

bool ReadFileSha1(const FString& Path, FString& Result)
{
    TUniquePtr<FArchive> Archive(IFileManager::Get().CreateFileReader(*Path, FILEREAD_Silent));
    if (!Archive || Archive->TotalSize() <= 0)
    {
        return false;
    }

    FSHA1 Hash;
    uint8 Buffer[64 * 1024];
    for (int64 Remaining = Archive->TotalSize(); Remaining > 0;)
    {
        const int64 ReadSize = FMath::Min(Remaining, static_cast<int64>(sizeof(Buffer)));
        Archive->Serialize(Buffer, ReadSize);
        if (Archive->IsError())
        {
            return false;
        }
        Hash.Update(Buffer, ReadSize);
        Remaining -= ReadSize;
    }
    Result = Hash.Finalize().ToString();
    return true;
}

bool MatchesSha1(const FString& Path, const FString& ExpectedHash)
{
    FString Actual;
    return ExpectedHash.Len() == FSHAHash::GetStringLen() && ReadFileSha1(Path, Actual) &&
        Actual.Equals(ExpectedHash, ESearchCase::IgnoreCase);
}

UClass* GetNativeParent(EParentKind ParentKind)
{
    return ParentKind == EParentKind::Actor ? AActor::StaticClass() : UObject::StaticClass();
}

bool ResolveIntProperties(const FTypeDescriptorV2& Descriptor, FCachedType& Type, FString& Error)
{
    if (Descriptor.IntPropertyCount > static_cast<uint32>(MAX_int32) ||
        (Descriptor.IntPropertyCount != 0 && !Descriptor.IntProperties))
    {
        Error = FString::Printf(TEXT("invalid_int_properties type=%s"), *Type.Name.ToString());
        return false;
    }

    const UClass* Parent = GetNativeParent(Type.ParentKind);
    TSet<FName> Names;
    for (uint32 Index = 0; Index < Descriptor.IntPropertyCount; ++Index)
    {
        const FIntPropertyDescriptor& Property = Descriptor.IntProperties[Index];
        const FString Name = Property.Name ? FString(UTF8_TO_TCHAR(Property.Name)) : FString();
        if (Name.Len() >= NAME_SIZE || !IsIdentifier(Name))
        {
            Error = FString::Printf(TEXT("invalid_int_property_name type=%s index=%u"), *Type.Name.ToString(), Index);
            return false;
        }

        const FName PropertyName(*Name);
        if (PropertyName.IsNone() || PropertyName == NAME_Class || PropertyName == NAME_Outer ||
            PropertyName == NAME_Name || PropertyName == ScriptValueName || PropertyName == EvaluateName ||
            Parent->FindPropertyByName(PropertyName) || Parent->FindFunctionByName(PropertyName) ||
            Names.Contains(PropertyName))
        {
            Error = FString::Printf(TEXT("reserved_or_duplicate_int_property type=%s name=%s"), *Type.Name.ToString(), *Name);
            return false;
        }

        Names.Add(PropertyName);
        Type.IntProperties.Add({PropertyName, Property.DefaultValue});
    }
    return true;
}

bool ResolveSceneComponents(const FTypeDescriptorV3& Descriptor, FCachedType& Type, FString& Error)
{
    if (Descriptor.SceneComponentCount == 0 ||
        Descriptor.SceneComponentCount > UECling::ScriptCache::MaxSceneComponentCount || !Descriptor.SceneComponents)
    {
        Error = FString::Printf(TEXT("invalid_scene_components type=%s"), *Type.Name.ToString());
        return false;
    }

    const UClass* Parent = GetNativeParent(Type.ParentKind);
    TSet<FName> Names;
    for (const FCachedIntProperty& Property : Type.IntProperties)
    {
        Names.Add(Property.Name);
    }
    for (uint32 Index = 0; Index < Descriptor.SceneComponentCount; ++Index)
    {
        const FSceneComponentDescriptor& Component = Descriptor.SceneComponents[Index];
        const FString Name = Component.Name ? FString(UTF8_TO_TCHAR(Component.Name)) : FString();
        if (Name.Len() >= NAME_SIZE || !IsIdentifier(Name))
        {
            Error = FString::Printf(TEXT("invalid_scene_component_name type=%s index=%u"), *Type.Name.ToString(), Index);
            return false;
        }
        const FName ComponentName(*Name);
        if (ComponentName.IsNone() || ComponentName == NAME_Class || ComponentName == NAME_Outer ||
            ComponentName == NAME_Name || ComponentName == ScriptValueName || ComponentName == EvaluateName ||
            Parent->FindPropertyByName(ComponentName) || Parent->FindFunctionByName(ComponentName) || Names.Contains(ComponentName))
        {
            Error = FString::Printf(TEXT("reserved_or_duplicate_scene_component type=%s name=%s"), *Type.Name.ToString(), *Name);
            return false;
        }
        const int32 ParentIndex = Component.AttachParentIndex;
        if (Index == 0 ? ParentIndex != INDEX_NONE : ParentIndex < 0 || ParentIndex >= static_cast<int32>(Index))
        {
            Error = FString::Printf(TEXT("invalid_scene_component_attachment type=%s name=%s"), *Type.Name.ToString(), *Name);
            return false;
        }
        if (!FMath::IsFinite(Component.RelativeX) || !FMath::IsFinite(Component.RelativeY) || !FMath::IsFinite(Component.RelativeZ))
        {
            Error = FString::Printf(TEXT("invalid_scene_component_location type=%s name=%s"), *Type.Name.ToString(), *Name);
            return false;
        }
        Names.Add(ComponentName);
        Type.SceneComponents.Add({ComponentName, ParentIndex, FVector(Component.RelativeX, Component.RelativeY, Component.RelativeZ)});
    }
    return true;
}

bool ResolveModule(const FJsonObject& Module, const FString& Directory, TSet<FString>& SeenModules,
    TSet<FName>& SeenTypes, FPendingGeneration& Pending, FString& Error)
{
    FString File, ExportName, Sha1;
    if (!Module.TryGetStringField(TEXT("file"), File) || !IsLeafName(File) ||
        !File.EndsWith(TEXT(".dll"), ESearchCase::IgnoreCase) ||
        !Module.TryGetStringField(TEXT("export"), ExportName) || !IsIdentifier(ExportName) ||
        !Module.TryGetStringField(TEXT("sha1"), Sha1))
    {
        Error = TEXT("invalid_dll_entry");
        return false;
    }
    const FString FileKey = File.ToLower();
    if (SeenModules.Contains(FileKey))
    {
        Error = FString::Printf(TEXT("duplicate_dll file=%s"), *File);
        return false;
    }
    SeenModules.Add(FileKey);
    const FString Path = Directory / File;
    if (!MatchesSha1(Path, Sha1))
    {
        Error = FString::Printf(TEXT("missing_or_hash_mismatch file=%s"), *File);
        return false;
    }

    void* Handle = ResolveDllHandle(Path, Pending);
    if (!Handle)
    {
        Error = FString::Printf(TEXT("load_failed file=%s"), *File);
        return false;
    }
    const auto GetCatalog = reinterpret_cast<FGetCatalog>(FPlatformProcess::GetDllExport(Handle, *ExportName));
    const FCatalog* Catalog = GetCatalog ? GetCatalog() : nullptr;
    // Each standard-layout catalog begins with its version. Access the rest using the matching type.
    const uint32 Version = Catalog ? *reinterpret_cast<const uint32*>(Catalog) : 0;
    if (Version != CatalogVersion && Version != CatalogWithIntPropertiesVersion && Version != CatalogWithActorComponentsVersion)
    {
        Error = FString::Printf(TEXT("invalid_catalog file=%s"), *File);
        return false;
    }
    const FCatalogV2* CatalogV2 = Version == CatalogWithIntPropertiesVersion
        ? reinterpret_cast<const FCatalogV2*>(Catalog) : nullptr;
    const FCatalogV3* CatalogV3 = Version == CatalogWithActorComponentsVersion
        ? reinterpret_cast<const FCatalogV3*>(Catalog) : nullptr;
    const uint32 Count = CatalogV3 ? CatalogV3->Count : (CatalogV2 ? CatalogV2->Count : Catalog->Count);
    if (Count == 0 || Count > static_cast<uint32>(MAX_int32 - Pending.Types.Num()) ||
        (CatalogV3 ? !CatalogV3->Types : (CatalogV2 ? !CatalogV2->Types : !Catalog->Types)))
    {
        Error = FString::Printf(TEXT("invalid_catalog file=%s"), *File);
        return false;
    }
    for (uint32 Index = 0; Index < Count; ++Index)
    {
        const FTypeDescriptorV3* TypeV3 = CatalogV3 ? &CatalogV3->Types[Index] : nullptr;
        const FTypeDescriptorV2* TypeV2 = TypeV3 ? &TypeV3->Base : (CatalogV2 ? &CatalogV2->Types[Index] : nullptr);
        const FTypeDescriptor& Type = TypeV2 ? TypeV2->Base : Catalog->Types[Index];
        if (!Type.Name || (TypeV3 ? Type.Evaluate || !TypeV3->EvaluateActor || Type.ParentKind != EParentKind::Actor : !Type.Evaluate) ||
            (Type.ParentKind != EParentKind::Object && Type.ParentKind != EParentKind::Actor))
        {
            Error = FString::Printf(TEXT("invalid_type file=%s index=%u"), *File, Index);
            return false;
        }
        const FString Name(UTF8_TO_TCHAR(Type.Name));
        if (Name.Len() >= NAME_SIZE || !IsIdentifier(Name))
        {
            Error = FString::Printf(TEXT("invalid_type_name file=%s index=%u"), *File, Index);
            return false;
        }
        const FName TypeName(*Name);
        if (TypeName.IsNone() || SeenTypes.Contains(TypeName))
        {
            Error = FString::Printf(TEXT("invalid_or_duplicate_type name=%s"), *Name);
            return false;
        }
        FCachedType Definition{TypeName, Type.ParentKind, Type.DefaultValue, Type.Evaluate,
            TypeV3 ? TypeV3->EvaluateActor : nullptr, {}, {}};
        if ((TypeV2 && !ResolveIntProperties(*TypeV2, Definition, Error)) ||
            (TypeV3 && !ResolveSceneComponents(*TypeV3, Definition, Error)))
        {
            return false;
        }
        SeenTypes.Add(TypeName);
        Pending.Types.Add(MoveTemp(Definition));
    }
    return true;
}

bool ResolveGeneration(const FString& Root, const FString& Id, FPendingGeneration& Pending, FString& Error)
{
    if (!IsLeafName(Id))
    {
        Error = TEXT("invalid_generation_id");
        return false;
    }
    const FString Directory = Root / Id;
    const TSharedPtr<FJsonObject> Manifest = ReadVersionedJson(Directory / TEXT("manifest.json"));
    if (!Manifest)
    {
        Error = TEXT("missing_or_invalid_manifest");
        return false;
    }
    FString ManifestId, Project, Platform;
    double Changelist = 0;
    const TArray<TSharedPtr<FJsonValue>>* Modules = nullptr;
    if (!Manifest->TryGetStringField(TEXT("id"), ManifestId) || !ManifestId.Equals(Id, ESearchCase::CaseSensitive) ||
        !Manifest->TryGetNumberField(TEXT("engine_changelist"), Changelist) ||
        Changelist != FEngineVersion::Current().GetChangelist() ||
        !Manifest->TryGetStringField(TEXT("platform"), Platform) || !Platform.Equals(TEXT("Win64"), ESearchCase::CaseSensitive) ||
        !Manifest->TryGetStringField(TEXT("project"), Project) ||
        !Project.Equals(FApp::GetProjectName(), ESearchCase::CaseSensitive) ||
        !Manifest->TryGetArrayField(TEXT("dlls"), Modules) || Modules->IsEmpty())
    {
        Error = TEXT("invalid_manifest_identity_or_modules");
        return false;
    }
    if (const TSharedPtr<FJsonValue> Retirement = Manifest->TryGetField(TEXT("retire_on_idle")))
    {
        if (Retirement->Type != EJson::Boolean)
        {
            Error = TEXT("invalid_retire_on_idle");
            return false;
        }
        Pending.bRetireOnIdle = Retirement->AsBool();
    }

    TSet<FString> SeenModules;
    TSet<FName> SeenTypes;
    for (const TSharedPtr<FJsonValue>& Element : *Modules)
    {
        if (!Element || Element->Type != EJson::Object || !Element->AsObject())
        {
            Error = TEXT("invalid_dll_entry");
            return false;
        }
        if (!ResolveModule(*Element->AsObject(), Directory, SeenModules, SeenTypes, Pending, Error))
        {
            return false;
        }
    }
    Pending.DllCount = Modules->Num();
    return true;
}

bool CheckRegistrationConflicts(const FPendingGeneration& Pending, FString& Error)
{
    if (UPackage* Package = FindPackage(nullptr, TypePackageName))
    {
        for (const FCachedType& Type : Pending.Types)
        {
            if (FindObjectFast<UObject>(Package, Type.Name))
            {
                Error = FString::Printf(TEXT("package_type_conflict name=%s"), *Type.Name.ToString());
                return false;
            }
        }
    }
    return true;
}

void InvokeScript(UObject* Context, FFrame& Stack, RESULT_DECL)
{
    P_FINISH;
    int32 (*Evaluate)(int32) = nullptr;
    int32 (*EvaluateActor)(void*, int32) = nullptr;
    int32 Input = 0;
    FGenerationLease Lease;
    {
        FReadScopeLock Lock(BindingsLock);
        for (UClass* Type = Context->GetClass(); Type; Type = Type->GetSuperClass())
        {
            if (const FTypeBinding* Binding = Bindings.Find(Type))
            {
                Evaluate = Binding->Evaluate;
                EvaluateActor = Binding->EvaluateActor;
                Input = Binding->Value->GetPropertyValue_InContainer(Context);
                Lease = Binding->Lifetime;
                break;
            }
        }
    }
    // Release the lock before calling script code. The lease stays alive
    // through its return, including when it re-enters this cache.
    int32 Result = 0;
    if (EvaluateActor)
    {
        Result = EvaluateActor(static_cast<AActor*>(Context), Input);
    }
    else if (Evaluate)
    {
        Result = Evaluate(Input);
    }
    *static_cast<int32*>(RESULT_PARAM) = Result;
}

void ConstructCachedActor(const FObjectInitializer& Initializer)
{
    AActor::StaticClass()->ClassConstructor(Initializer);
    AActor* Actor = static_cast<AActor*>(Initializer.GetObj());
    FSceneComponentLayout Layout;
    {
        FReadScopeLock Lock(BindingsLock);
        for (UClass* Type = Actor->GetClass(); Type; Type = Type->GetSuperClass())
        {
            if (const FSceneComponentLayout* Found = SceneComponentLayouts.Find(Type))
            {
                Layout = *Found;
                break;
            }
        }
    }
    if (!Layout)
    {
        return;
    }

    TArray<USceneComponent*, TInlineAllocator<8>> Components;
    Components.Reserve(Layout->Num());
    for (const FCachedSceneComponent& Descriptor : *Layout)
    {
        USceneComponent* Component = Initializer.CreateDefaultSubobject<USceneComponent>(Actor, Descriptor.Name);
        Components.Add(Component);
        if (Component)
        {
            if (Descriptor.AttachParentIndex == INDEX_NONE)
            {
                Actor->SetRootComponent(Component);
                if (Actor->HasAnyFlags(RF_ClassDefaultObject))
                {
                    // A non-native CDO copies its parent class's reflected defaults after construction.
                    // Reapply the declared root before PostInitProperties if it was cleared by that copy.
                    FObjectInitializer::Get().AddPropertyPostInitCallback([Actor, Component]
                    {
                        if (!Actor->GetRootComponent())
                        {
                            Actor->SetRootComponent(Component);
                        }
                    });
                }
            }
            else if (USceneComponent* AttachParent = Components[Descriptor.AttachParentIndex])
            {
                Component->SetupAttachment(AttachParent);
            }
            Component->SetRelativeLocation(Descriptor.RelativeLocation);
        }
    }
}

FIntProperty* AddCachedIntProperty(UClass* Type, FName Name)
{
    FIntProperty* Property = new FIntProperty(Type, Name);
    Property->SetPropertyFlags(CPF_Edit | CPF_BlueprintVisible);
    Type->AddCppProperty(Property);
    return Property;
}

UClass* CreateType(UPackage* Package, FName ObjectName, EObjectFlags ObjectFlags,
    const FCachedType& Definition, FTypeBinding& Binding)
{
    UClass* Parent = GetNativeParent(Definition.ParentKind);
    // UE's persistent event-frame collector treats every non-native class in
    // a Blueprint's ancestry as a UBlueprintGeneratedClass. Script classes
    // bring their own reflected layout and have no source Blueprint asset.
    UBlueprintGeneratedClass* Type = NewObject<UBlueprintGeneratedClass>(Package, ObjectName, ObjectFlags);
    Type->bCooked = true;
    Type->SetSuperStruct(Parent);
    Type->ClassWithin = Parent->ClassWithin;
    Type->ClassConfigName = Parent->ClassConfigName;
    Type->ClassFlags |= (Parent->ClassFlags & CLASS_ScriptInherit) | CLASS_Constructed;
    Type->SetMetaData(TEXT("IsBlueprintBase"), TEXT("true"));
    Type->SetMetaData(TEXT("BlueprintType"), TEXT("true"));

    // AddCppProperty prepends. Keep ScriptValue first and the additional fields in catalog order.
    TArray<FIntProperty*> IntProperties;
    IntProperties.SetNumUninitialized(Definition.IntProperties.Num());
    for (int32 Index = IntProperties.Num() - 1; Index >= 0; --Index)
    {
        IntProperties[Index] = AddCachedIntProperty(Type, Definition.IntProperties[Index].Name);
    }
    FIntProperty* Value = AddCachedIntProperty(Type, ScriptValueName);

    UFunction* Function = NewObject<UFunction>(Type, EvaluateName, RF_Public);
    Function->FunctionFlags = FUNC_Public | FUNC_Native | FUNC_BlueprintCallable;
    FIntProperty* ReturnValue = new FIntProperty(Function, TEXT("ReturnValue"));
    ReturnValue->SetPropertyFlags(CPF_Parm | CPF_OutParm | CPF_ReturnParm);
    Function->AddCppProperty(ReturnValue);
    Function->Next = Type->Children;
    Type->Children = Function;
    Type->AddFunctionToFunctionMap(Function, EvaluateName);
    Type->AddNativeFunction(TEXT("EvaluateScriptValue"), &InvokeScript);
    Function->Bind();
    Function->StaticLink(true);

    if (!Definition.SceneComponents.IsEmpty())
    {
        FWriteScopeLock Lock(BindingsLock);
        SceneComponentLayouts.Add(Type, MakeShared<TArray<FCachedSceneComponent>, ESPMode::ThreadSafe>(Definition.SceneComponents));
        Type->ClassConstructor = &ConstructCachedActor;
    }
    Type->Bind();
    Type->StaticLink(true);
    Type->AssembleReferenceTokenStream();
    UObject* DefaultObject = Type->GetDefaultObject();
    Value->SetPropertyValue_InContainer(DefaultObject, Definition.DefaultValue);
    for (int32 Index = 0; Index < IntProperties.Num(); ++Index)
    {
        IntProperties[Index]->SetPropertyValue_InContainer(DefaultObject, Definition.IntProperties[Index].DefaultValue);
    }
    Type->UpdateCustomPropertyListForPostConstruction();
    Type->AddToRoot();
    Binding = {Value, Definition.ParentKind, Definition.DefaultValue, Definition.Evaluate,
        Definition.EvaluateActor, Definition.IntProperties, {}};
    return Type;
}

void RecordKnownGood(const FString& Root, const FString& Id)
{
    const FString Receipt = Root / TEXT("last-good.json");
    FString RecordedId;
    if (const TSharedPtr<FJsonObject> Recorded = ReadVersionedJson(Receipt);
        Recorded && Recorded->TryGetStringField(TEXT("generation"), RecordedId) &&
        RecordedId.Equals(Id, ESearchCase::CaseSensitive))
    {
        return;
    }

    const FString Text = FString::Printf(TEXT("{\"version\":1,\"generation\":\"%s\"}\n"), *Id);
    const FString TempPath = FPaths::CreateTempFilename(*Root, TEXT("last-good-"));
    // The Windows platform file's MoveFile does not replace an existing path.
    if (!FFileHelper::SaveStringToFile(Text, *TempPath, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM) ||
        !::MoveFileExW(*TempPath, *Receipt, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        IFileManager::Get().Delete(*TempPath);
        UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache receipt_write_failed generation=%s"), *Id);
    }
}

void InstallResolvedGeneration(const FString& Root, const FString& Id, FPendingGeneration& Pending,
    bool bFallback, double StartedAt)
{
    UPackage* Package = CreatePackage(TypePackageName);
    Package->SetPackageFlags(PKG_CompiledIn | PKG_RuntimeGenerated | PKG_InMemoryOnly);
    Package->MarkAsFullyLoaded();
    FGenerationLease Lifetime = AcceptGeneration(Pending, Id);
    for (const FCachedType& Type : Pending.Types)
    {
        FTypeBinding Binding;
        UClass* Registered = CreateType(Package, Type.Name, RF_Public | RF_Standalone, Type, Binding);
        Binding.Lifetime = Lifetime;
        FWriteScopeLock Lock(BindingsLock);
        Bindings.Add(Registered, MoveTemp(Binding));
    }
    ActiveLifetime = MoveTemp(Lifetime);
    InstalledGeneration = Id;
    RecordKnownGood(Root, Id);
    UE_LOG(LogClingScriptCache, Display,
        TEXT("script_cache status=loaded generation=%s types=%d dlls=%d fallback=%d elapsed_ms=%.3f"),
        *Id, Pending.Types.Num(), Pending.DllCount, bFallback ? 1 : 0,
        (FPlatformTime::Seconds() - StartedAt) * 1000.0);
}

bool TryInstallGeneration(const FString& Root, const FString& Id, bool bFallback, double StartedAt)
{
    FPendingGeneration Pending;
    FString Error;
    if (!ResolveGeneration(Root, Id, Pending, Error) || !CheckRegistrationConflicts(Pending, Error))
    {
        UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache status=rejected generation=%s reason=%s"),
            IsLeafName(Id) ? *Id : TEXT("<invalid>"), *Error);
        return false;
    }
    InstallResolvedGeneration(Root, Id, Pending, bFallback, StartedAt);
    return true;
}

bool BuildReplacementBindings(const FPendingGeneration& Pending, TMap<UClass*, FTypeBinding>& Replacement,
    FString& Error, TArray<FAdditiveClassChange>* Changes = nullptr)
{
    FReadScopeLock Lock(BindingsLock);
    if (Pending.Types.Num() != Bindings.Num())
    {
        Error = FString::Printf(TEXT("type_set_mismatch expected=%d actual=%d"), Bindings.Num(), Pending.Types.Num());
        return false;
    }

    TMap<FName, const FCachedType*> ByName;
    ByName.Reserve(Pending.Types.Num());
    for (const FCachedType& Type : Pending.Types)
    {
        ByName.Add(Type.Name, &Type);
    }
    Replacement.Reserve(Bindings.Num());
    for (const TPair<UClass*, FTypeBinding>& Entry : Bindings)
    {
        const FName TypeName = Entry.Key->GetFName();
        const FCachedType* Type = ByName.FindRef(TypeName);
        if (!Type || !Type->Name.IsEqual(TypeName, ENameCase::CaseSensitive))
        {
            Error = FString::Printf(TEXT("type_set_mismatch name=%s"), *TypeName.ToString());
            return false;
        }
        if (Type->ParentKind != Entry.Value.ParentKind || Type->DefaultValue != Entry.Value.OriginalDefaultValue)
        {
            Error = FString::Printf(TEXT("type_layout_or_default_mismatch name=%s"), *TypeName.ToString());
            return false;
        }
        const FSceneComponentLayout* ActiveLayout = SceneComponentLayouts.Find(Entry.Key);
        if (bool(Type->EvaluateActor) != bool(Entry.Value.EvaluateActor) ||
            (ActiveLayout ? **ActiveLayout != Type->SceneComponents : !Type->SceneComponents.IsEmpty()))
        {
            Error = FString::Printf(TEXT("type_component_layout_mismatch name=%s"), *TypeName.ToString());
            return false;
        }
        if (Type->IntProperties != Entry.Value.IntProperties)
        {
            if (Type->EvaluateActor || !Changes || Type->IntProperties.Num() <= Entry.Value.IntProperties.Num())
            {
                Error = FString::Printf(TEXT("type_layout_or_default_mismatch name=%s"), *TypeName.ToString());
                return false;
            }
            for (int32 Index = 0; Index < Entry.Value.IntProperties.Num(); ++Index)
            {
                if (!(Type->IntProperties[Index] == Entry.Value.IntProperties[Index]))
                {
                    Error = FString::Printf(TEXT("type_layout_or_default_mismatch name=%s"), *TypeName.ToString());
                    return false;
                }
            }
            Changes->Add({Entry.Key, Type, NAME_None, NAME_None});
            continue;
        }
        FTypeBinding Binding = Entry.Value;
        Binding.Evaluate = Type->Evaluate;
        Binding.EvaluateActor = Type->EvaluateActor;
        Binding.Lifetime.Reset();
        Replacement.Add(Entry.Key, MoveTemp(Binding));
    }
    return true;
}

const TCHAR* GetGenerationUpdateBlocker(bool bRequireInstalledGeneration = true)
{
    if (bUpdatingGeneration || bCollectingGenerations)
    {
        return TEXT("update_in_progress");
    }
    if (bReinstanceRequiresRestart)
    {
        return TEXT("reinstance_requires_restart");
    }
    return bRequireInstalledGeneration && InstalledGeneration.IsEmpty() ? TEXT("no_installed_generation") : nullptr;
}

void ApplyResolvedReplacement(const FString& Root, const FString& Id, FPendingGeneration& Pending,
    TMap<UClass*, FTypeBinding>& Replacement, double StartedAt)
{
    FGenerationLease Lifetime = AcceptGeneration(Pending, Id);
    for (TPair<UClass*, FTypeBinding>& Entry : Replacement)
    {
        Entry.Value.Lifetime = Lifetime;
    }
    FGenerationLease PreviousLifetime;
    {
        FWriteScopeLock Lock(BindingsLock);
        PreviousLifetime = MoveTemp(ActiveLifetime);
        ActiveLifetime = MoveTemp(Lifetime);
        Swap(Bindings, Replacement);
    }
    RetireGeneration(MoveTemp(PreviousLifetime));
    InstalledGeneration = Id;
    RecordKnownGood(Root, Id);
    UE_LOG(LogClingScriptCache, Display,
        TEXT("script_cache reload=applied generation=%s types=%d dlls=%d elapsed_ms=%.3f"),
        *Id, Pending.Types.Num(), Pending.DllCount, (FPlatformTime::Seconds() - StartedAt) * 1000.0);
}

bool WriteAdoptedIndex(const FString& Root, const FString& Id, const FString& Previous)
{
    const FString Index = Root / TEXT("active.json");
    const FString Temp = FPaths::CreateTempFilename(*Root, TEXT("active-"));
    const FString Json = FString::Printf(TEXT("{\"version\":1,\"current\":\"%s\",\"previous\":\"%s\"}\n"), *Id, *Previous);
    if (!FFileHelper::SaveStringToFile(Json, *Temp, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM) ||
        !::MoveFileExW(*Temp, *Index, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    {
        IFileManager::Get().Delete(*Temp);
        return false;
    }
    return true;
}

bool CanAdopt(const FString& Id, FString& Error)
{
    if (!IsLeafName(Id))
    {
        Error = TEXT("invalid_generation_id");
        return false;
    }
    if (!IsInGameThread())
    {
        Error = TEXT("requires_game_thread");
        return false;
    }
    if (const TCHAR* Reason = GetGenerationUpdateBlocker(false))
    {
        Error = Reason;
        return false;
    }
    return true;
}

HANDLE OpenPublishLock(const FString& Root)
{
    const FString PublishLockPath = Root / TEXT("publish.lock");
    return ::CreateFileW(*PublishLockPath, GENERIC_READ | GENERIC_WRITE, 0, nullptr,
        OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
}

bool AdoptLockedGeneration(const FString& Root, const FString& Id, FString& Error,
    const FString& SavedFilename = FString(), const FMD5Hash* SavedHash = nullptr)
{
    const double StartedAt = FPlatformTime::Seconds();
    if (Id.Equals(InstalledGeneration, ESearchCase::CaseSensitive))
    {
        FString Published;
        const TSharedPtr<FJsonObject> Index = ReadVersionedJson(Root / TEXT("active.json"));
        if (Index && Index->TryGetStringField(TEXT("current"), Published) && Published.Equals(Id, ESearchCase::CaseSensitive))
        {
            UE_LOG(LogClingScriptCache, Display, TEXT("script_cache adopt=unchanged generation=%s"), *Id);
            return true;
        }
        Error = TEXT("installed_index_mismatch");
        return false;
    }

    const bool bFirst = InstalledGeneration.IsEmpty();
    FPendingGeneration Pending;
    TMap<UClass*, FTypeBinding> Replacement;
    if (!ResolveGeneration(Root, Id, Pending, Error) ||
        !(bFirst ? CheckRegistrationConflicts(Pending, Error) : BuildReplacementBindings(Pending, Replacement, Error)))
    {
        return false;
    }

    FString Previous = InstalledGeneration;
    if (bFirst)
    {
        if (const TSharedPtr<FJsonObject> Receipt = ReadVersionedJson(Root / TEXT("last-good.json"));
            Receipt && Receipt->TryGetStringField(TEXT("generation"), Previous) &&
            (!IsLeafName(Previous) || Previous.Equals(Id, ESearchCase::IgnoreCase)))
        {
            Previous.Reset();
        }
    }

    // Perform all recoverable validation before writing the active index.
    // The remaining install and binding swap use the prepared generation.
    if (SavedHash && FMD5Hash::HashFile(*SavedFilename) != *SavedHash)
    {
        Error = TEXT("saved_package_changed");
        return false;
    }
    if (!WriteAdoptedIndex(Root, Id, Previous))
    {
        Error = TEXT("active_index_write_failed");
        return false;
    }
    if (bFirst)
    {
        InstallResolvedGeneration(Root, Id, Pending, false, StartedAt);
    }
    else
    {
        ApplyResolvedReplacement(Root, Id, Pending, Replacement, StartedAt);
    }
    UE_LOG(LogClingScriptCache, Display, TEXT("script_cache adopt=applied generation=%s"), *Id);
    return true;
}

void AdoptStagedGeneration(const TArray<FString>& Arguments)
{
    const FString Id = Arguments.Num() == 1 ? Arguments[0] : FString();
    FString Error;
    if (CanAdopt(Id, Error))
    {
        TGuardValue<bool> Updating(bUpdatingGeneration, true);
        const FString Root = GetCacheDirectory();
        const HANDLE PublishLock = OpenPublishLock(Root);
        if (PublishLock != INVALID_HANDLE_VALUE)
        {
            ON_SCOPE_EXIT { ::CloseHandle(PublishLock); };
            if (AdoptLockedGeneration(Root, Id, Error))
            {
                return;
            }
        }
        else
        {
            Error = TEXT("publish_lock_unavailable");
        }
    }
    UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache adopt=rejected generation=%s reason=%s"),
        IsLeafName(Id) ? *Id : TEXT("<invalid>"), *Error);
}

void ReloadCurrentGeneration()
{
    if (!IsInGameThread())
    {
        UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache reload=rejected generation=<unknown> reason=requires_game_thread"));
        return;
    }
    if (const TCHAR* Reason = GetGenerationUpdateBlocker(false))
    {
        UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache reload=rejected generation=<unknown> reason=%s"), Reason);
        return;
    }

    TGuardValue<bool> Updating(bUpdatingGeneration, true);
    const double StartedAt = FPlatformTime::Seconds();
    const FString Root = GetCacheDirectory();
    const TSharedPtr<FJsonObject> Index = ReadVersionedJson(Root / TEXT("active.json"));
    FString Current;
    if (!Index || !Index->TryGetStringField(TEXT("current"), Current) || !IsLeafName(Current))
    {
        UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache reload=rejected generation=<invalid> reason=missing_or_invalid_index"));
        return;
    }
    if (Current.Equals(InstalledGeneration, ESearchCase::CaseSensitive))
    {
        UE_LOG(LogClingScriptCache, Display, TEXT("script_cache reload=unchanged generation=%s"), *Current);
        return;
    }
    if (InstalledGeneration.IsEmpty())
    {
        TryInstallGeneration(Root, Current, false, StartedAt);
        return;
    }

    FPendingGeneration Pending;
    TMap<UClass*, FTypeBinding> Replacement;
    FString Error;
    if (!ResolveGeneration(Root, Current, Pending, Error) || !BuildReplacementBindings(Pending, Replacement, Error))
    {
        UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache reload=rejected generation=%s reason=%s"), *Current, *Error);
        return;
    }

    ApplyResolvedReplacement(Root, Current, Pending, Replacement, StartedAt);
}

FAutoConsoleCommand ReloadCommand(
    TEXT("UECling.ScriptCache.Reload"),
    TEXT("Install the first published script cache generation or reload it when reflected types and defaults are unchanged."),
    FConsoleCommandDelegate::CreateStatic(&ReloadCurrentGeneration));

FAutoConsoleCommand AdoptCommand(
    TEXT("UECling.ScriptCache.Adopt"),
    TEXT("Validate and adopt a staged UECling script cache generation."),
    FConsoleCommandWithArgsDelegate::CreateStatic(&AdoptStagedGeneration));

FAutoConsoleCommand CollectCommand(
    TEXT("UECling.ScriptCache.Collect"),
    TEXT("Release retired UECling script DLLs whose manifest permits retirement and whose calls have ended."),
    FConsoleCommandDelegate::CreateStatic(&CollectRetiredGenerations));

constexpr ERenameFlags ReinstanceRenameFlags = REN_DontCreateRedirectors | REN_NonTransactional | REN_DoNotDirty;

FName MakeDefaultObjectName(FName ClassName)
{
    FNameBuilder Name;
    Name.Append(DEFAULT_OBJECT_PREFIX);
    ClassName.AppendString(Name);
    return FName(*Name);
}

bool IsClassPathAvailable(UPackage* Package, FName ClassName)
{
    return !FindObjectFast<UObject>(Package, ClassName) &&
        !FindObjectFast<UObject>(Package, MakeDefaultObjectName(ClassName));
}

bool IsClassAtPath(UPackage* Package, UClass* Class, FName ClassName)
{
    UObject* DefaultObject = Class->GetDefaultObject(false);
    return DefaultObject && FindObjectFast<UObject>(Package, ClassName) == Class &&
        FindObjectFast<UObject>(Package, MakeDefaultObjectName(ClassName)) == DefaultObject;
}

bool PlanClassRenames(UPackage* Package, TArray<FAdditiveClassChange>& Changes, FString& Error)
{
    for (FAdditiveClassChange& Change : Changes)
    {
        Change.RetiredName = MakeUniqueObjectName(Package, UClass::StaticClass(), TEXT("UEClingReinstanceOld"));
        Change.StagingName = MakeUniqueObjectName(Package, UClass::StaticClass(), TEXT("UEClingReinstanceNew"));
        if (!IsClassAtPath(Package, Change.OldClass, Change.Definition->Name) ||
            !IsClassPathAvailable(Package, Change.RetiredName) || !IsClassPathAvailable(Package, Change.StagingName) ||
            !Change.OldClass->Rename(*Change.RetiredName.ToString(), nullptr, ReinstanceRenameFlags | REN_Test))
        {
            Error = FString::Printf(TEXT("class_or_default_object_name_conflict name=%s"), *Change.Definition->Name.ToString());
            return false;
        }
    }
    return true;
}

bool PublishReplacementClass(UPackage* Package, const FAdditiveClassChange& Change)
{
    const FName Name = Change.Definition->Name;
    if (!Change.OldClass->Rename(*Change.RetiredName.ToString(), nullptr, ReinstanceRenameFlags) ||
        !IsClassPathAvailable(Package, Name) ||
        !Change.NewClass->Rename(*Name.ToString(), nullptr, ReinstanceRenameFlags) ||
        !IsClassAtPath(Package, Change.NewClass, Name))
    {
        return false;
    }
    Change.OldClass->ClassFlags |= CLASS_NewerVersionExists;
    Change.OldClass->SetFlags(RF_NewerVersionExists);
    Change.OldClass->ClearFlags(RF_Public | RF_Standalone);
    Change.NewClass->ClearFlags(RF_Transient);
    Change.NewClass->SetFlags(RF_Public | RF_Standalone);
    return true;
}
}

bool ReinstanceCurrentGeneration(TFunctionRef<void(const TMap<UClass*, UClass*>&)> ReinstanceClasses)
{
    if (!IsInGameThread() || IsGarbageCollecting())
    {
        const TCHAR* Reason = IsInGameThread() ? TEXT("garbage_collection_in_progress") : TEXT("requires_game_thread");
        UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache reinstance=rejected generation=<unknown> reason=%s"), Reason);
        return false;
    }
    if (const TCHAR* Reason = GetGenerationUpdateBlocker())
    {
        UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache reinstance=rejected generation=<unknown> reason=%s"), Reason);
        return false;
    }

    TGuardValue<bool> Updating(bUpdatingGeneration, true);
    const double StartedAt = FPlatformTime::Seconds();
    const FString Root = GetCacheDirectory();
    const TSharedPtr<FJsonObject> Index = ReadVersionedJson(Root / TEXT("active.json"));
    FString Current;
    if (!Index || !Index->TryGetStringField(TEXT("current"), Current) || !IsLeafName(Current))
    {
        UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache reinstance=rejected generation=<invalid> reason=missing_or_invalid_index"));
        return false;
    }
    if (Current.Equals(InstalledGeneration, ESearchCase::CaseSensitive))
    {
        UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache reinstance=rejected generation=%s reason=already_installed"), *Current);
        return false;
    }

    FPendingGeneration Pending;
    TArray<FAdditiveClassChange> Changes;
    TMap<UClass*, FTypeBinding> Replacement;
    FString Error;
    if (!ResolveGeneration(Root, Current, Pending, Error) || !BuildReplacementBindings(Pending, Replacement, Error, &Changes))
    {
        UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache reinstance=rejected generation=%s reason=%s"), *Current, *Error);
        return false;
    }
    if (Changes.IsEmpty())
    {
        UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache reinstance=rejected generation=%s reason=no_additive_layout_change"), *Current);
        return false;
    }

    UPackage* Package = FindPackage(nullptr, TypePackageName);
    if (!Package || !PlanClassRenames(Package, Changes, Error))
    {
        UE_LOG(LogClingScriptCache, Warning, TEXT("script_cache reinstance=rejected generation=%s reason=%s"),
            *Current, Package ? *Error : TEXT("missing_type_package"));
        return false;
    }

    TMap<UClass*, UClass*> ClassReplacements;
    ClassReplacements.Reserve(Changes.Num());
    // The editor reinstancer removes the old class's root. Retain it until
    // its old binding is removed even if the callback triggers a collection.
    TArray<TStrongObjectPtr<UClass>> OldClasses;
    OldClasses.Reserve(Changes.Num());
    for (FAdditiveClassChange& Change : Changes)
    {
        FTypeBinding Binding;
        Change.NewClass = CreateType(Package, Change.StagingName, RF_Transient, *Change.Definition, Binding);
        Replacement.Add(Change.NewClass, MoveTemp(Binding));
        ClassReplacements.Add(Change.OldClass, Change.NewClass);
        OldClasses.Emplace(Change.OldClass);
    }

    FGenerationLease Lifetime = AcceptGeneration(Pending, Current);
    for (TPair<UClass*, FTypeBinding>& Entry : Replacement)
    {
        Entry.Value.Lifetime = Lifetime;
    }
    {
        FWriteScopeLock Lock(BindingsLock);
        for (const FAdditiveClassChange& Change : Changes)
        {
            Bindings.Add(Change.NewClass, Replacement.FindChecked(Change.NewClass));
        }
    }

    // After renaming begins, both sets of bindings must survive a partial
    // failure. Keep the previous receipt and reject subsequent updates.
    bReinstanceRequiresRestart = true;
    for (const FAdditiveClassChange& Change : Changes)
    {
        if (!PublishReplacementClass(Package, Change))
        {
            UE_LOG(LogClingScriptCache, Error,
                TEXT("script_cache reinstance=failed generation=%s reason=class_publication_failed name=%s requires_restart=1"),
                *Current, *Change.Definition->Name.ToString());
            return false;
        }
    }

    ReinstanceClasses(ClassReplacements);
    for (const FAdditiveClassChange& Change : Changes)
    {
        if (!IsClassAtPath(Package, Change.NewClass, Change.Definition->Name))
        {
            for (const TStrongObjectPtr<UClass>& OldClass : OldClasses)
            {
                if (!OldClass->IsRooted())
                {
                    OldClass->AddToRoot();
                }
            }
            UE_LOG(LogClingScriptCache, Error,
                TEXT("script_cache reinstance=failed generation=%s reason=class_path_changed_during_reinstance name=%s requires_restart=1"),
                *Current, *Change.Definition->Name.ToString());
            return false;
        }
    }

    FGenerationLease PreviousLifetime;
    {
        FWriteScopeLock Lock(BindingsLock);
        PreviousLifetime = MoveTemp(ActiveLifetime);
        ActiveLifetime = MoveTemp(Lifetime);
        Swap(Bindings, Replacement);
    }
    for (const FAdditiveClassChange& Change : Changes)
    {
        if (Change.OldClass->IsRooted())
        {
            Change.OldClass->RemoveFromRoot();
        }
    }
    InstalledGeneration = Current;
    RecordKnownGood(Root, Current);
    RetireGeneration(MoveTemp(PreviousLifetime));
    bReinstanceRequiresRestart = false;
    UE_LOG(LogClingScriptCache, Display,
        TEXT("script_cache reinstance=applied generation=%s classes=%d types=%d dlls=%d elapsed_ms=%.3f"),
        *Current, Changes.Num(), Pending.Types.Num(), Pending.DllCount, (FPlatformTime::Seconds() - StartedAt) * 1000.0);
    return true;
}

bool StageAndAdopt(const FString& Id, const FString& Dll, const FString& Pdb,
    const FString& ExpectedGeneration, const FString& SavedFilename, const FMD5Hash& SavedHash, FString& Error)
{
    if (!CanAdopt(Id, Error))
    {
        return false;
    }

    TGuardValue<bool> Updating(bUpdatingGeneration, true);
    IFileManager& Files = IFileManager::Get();
    const FString Root = GetCacheDirectory();
    if (!Files.MakeDirectory(*Root, true))
    {
        Error = TEXT("cache_directory_unavailable");
        return false;
    }
    const HANDLE PublishLock = OpenPublishLock(Root);
    if (PublishLock == INVALID_HANDLE_VALUE)
    {
        Error = TEXT("publish_lock_unavailable");
        return false;
    }
    ON_SCOPE_EXIT { ::CloseHandle(PublishLock); };

    // Another Editor or publisher may have advanced the shared cache while
    // this Editor's Worker was compiling. Keep that index and our bindings.
    const FString IndexPath = Root / TEXT("active.json");
    FString Published;
    const TSharedPtr<FJsonObject> Index = ReadVersionedJson(IndexPath);
    if ((Files.FileExists(*IndexPath) && (!Index || !Index->TryGetStringField(TEXT("current"), Published))) ||
        Published != ExpectedGeneration || InstalledGeneration != ExpectedGeneration)
    {
        Error = TEXT("active_generation_changed");
        return false;
    }

    const FString Directory = Root / Id;
    if (Files.DirectoryExists(*Directory) || !Files.MakeDirectory(*Directory, false))
    {
        Error = TEXT("stage_directory_unavailable");
        return false;
    }
    const FString StagedDll = Directory / TEXT("Script.dll");
    const FString StagedPdb = Directory / TEXT("Script.pdb");
    FString DllHash, PdbHash;
    if (Files.Copy(*StagedDll, *Dll, false) != COPY_OK || Files.Copy(*StagedPdb, *Pdb, false) != COPY_OK ||
        !ReadFileSha1(StagedDll, DllHash) || !ReadFileSha1(StagedPdb, PdbHash))
    {
        Error = TEXT("stage_artifact_failed");
        return false;
    }

    const TSharedRef<FJsonObject> Module = MakeShared<FJsonObject>();
    Module->SetStringField(TEXT("file"), TEXT("Script.dll"));
    Module->SetStringField(TEXT("export"), TEXT("UEClingGetScriptCatalog"));
    Module->SetStringField(TEXT("sha1"), DllHash);
    Module->SetStringField(TEXT("pdb"), TEXT("Script.pdb"));
    Module->SetStringField(TEXT("pdb_sha1"), PdbHash);
    const TSharedRef<FJsonObject> Manifest = MakeShared<FJsonObject>();
    Manifest->SetNumberField(TEXT("version"), ManifestVersion);
    Manifest->SetNumberField(TEXT("engine_changelist"), FEngineVersion::Current().GetChangelist());
    Manifest->SetStringField(TEXT("id"), Id);
    Manifest->SetStringField(TEXT("platform"), TEXT("Win64"));
    Manifest->SetStringField(TEXT("project"), FApp::GetProjectName());
    Manifest->SetArrayField(TEXT("dlls"), { MakeShared<FJsonValueObject>(Module) });
    FString Text;
    const TSharedRef<TJsonWriter<>> Writer = TJsonWriterFactory<>::Create(&Text);
    if (!FJsonSerializer::Serialize(Manifest, Writer) ||
        !FFileHelper::SaveStringToFile(Text, *(Directory / TEXT("manifest.json")), FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM))
    {
        Error = TEXT("stage_manifest_write_failed");
        return false;
    }
    return AdoptLockedGeneration(Root, Id, Error, SavedFilename, &SavedHash);
}

bool HasActiveIndex()
{
    return FPaths::FileExists(GetCacheDirectory() / TEXT("active.json"));
}

bool HasInstalledTypes()
{
    FReadScopeLock Lock(BindingsLock);
    return !Bindings.IsEmpty();
}

FString GetInstalledGeneration()
{
    check(IsInGameThread());
    return InstalledGeneration;
}

void Install()
{
    check(IsInGameThread());
    if (bUpdatingGeneration || HasInstalledTypes())
    {
        return;
    }

    TGuardValue<bool> Updating(bUpdatingGeneration, true);
    const double StartedAt = FPlatformTime::Seconds();
    const FString Root = GetCacheDirectory();
    const FString IndexPath = Root / TEXT("active.json");
    const TSharedPtr<FJsonObject> Index = ReadVersionedJson(IndexPath);
    if (!Index)
    {
        UE_LOG(LogClingScriptCache, Display, TEXT("script_cache status=unavailable reason=missing_or_invalid_index"));
        return;
    }
    FString Current, Previous;
    Index->TryGetStringField(TEXT("current"), Current);
    Index->TryGetStringField(TEXT("previous"), Previous);
    if (TryInstallGeneration(Root, Current, false, StartedAt) ||
        (!Previous.IsEmpty() && !Previous.Equals(Current, ESearchCase::IgnoreCase) &&
            TryInstallGeneration(Root, Previous, true, StartedAt)))
    {
        return;
    }
    UE_LOG(LogClingScriptCache, Display, TEXT("script_cache status=unavailable reason=no_valid_generation"));
}
}

#else

namespace ClingScriptCache
{
bool HasActiveIndex() { return false; }
bool HasInstalledTypes() { return false; }
void Install() {}
FString GetInstalledGeneration()
{
    return {};
}

bool StageAndAdopt(const FString&, const FString&, const FString&, const FString&, const FString&, const FMD5Hash&, FString& Error)
{
    Error = TEXT("unsupported_platform");
    return false;
}
bool ReinstanceCurrentGeneration(TFunctionRef<void(const TMap<UClass*, UClass*>&)>) { return false; }
}

#endif
