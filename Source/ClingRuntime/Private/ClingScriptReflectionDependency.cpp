#include "ClingScriptReflectionDependency.h"

#include "Containers/Set.h"
#include "CoreGlobals.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "UObject/Class.h"
#include "UObject/EnumProperty.h"
#include "UObject/PropertyOptional.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

namespace ClingScriptReflection
{
namespace
{
using FObjectWitnesses = TArray<TWeakObjectPtr<const UObject>>;

bool CanReadReflection()
{
    return IsInGameThread() && !IsGarbageCollecting() && !UE::IsSavingPackage();
}

bool IsReady(const UObject& Object)
{
    return IsValid(&Object) && !Object.HasAnyFlags(RF_NeedLoad | RF_NeedPostLoad | RF_NeedPostLoadSubobjects | RF_NeedInitialization);
}

UObject* FindLoaded(const FString& Path)
{
    return Path.IsEmpty() ? nullptr : StaticFindObjectSafe(UObject::StaticClass(), nullptr, Path);
}

const UObject* FindLoadedDefault(const UClass& Class)
{
    // A lookup by the engine's CDO name avoids both construction and resolving
    // a lazy object handle in ClassDefaultObject.
    const UObject* Default = StaticFindObjectFast(
        UObject::StaticClass(), Class.GetOuter(), Class.GetDefaultObjectName());
    return Default && Default->GetClass() == &Class && Default->HasAnyFlags(RF_ClassDefaultObject)
        && IsReady(*Default) ? Default : nullptr;
}

bool SameIdentities(const FObjectWitnesses& Previous, const FObjectWitnesses& Current, bool bAllowNewDefaults)
{
    if (Previous.Num() != Current.Num())
    {
        return false;
    }
    for (int32 Index = 0; Index < Previous.Num(); ++Index)
    {
        if (bAllowNewDefaults && Previous[Index].IsExplicitlyNull())
        {
            continue;
        }
        if (!Previous[Index].HasSameIndexAndSerialNumber(Current[Index]))
        {
            return false;
        }
    }
    return true;
}

struct FLayoutEvidence
{
    FObjectWitnesses LinkedObjects;
    FObjectWitnesses ObservedDefaults;
    FXxHash128Builder Hash;
    bool bValid = true;

    void AddType(const UObject* Object)
    {
        AddIdentity(Object);
        const bool bFirstVisit = Object && !Visited.Contains(Object);
        AddValue(bFirstVisit);
        if (!bFirstVisit || !bValid)
        {
            return;
        }

        Visited.Add(Object);
        AddName(Object->GetFName());
        AddIdentity(Object->GetClass());
        if (const UEnum* Enum = Cast<UEnum>(Object))
        {
            AddEnum(*Enum);
        }
        else if (const UStruct* Struct = Cast<UStruct>(Object))
        {
            AddStruct(*Struct);
        }
        else
        {
            bValid = false;
        }
    }

private:
    TSet<const UObject*> Visited;

    template <typename T>
    void AddValue(T Value)
    {
        Hash.Update(&Value, sizeof(Value));
    }

    void AddName(FName Name)
    {
        AddValue(Name.GetComparisonIndex().ToUnstableInt());
        AddValue(Name.GetDisplayIndex().ToUnstableInt());
        AddValue(Name.GetNumber());
    }

    void AddIdentity(const UObject* Object)
    {
        LinkedObjects.Emplace(Object);
        bValid &= !Object || IsReady(*Object);
    }

    template <typename T>
    const T* ReadLoaded(const TObjectPtr<T>& Object)
    {
        if (!Object.IsResolved())
        {
            bValid = false;
            return nullptr;
        }
        return Object.Get();
    }

    void AddEnum(const UEnum& Enum)
    {
        AddValue(static_cast<uint8>(Enum.GetCppForm()));
        AddValue(Enum.NumEnums());
        for (int32 Index = 0; Index < Enum.NumEnums(); ++Index)
        {
            AddName(Enum.GetNameByIndex(Index));
            AddValue(Enum.GetValueByIndex(Index));
        }
    }

