#include "ClingScriptReflectionProperty.h"

#include "StructUtils/UserDefinedStruct.h"
#include "UObject/Class.h"
#include "UObject/EnumProperty.h"
#include "UObject/StrProperty.h"
#include "UObject/UnrealType.h"

namespace ClingScriptReflection
{
namespace
{
using namespace UECling::ScriptCache;
using EKind = EReflectedPropertyKind;
using EFlag = EReflectedPropertyFlags;

constexpr uint32 Flag(EFlag Value)
{
    return static_cast<uint32>(Value);
}

constexpr uint32 MemberFlags = Flag(EFlag::Editable) | Flag(EFlag::BlueprintReadOnly)
    | Flag(EFlag::Transient) | Flag(EFlag::SaveGame) | Flag(EFlag::Instanced)
    | Flag(EFlag::BlueprintVisible);
constexpr uint32 DirectionFlags = Flag(EFlag::Out) | Flag(EFlag::Reference) | Flag(EFlag::Const)
    | Flag(EFlag::Return);
constexpr uint32 ParameterFlags = Flag(EFlag::Parameter) | DirectionFlags;
constexpr int32 MaxTypeDepth = 16;

struct FResolvedType
{
    EKind Kind;
    UObject* TypeObject = nullptr;
    TUniquePtr<FResolvedType> Element;
    TUniquePtr<FResolvedType> Key;
    bool bHashable = false;
};

bool IsContainer(EKind Kind)
{
    return Kind == EKind::Array || Kind == EKind::Set || Kind == EKind::Map;
}

bool IsObjectConstraint(EKind Kind)
{
    return Kind == EKind::Object || Kind == EKind::Class || Kind == EKind::WeakObject
        || Kind == EKind::SoftObject || Kind == EKind::SoftClass || Kind == EKind::Interface;
}

bool ValidateFlags(const FReflectedPropertyDescriptor& Descriptor, FString& Error)
{
    const uint32 Flags = Descriptor.Flags;
    if (Flags & ~(MemberFlags | ParameterFlags))
    {
        Error = TEXT("unknown reflected property flags");
        return false;
    }
    const bool bParameter = (Flags & Flag(EFlag::Parameter)) != 0;
    if (!bParameter && (Flags & DirectionFlags))
    {
        Error = TEXT("parameter direction flags require Parameter");
        return false;
    }
    if (bParameter && ((Flags & MemberFlags) || Descriptor.DefaultValue != nullptr))
    {
        Error = TEXT("function parameters cannot use member flags or member defaults");
        return false;
    }
    if ((Flags & Flag(EFlag::Return)) && (Flags & (Flag(EFlag::Reference) | Flag(EFlag::Const))))
    {
        Error = TEXT("a return property cannot be a reference or const parameter");
        return false;
    }
    if ((Flags & Flag(EFlag::Out)) && (Flags & Flag(EFlag::Const)) && !(Flags & Flag(EFlag::Reference)))
    {
        Error = TEXT("a const out parameter must also be a reference parameter");
        return false;
    }
    return true;
}

bool ResolveConstraint(const FReflectedPropertyType& Type, FResolveType ResolveType,
    FResolvedType& Resolved, FString& Error)
{
    const FString TypePath = UTF8_TO_TCHAR(Type.TypePath);
    Resolved.TypeObject = ResolveType(TypePath);
    if (IsObjectConstraint(Type.Kind))
    {
        if (const UClass* Class = Cast<UClass>(Resolved.TypeObject);
            Class && (Type.Kind != EKind::Interface || Class->HasAnyClassFlags(CLASS_Interface)))
        {
            if (Type.Kind == EKind::Interface)
            {
                Resolved.bHashable = false;
            }
            return true;
        }
        Error = FString::Printf(TEXT("property class was not resolved: %s"), *TypePath);
        return false;
    }

    if (Type.Kind == EKind::Struct)
    {
        const UScriptStruct* Struct = Cast<UScriptStruct>(Resolved.TypeObject);
        if (!Struct)
        {
            Error = FString::Printf(TEXT("property struct was not resolved: %s"), *TypePath);
            return false;
        }
        // LinkInternal uses the native struct ops' computed flags; user-defined
        // structs without ops use reflection to hash their members.
        const UScriptStruct::ICppStructOps* Ops = Struct->GetCppStructOps();
        Resolved.bHashable = Ops ? Ops->HasGetTypeHash() : Struct->IsA<UUserDefinedStruct>();
        return true;
    }

    const UEnum* Enum = Cast<UEnum>(Resolved.TypeObject);
    if (!Enum)
    {
        Error = FString::Printf(TEXT("property enum was not resolved: %s"), *TypePath);
        return false;
    }
    // V4 uses byte-backed enum storage. UEnum carries enumerator values, not
    // the size or signedness of the native C++ enum's underlying type.
    for (int32 Index = 0; Index < Enum->NumEnums(); ++Index)
    {
        const int64 Value = Enum->GetValueByIndex(Index);
        if (Value < 0 || Value > MAX_uint8)
        {
            Error = FString::Printf(TEXT("V4 enum requires byte-sized values: %s"), *TypePath);
            return false;
        }
    }
    return true;
}

bool ResolvePropertyType(const FReflectedPropertyType* Type, FResolveType ResolveType,
    TArray<const FReflectedPropertyType*, TInlineAllocator<MaxTypeDepth>>& Ancestors,
    FResolvedType& Resolved, FString& Error, bool bRequireHash = false)
{
    if (Type == nullptr)
    {
        Error = TEXT("missing reflected property type");
        return false;
    }
    if (Ancestors.Num() >= MaxTypeDepth || Ancestors.Contains(Type))
    {
        Error = TEXT("reflected property type is recursive or too deeply nested");
        return false;
    }
    if (Type->Kind < EKind::Bool || Type->Kind > EKind::Interface)
    {
        Error = TEXT("unknown reflected property kind");
        return false;
    }

    const bool bContainer = IsContainer(Type->Kind);
    const bool bMap = Type->Kind == EKind::Map;
    const bool bNamed = IsObjectConstraint(Type->Kind) || Type->Kind == EKind::Struct
        || Type->Kind == EKind::Enum;
    const bool bHasPath = Type->TypePath && *Type->TypePath;
    if (bNamed != bHasPath || bContainer != (Type->Element != nullptr) || bMap != (Type->Key != nullptr))
    {
        Error = TEXT("reflected property type has incompatible path, element or key");
        return false;
    }

    Resolved.Kind = Type->Kind;
    Resolved.bHashable = !bContainer;
    if (bNamed && !ResolveConstraint(*Type, ResolveType, Resolved, Error))
    {
        return false;
    }
    if (bRequireHash && !Resolved.bHashable)
    {
        Error = TEXT("map keys and set elements require a UE property with a value hash");
        return false;
    }
    if (!bContainer)
    {
        return true;
    }

    Ancestors.Add(Type);
    Resolved.Element = MakeUnique<FResolvedType>();
    bool bValid = ResolvePropertyType(Type->Element, ResolveType, Ancestors, *Resolved.Element,
        Error, Type->Kind == EKind::Set);
    if (bValid && bMap)
    {
        Resolved.Key = MakeUnique<FResolvedType>();
        bValid = ResolvePropertyType(Type->Key, ResolveType, Ancestors, *Resolved.Key, Error, true);
    }
    Ancestors.Pop(EAllowShrinking::No);
    return bValid;
}

bool CanInstance(const FResolvedType& Type)
{
    const FResolvedType* Value = &Type;
    while (Value->Element)
    {
        Value = Value->Element.Get();
    }
    return Value->Kind == EKind::Object;
}

bool ResolveProperty(const FReflectedPropertyDescriptor& Descriptor, FResolveType ResolveType,
    FResolvedType& Resolved, FString& Error)
{
    Error.Reset();
    if (Descriptor.Name == nullptr || *Descriptor.Name == '\0')
    {
        Error = TEXT("missing reflected property name");
        return false;
    }
    TArray<const FReflectedPropertyType*, TInlineAllocator<MaxTypeDepth>> Ancestors;
    if (!ValidateFlags(Descriptor, Error)
        || !ResolvePropertyType(Descriptor.Type, ResolveType, Ancestors, Resolved, Error))
    {
        Error = FString::Printf(TEXT("property %s: %s"), UTF8_TO_TCHAR(Descriptor.Name), *Error);
        return false;
    }
    if ((Descriptor.Flags & Flag(EFlag::Instanced)) && !CanInstance(Resolved))
    {
        Error = FString::Printf(TEXT("property %s: Instanced requires a strong object value"),
            UTF8_TO_TCHAR(Descriptor.Name));
        return false;
    }
    return true;
}

EPropertyFlags MakeEngineFlags(uint32 Flags)
{
    struct FFlagMapping
    {
        EFlag Descriptor;
        EPropertyFlags Engine;
    };
    constexpr FFlagMapping Mapping[] = {
        {EFlag::Editable, CPF_Edit},
        {EFlag::BlueprintReadOnly, CPF_BlueprintVisible | CPF_BlueprintReadOnly},
        {EFlag::BlueprintVisible, CPF_BlueprintVisible},
        {EFlag::Transient, CPF_Transient},
        {EFlag::SaveGame, CPF_SaveGame},
        {EFlag::Parameter, CPF_Parm},
        {EFlag::Out, CPF_OutParm},
        {EFlag::Reference, CPF_ReferenceParm | CPF_OutParm},
        {EFlag::Const, CPF_ConstParm},
        {EFlag::Return, CPF_ReturnParm | CPF_OutParm},
    };
    EPropertyFlags Result = CPF_None;
    for (const FFlagMapping& Entry : Mapping)
    {
        if (Flags & Flag(Entry.Descriptor))
        {
            Result |= Entry.Engine;
        }
    }
    return Result;
}
FProperty* MakeProperty(FFieldVariant Owner, FName Name, const FResolvedType& Type, bool bInstanced);

FProperty* MakeContainer(FFieldVariant Owner, FName Name, const FResolvedType& Type, bool bInstanced)
{
    if (Type.Kind == EKind::Array)
    {
        FArrayProperty* Array = new FArrayProperty(Owner, Name);
        FProperty* Element = MakeProperty(Array, Name, *Type.Element, bInstanced);
        Array->AddCppProperty(Element);
        if (Element->ContainsInstancedObjectProperty())
        {
            Array->SetPropertyFlags(CPF_ContainsInstancedReference);
        }
        return Array;
    }
    if (Type.Kind == EKind::Set)
    {
        FSetProperty* Set = new FSetProperty(Owner, Name);
        FProperty* Element = MakeProperty(Set, Name, *Type.Element, bInstanced);
        Set->AddCppProperty(Element);
        if (Element->ContainsInstancedObjectProperty())
        {
            Set->SetPropertyFlags(CPF_ContainsInstancedReference);
        }
        return Set;
    }

    FMapProperty* Map = new FMapProperty(Owner, Name);
    FProperty* Key = MakeProperty(Map, FName(*(Name.ToString() + TEXT("_Key"))), *Type.Key, false);
    FProperty* Value = MakeProperty(Map, Name, *Type.Element, bInstanced);
    Map->AddCppProperty(Key);
    Map->AddCppProperty(Value);
    if (Key->ContainsInstancedObjectProperty() || Value->ContainsInstancedObjectProperty())
    {
        Map->SetPropertyFlags(CPF_ContainsInstancedReference);
    }
    return Map;
}

FProperty* MakeProperty(FFieldVariant Owner, FName Name, const FResolvedType& Type, bool bInstanced)
{
    FProperty* Property = nullptr;
    switch (Type.Kind)
    {
    case EKind::Bool:
    {
        FBoolProperty* Bool = new FBoolProperty(Owner, Name);
        Bool->SetBoolSize(sizeof(bool), true);
        Property = Bool;
        break;
    }
    case EKind::Int32:
        Property = new FIntProperty(Owner, Name);
        break;
    case EKind::Int64:
        Property = new FInt64Property(Owner, Name);
        break;
    case EKind::Float:
        Property = new FFloatProperty(Owner, Name);
        break;
    case EKind::Double:
        Property = new FDoubleProperty(Owner, Name);
        break;
    case EKind::String:
        Property = new FStrProperty(Owner, Name);
        break;
    case EKind::Name:
        Property = new FNameProperty(Owner, Name);
        break;
    case EKind::Interface:
    {
        FInterfaceProperty* Interface = new FInterfaceProperty(Owner, Name);
        Interface->SetInterfaceClass(CastChecked<UClass>(Type.TypeObject));
        Property = Interface;
        break;
    }
    case EKind::Object:
    {
        FObjectProperty* Object = new FObjectProperty(Owner, Name);
        Object->SetPropertyClass(CastChecked<UClass>(Type.TypeObject));
        Object->SetPropertyFlags(CPF_TObjectPtrWrapper);
        if (bInstanced)
        {
            Object->SetPropertyFlags(CPF_InstancedReference | CPF_ExportObject | CPF_PersistentInstance);
        }
        Property = Object;
        break;
    }
    case EKind::WeakObject:
    {
        FWeakObjectProperty* Weak = new FWeakObjectProperty(Owner, Name);
        Weak->SetPropertyClass(CastChecked<UClass>(Type.TypeObject));
        Property = Weak;
        break;
    }
    case EKind::SoftObject:
    {
        FSoftObjectProperty* Soft = new FSoftObjectProperty(Owner, Name);
        Soft->SetPropertyClass(CastChecked<UClass>(Type.TypeObject));
        Property = Soft;
        break;
    }
    case EKind::Class:
    {
        FClassProperty* Class = new FClassProperty(Owner, Name);
        Class->SetPropertyClass(UClass::StaticClass());
        Class->SetMetaClass(CastChecked<UClass>(Type.TypeObject));
        Class->SetPropertyFlags(CPF_UObjectWrapper);
        Property = Class;
        break;
    }
    case EKind::SoftClass:
    {
        FSoftClassProperty* Class = new FSoftClassProperty(Owner, Name);
        Class->SetPropertyClass(UClass::StaticClass());
        Class->SetMetaClass(CastChecked<UClass>(Type.TypeObject));
        Class->SetPropertyFlags(CPF_UObjectWrapper);
        Property = Class;
        break;
    }
    case EKind::Struct:
    {
        FStructProperty* Struct = new FStructProperty(Owner, Name);
        Struct->Struct = CastChecked<UScriptStruct>(Type.TypeObject);
        if (Struct->Struct->StructFlags & STRUCT_HasInstancedReference)
        {
            Struct->SetPropertyFlags(CPF_ContainsInstancedReference);
        }
        Property = Struct;
        break;
    }
    case EKind::Enum:
    {
        FEnumProperty* Enum = new FEnumProperty(Owner, Name);
        Enum->SetEnum(CastChecked<UEnum>(Type.TypeObject));
        Enum->AddCppProperty(new FByteProperty(Enum, TEXT("UnderlyingType")));
        Property = Enum;
        break;
    }
    case EKind::Array:
    case EKind::Set:
    case EKind::Map:
        Property = MakeContainer(Owner, Name, Type, bInstanced);
        break;
    }

    check(Property);
    if (Type.bHashable)
    {
        Property->SetPropertyFlags(CPF_HasGetValueTypeHash);
    }
    return Property;
}
}

bool ValidateProperty(const UECling::ScriptCache::FReflectedPropertyDescriptor& Descriptor,
    FResolveType ResolveType, FString& Error)
{
    FResolvedType Resolved{};
    return ResolveProperty(Descriptor, ResolveType, Resolved, Error);
}

FProperty* CreateProperty(FFieldVariant Owner, FName Name,
    const UECling::ScriptCache::FReflectedPropertyDescriptor& Descriptor,
    FResolveType ResolveType, FString& Error)
{
    FResolvedType Resolved{};
    if (!ResolveProperty(Descriptor, ResolveType, Resolved, Error))
    {
        return nullptr;
    }
    if (!Owner.IsValid() || Name.IsNone())
    {
        Error = TEXT("a reflected property requires a valid owner and UE name");
        return nullptr;
    }

    // Resolve the entire tree before allocating the first engine property.
    // From this point only engine allocation remains, which is nonrecoverable.
    FProperty* Property = MakeProperty(Owner, Name, Resolved, (Descriptor.Flags & Flag(EFlag::Instanced)) != 0);
    Property->SetPropertyFlags(MakeEngineFlags(Descriptor.Flags));
    return Property;
}
}