    void AddClass(const UClass& Class)
    {
        if (Class.bLayoutChanging)
        {
            bValid = false;
            return;
        }
        // GC schema assembly and first replication setup are lazy bookkeeping.
        constexpr EClassFlags SetupFlags = CLASS_TokenStreamAssembled | CLASS_ReplicationDataIsSetUp;
        AddValue(static_cast<uint32>(Class.ClassFlags & ~SetupFlags));
        AddValue(static_cast<uint64>(Class.ClassCastFlags));
        AddValue(Class.GetPropertiesStartOffset());
        AddName(Class.ClassConfigName);
        AddIdentity(ReadLoaded(Class.ClassWithin));
        AddValue(reinterpret_cast<UPTRINT>(Class.ClassConstructor));
        ObservedDefaults.Emplace(FindLoadedDefault(Class));

        AddValue(Class.Interfaces.Num());
        for (const FImplementedInterface& Edge : Class.Interfaces)
        {
            AddValue(Edge.PointerOffset);
            AddValue(Edge.bImplementedByK2);
            AddType(ReadLoaded(Edge.Class));
        }

        if (const UBlueprintGeneratedClass* Blueprint = Cast<UBlueprintGeneratedClass>(&Class))
        {
            AddValue(reinterpret_cast<UPTRINT>(Blueprint->UberGraphFramePointerProperty));
            AddType(ReadLoaded(Blueprint->UberGraphFunction));
        }

#if WITH_METADATA
        static const FName Metadata[] = {
            TEXT("IsBlueprintBase"), TEXT("BlueprintType"), TEXT("NotBlueprintType"),
            TEXT("CannotImplementInterfaceInBlueprint"), TEXT("ProhibitedInterfaces")
        };
        for (FName Key : Metadata)
        {
            AddValue(Class.HasMetaData(Key));
            const FString& Value = Class.GetMetaData(Key);
            AddValue(Value.Len());
            if (!Value.IsEmpty())
            {
                Hash.Update(*Value, sizeof(TCHAR) * static_cast<uint64>(Value.Len()));
            }
        }
#endif
    }

    void AddStruct(const UStruct& Struct)
    {
        AddValue(Struct.GetPropertiesSize());
        AddValue(Struct.GetStructureSize());
        AddValue(Struct.GetMinAlignment());
#if WITH_EDITORONLY_DATA
        AddValue(Struct.FieldPathSerialNumber);
#endif
        // Fully linked structures already have a resolved SuperStruct. Lazy
        // property constraints are checked separately before dereferencing.
        AddType(Struct.GetSuperStruct());

        if (const UClass* Class = Cast<UClass>(&Struct))
        {
            AddClass(*Class);
        }
        else if (const UFunction* Function = Cast<UFunction>(&Struct))
        {
            AddValue(static_cast<uint32>(Function->FunctionFlags));
            AddValue(Function->NumParms);
            AddValue(Function->ParmsSize);
            AddValue(Function->ReturnValueOffset);
        }
        else if (const UScriptStruct* ScriptStruct = Cast<UScriptStruct>(&Struct))
        {
            AddValue(static_cast<uint32>(ScriptStruct->StructFlags));
            AddValue(reinterpret_cast<UPTRINT>(ScriptStruct->GetCppStructOps()));
        }

        for (const FField* Field = Struct.ChildProperties; Field && bValid; Field = Field->Next)
        {
            AddValue(true);
            AddProperty(CastField<FProperty>(Field));
        }
        AddValue(false);

        for (TFieldIterator<UFunction> Function(&Struct, EFieldIteratorFlags::ExcludeSuper); Function && bValid; ++Function)
        {
            AddValue(true);
            AddType(*Function);
        }
        AddValue(false);
    }

    void AddProperty(const FProperty* Property)
    {
        // A compiler can replace field nodes without changing their names or
        // offsets. Linked property chains may still point at the prior nodes.
        AddValue(reinterpret_cast<UPTRINT>(Property));
        if (!Property)
        {
            return;
        }
        AddValue(reinterpret_cast<UPTRINT>(Property->GetClass()));
        AddName(Property->GetFName());
        AddValue(Property->GetOffset_ForInternal());
        AddValue(Property->ArrayDim);
        AddValue(Property->GetSize());
        AddValue(static_cast<uint64>(Property->GetPropertyFlags()));

        if (const FBoolProperty* Bool = CastField<FBoolProperty>(Property))
        {
            AddValue(Bool->GetByteOffset());
            AddValue(Bool->GetByteMask());
            AddValue(Bool->GetFieldMask());
        }
        else if (const FObjectPropertyBase* Object = CastField<FObjectPropertyBase>(Property))
        {
            AddIdentity(ReadLoaded(Object->PropertyClass));
            if (const FClassProperty* Class = CastField<FClassProperty>(Object))
            {
                AddIdentity(ReadLoaded(Class->MetaClass));
            }
            else if (const FSoftClassProperty* SoftClass = CastField<FSoftClassProperty>(Object))
            {
                AddIdentity(ReadLoaded(SoftClass->MetaClass));
            }
        }
        else if (const FInterfaceProperty* Interface = CastField<FInterfaceProperty>(Property))
        {
            AddIdentity(ReadLoaded(Interface->InterfaceClass));
        }
        else if (const FStructProperty* Struct = CastField<FStructProperty>(Property))
        {
            AddType(ReadLoaded(Struct->Struct));
        }
        else if (const FEnumProperty* Enum = CastField<FEnumProperty>(Property))
        {
            AddType(Enum->GetEnum());
            AddProperty(Enum->GetUnderlyingProperty());
        }
        else if (const FByteProperty* Byte = CastField<FByteProperty>(Property))
        {
            AddType(ReadLoaded(Byte->Enum));
        }
        else if (const FArrayProperty* Array = CastField<FArrayProperty>(Property))
        {
            AddProperty(Array->Inner);
        }
        else if (const FSetProperty* Set = CastField<FSetProperty>(Property))
        {
            AddProperty(Set->ElementProp);
        }
        else if (const FMapProperty* Map = CastField<FMapProperty>(Property))
        {
            AddProperty(Map->KeyProp);
            AddProperty(Map->ValueProp);
        }
        else if (const FOptionalProperty* Optional = CastField<FOptionalProperty>(Property))
        {
            AddProperty(Optional->GetValueProperty());
        }
        else if (const FDelegateProperty* Delegate = CastField<FDelegateProperty>(Property))
        {
            AddType(ReadLoaded(Delegate->SignatureFunction));
        }
        else if (const FMulticastDelegateProperty* Multicast = CastField<FMulticastDelegateProperty>(Property))
        {
            AddType(ReadLoaded(Multicast->SignatureFunction));
        }
        if (bValid)
        {
            // Struct and container alignment can access their linked type.
            AddValue(Property->GetMinAlignment());
        }
    }
};
}

FExternalTypeStamp FExternalTypeStamp::Capture(const FString& Path, UObject& Resolved)
{
    FExternalTypeStamp Stamp;
    if (!CanReadReflection() || FindLoaded(Path) != &Resolved || !IsReady(Resolved))
    {
        return Stamp;
    }

    FLayoutEvidence Evidence;
    Evidence.AddType(&Resolved);
    if (Evidence.bValid)
    {
        Stamp.Path = Path;
        Stamp.Type = &Resolved;
        Stamp.LinkedObjects = MoveTemp(Evidence.LinkedObjects);
        Stamp.ObservedDefaults = MoveTemp(Evidence.ObservedDefaults);
        Stamp.Layout = Evidence.Hash.Finalize();
        Stamp.bValid = true;
    }
    return Stamp;
}

bool FExternalTypeStamp::IsCurrent() const
{
    if (!bValid || !CanReadReflection())
    {
        return false;
    }
    UObject* Resolved = FindLoaded(Path);
    if (!Resolved || Resolved != Type.Get())
    {
        return false;
    }

    FLayoutEvidence Evidence;
    Evidence.AddType(Resolved);
    return Evidence.bValid && Layout == Evidence.Hash.Finalize()
        && SameIdentities(LinkedObjects, Evidence.LinkedObjects, false)
        && SameIdentities(ObservedDefaults, Evidence.ObservedDefaults, true);
}
}
