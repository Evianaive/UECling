#include "ClingScriptReflectionClass.h"

#include "ClingScriptReflectionFunction.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Misc/PackageName.h"
#include "Misc/StringOutputDevice.h"
#include "UObject/Interface.h"
#include "UObject/UnrealType.h"

namespace ClingScriptReflection
{
namespace
{
using namespace UECling::ScriptCache;

constexpr uint32 ClassFlag(EReflectedClassFlags Flag)
{
    return static_cast<uint32>(Flag);
}

constexpr uint32 SupportedClassFlags = ClassFlag(EReflectedClassFlags::BlueprintType)
    | ClassFlag(EReflectedClassFlags::Blueprintable) | ClassFlag(EReflectedClassFlags::Abstract)
    | ClassFlag(EReflectedClassFlags::Interface);

bool ReadIdentifier(const char* Text, FName& OutName)
{
    if (!Text || !*Text)
    {
        return false;
    }
    const FString Name(UTF8_TO_TCHAR(Text));
    const auto IsLetter = [](TCHAR Character)
    {
        return (Character >= 'A' && Character <= 'Z') || (Character >= 'a' && Character <= 'z');
    };
    if (Name.IsEmpty() || Name.Len() >= NAME_SIZE || !(IsLetter(Name[0]) || Name[0] == '_'))
    {
        return false;
    }
    for (TCHAR Character : Name)
    {
        if (!IsLetter(Character) && Character != '_' && !(Character >= '0' && Character <= '9'))
        {
            return false;
        }
    }
    OutName = FName(*Name);
    return !OutName.IsNone();
}

template <typename T>
bool IsTableValid(uint32 Count, const T* Values)
{
    return Count <= MAX_uint16 && (Count == 0 || Values);
}

bool IsReservedMetadata(FName Key)
{
    static const FName ReservedKeys[] = {
        TEXT("IsBlueprintBase"), TEXT("IsBlueprintInterface"), TEXT("BlueprintType"),
        TEXT("NotBlueprintType"), TEXT("Blueprintable"), TEXT("NotBlueprintable"),
        TEXT("BlueprintInternalUseOnly"), TEXT("BlueprintInternalUseOnlyHierarchical"),
        TEXT("BlueprintSpawnableComponent"), TEXT("CannotImplementInterfaceInBlueprint"),
        TEXT("ProhibitedInterfaces"), TEXT("BlueprintThreadSafe"),
        TEXT("DontUseGenericSpawnObject")
    };
    for (FName Reserved : ReservedKeys)
    {
        if (Key == Reserved)
        {
            return true;
        }
    }
    return false;
}

bool AllowsBlueprintImplementation(const UClass& Interface)
{
#if WITH_METADATA
    if (Interface.HasMetaData(TEXT("CannotImplementInterfaceInBlueprint")))
    {
        return false;
    }
    static const FName IsBlueprintBase(TEXT("IsBlueprintBase"));
    if (Interface.HasMetaDataHierarchical(IsBlueprintBase))
    {
        return Interface.GetBoolMetaDataHierarchical(IsBlueprintBase);
    }
#endif
    if (Cast<UBlueprintGeneratedClass>(&Interface))
    {
        return true;
    }
    for (TFieldIterator<UFunction> Function(&Interface); Function; ++Function)
    {
        if (Function->HasAnyFunctionFlags(FUNC_BlueprintEvent))
        {
            return true;
        }
    }
    return false;
}

bool ParentProhibitsInterface(const UClass& Parent, const UClass& Interface)
{
#if WITH_METADATA
    static const FName ProhibitedInterfaces(TEXT("ProhibitedInterfaces"));
    if (const UStruct* Owner = Parent.HasMetaDataHierarchical(ProhibitedInterfaces))
    {
        TArray<FString> Names;
        Owner->GetMetaData(ProhibitedInterfaces).ParseIntoArray(Names, TEXT(","), true);
        for (FString& Name : Names)
        {
            Name.TrimStartAndEndInline();
            if (Name == Interface.GetName())
            {
                return true;
            }
        }
    }
#endif
    return false;
}

bool ValidateInterfaceTable(UClass& Parent, const FReflectedTypeDescriptor& Definition,
    FResolveType ResolveType, TArray<UClass*>& Interfaces, FString& Error)
{
    for (uint32 Index = 0; Index < Definition.InterfaceCount; ++Index)
    {
        const char* PathText = Definition.Interfaces[Index];
        const FString Path = PathText ? FString(UTF8_TO_TCHAR(PathText)) : FString();
        FName LocalName;
        UClass* Interface = (FPackageName::IsValidObjectPath(Path) || ReadIdentifier(PathText, LocalName))
            ? Cast<UClass>(ResolveType(Path)) : nullptr;
        if (!Interface || Interface == UInterface::StaticClass() ||
            !Interface->HasAnyClassFlags(CLASS_Interface) || !Interface->IsChildOf<UInterface>() ||
            Interface->HasAnyClassFlags(CLASS_Deprecated | CLASS_NewerVersionExists) ||
            Parent.ImplementsInterface(Interface) || Interfaces.Contains(Interface) ||
            !AllowsBlueprintImplementation(*Interface) || ParentProhibitsInterface(Parent, *Interface))
        {
            Error = FString::Printf(TEXT("invalid_or_duplicate_script_interface class=%s path=%s"),
                UTF8_TO_TCHAR(Definition.Name), *Path);
            return false;
        }
        Interfaces.Add(Interface);
    }
    return true;
}

bool ValidateMembers(UClass& Parent, const FReflectedTypeDescriptor& Definition,
    TArray<FName>& PropertyNames, FString& Error)
{
    TSet<FName> Members;
    for (uint32 Index = 0; Index < Definition.PropertyCount; ++Index)
    {
        const FReflectedPropertyDescriptor& Property = Definition.Properties[Index];
        FName Name;
        if (!ReadIdentifier(Property.Name, Name) || Members.Contains(Name) ||
            Parent.FindPropertyByName(Name) || Parent.FindFunctionByName(Name) ||
            (Property.Flags & static_cast<uint32>(EReflectedPropertyFlags::Parameter)))
        {
            Error = FString::Printf(TEXT("invalid_or_conflicting_script_property class=%s index=%u"),
                UTF8_TO_TCHAR(Definition.Name), Index);
            return false;
        }
        Members.Add(Name);
        PropertyNames.Add(Name);
    }
    for (uint32 Index = 0; Index < Definition.FunctionCount; ++Index)
    {
        const FReflectedFunctionDescriptor& Function = Definition.Functions[Index];
        FName Name;
        // An inherited function with this name may be a valid override. The
        // function factory verifies flags and linked parameter signatures.
        if (!ReadIdentifier(Function.Name, Name) || Members.Contains(Name) ||
            Parent.FindPropertyByName(Name))
        {
            Error = FString::Printf(TEXT("invalid_or_conflicting_script_function class=%s index=%u"),
                UTF8_TO_TCHAR(Definition.Name), Index);
            return false;
        }
        Members.Add(Name);
    }
    return true;
}

bool ValidateMetadata(const FReflectedTypeDescriptor& Definition, TArray<FName>& Keys, FString& Error)
{
    TSet<FName> Seen;
    for (uint32 Index = 0; Index < Definition.MetadataCount; ++Index)
    {
        const FReflectedMetadata& Entry = Definition.Metadata[Index];
        FName Key;
        if (!ReadIdentifier(Entry.Key, Key) || !Entry.Value || Seen.Contains(Key) || IsReservedMetadata(Key))
        {
            Error = FString::Printf(TEXT("invalid_or_reserved_script_class_metadata class=%s index=%u"),
                UTF8_TO_TCHAR(Definition.Name), Index);
            return false;
        }
        Seen.Add(Key);
        Keys.Add(Key);
    }
    return true;
}

bool HasSupportedParent(const UClass& Type, const UClass& Parent, bool bInterface)
{
    if (!Parent.ClassConstructor || Parent.HasAnyClassFlags(CLASS_NewerVersionExists)
        || Parent.HasAnyClassFlags(CLASS_Interface) != bInterface)
    {
        return false;
    }
    for (const UClass* Ancestor = &Parent; Ancestor; Ancestor = Ancestor->GetSuperClass())
    {
        if (Ancestor == &Type)
        {
            return false;
        }
        if (Ancestor->HasAnyClassFlags(CLASS_Native | CLASS_Intrinsic))
        {
            return true;
        }
        if (!Cast<UBlueprintGeneratedClass>(Ancestor))
        {
            return false;
        }
    }
    return false;
}
}

bool LinkClass(UBlueprintGeneratedClass& Type, UClass& Parent,
    const FReflectedTypeDescriptor& Definition, FNativeFuncPtr HostThunk, FResolveType ResolveType,
    FString& Error)
{
    Error.Reset();
    FName DeclaredName;
    const bool bInterface = (Definition.Flags & ClassFlag(EReflectedClassFlags::Interface)) != 0;
    if (!IsInGameThread() || !ReadIdentifier(Definition.Name, DeclaredName) ||
        Type.GetSuperClass() || Type.GetDefaultObject(false) || Type.Children || Type.ChildProperties ||
        !Type.Interfaces.IsEmpty() || !HasSupportedParent(Type, Parent, bInterface) ||
        (Definition.Flags & ~SupportedClassFlags) ||
        (bInterface && (Definition.PropertyCount || Definition.ComponentCount || Definition.InterfaceCount)) ||
        !IsTableValid(Definition.PropertyCount, Definition.Properties) ||
        !IsTableValid(Definition.FunctionCount, Definition.Functions) ||
        !IsTableValid(Definition.InterfaceCount, Definition.Interfaces) ||
        !IsTableValid(Definition.MetadataCount, Definition.Metadata) ||
        (Definition.FunctionCount != 0 && !HostThunk))
    {
        Error = FString::Printf(TEXT("invalid_reflected_class_shell class=%s parent=%s"),
            *Type.GetPathName(), *Parent.GetPathName());
        return false;
    }

    TArray<FName> PropertyNames;
    TArray<FName> MetadataKeys;
    TArray<UClass*> Interfaces;
    if (!ValidateMembers(Parent, Definition, PropertyNames, Error) ||
        !ValidateMetadata(Definition, MetadataKeys, Error) ||
        !ValidateInterfaceTable(Parent, Definition, ResolveType, Interfaces, Error))
    {
        return false;
    }

    Type.bCooked = true;
    Type.SetSuperStruct(&Parent);
    Type.ClassWithin = Parent.ClassWithin;
    Type.ClassConfigName = Parent.ClassConfigName;
    Type.ClassFlags |= (Parent.ClassFlags & CLASS_ScriptInherit) | CLASS_Constructed;
    if (bInterface)
    {
        Type.ClassFlags |= CLASS_Interface | CLASS_Abstract;
    }
    if (Definition.Flags & ClassFlag(EReflectedClassFlags::Abstract))
    {
        Type.ClassFlags |= CLASS_Abstract;
    }

#if WITH_METADATA
    Type.SetMetaData(TEXT("IsBlueprintBase"),
        (bInterface || (Definition.Flags & ClassFlag(EReflectedClassFlags::Blueprintable))) ? TEXT("true") : TEXT("false"));
    Type.SetMetaData(
        (bInterface || (Definition.Flags & ClassFlag(EReflectedClassFlags::BlueprintType))) ? TEXT("BlueprintType") : TEXT("NotBlueprintType"),
        TEXT("true"));
    for (int32 Index = 0; Index < MetadataKeys.Num(); ++Index)
    {
        Type.SetMetaData(MetadataKeys[Index], UTF8_TO_TCHAR(Definition.Metadata[Index].Value));
    }
#endif

    for (UClass* Interface : Interfaces)
    {
        Type.Interfaces.Emplace(Interface, 0, true);
    }

    // AddCppProperty prepends. Preserve the catalog order in ChildProperties.
    for (int32 Index = PropertyNames.Num() - 1; Index >= 0; --Index)
    {
        FProperty* Property = CreateProperty(&Type, PropertyNames[Index], Definition.Properties[Index], ResolveType, Error);
        if (!Property)
        {
            return false;
        }
        if (Property->ContainsInstancedObjectProperty())
        {
            Type.ClassFlags |= CLASS_HasInstancedReference;
        }
        Type.AddCppProperty(Property);
    }

    for (uint32 Index = Definition.FunctionCount; Index > 0; --Index)
    {
        if (!CreateFunction(&Type, Definition.Functions[Index - 1], HostThunk, ResolveType, Error))
        {
            return false;
        }
    }

    Type.Bind();
    Type.StaticLink(true);
    Type.AssembleReferenceTokenStream();
    return true;
}

bool ApplyClassDefaults(UBlueprintGeneratedClass& Type, const FReflectedTypeDescriptor& Definition, FString& Error)
{
    Error.Reset();
    UObject* DefaultObject = Type.GetDefaultObject(false);
    if (!IsInGameThread() || !DefaultObject || !IsTableValid(Definition.PropertyCount, Definition.Properties))
    {
        Error = FString::Printf(TEXT("missing_script_default_object class=%s"), *Type.GetPathName());
        return false;
    }

    for (uint32 Index = 0; Index < Definition.PropertyCount; ++Index)
    {
        const FReflectedPropertyDescriptor& Descriptor = Definition.Properties[Index];
        if (!Descriptor.DefaultValue)
        {
            continue;
        }

        FName Name;
        FProperty* Property = ReadIdentifier(Descriptor.Name, Name) ? Type.FindPropertyByName(Name) : nullptr;
        if (!Property || Property->GetOwnerStruct() != &Type)
        {
            Error = FString::Printf(TEXT("missing_script_default_property class=%s index=%u"),
                *Type.GetPathName(), Index);
            return false;
        }

        const FString Value(UTF8_TO_TCHAR(Descriptor.DefaultValue));
        FStringOutputDevice Diagnostics;
        const TCHAR* End = Property->ImportText_Direct(*Value,
            Property->ContainerPtrToValuePtr<void>(DefaultObject), DefaultObject, PPF_None, &Diagnostics);
        if (!End || !FString(End).TrimStartAndEnd().IsEmpty() || !Diagnostics.IsEmpty())
        {
            Error = FString::Printf(TEXT("invalid_script_property_default class=%s property=%s %s"),
                *Type.GetPathName(), *Name.ToString(), *Diagnostics);
            return false;
        }
    }
    Type.UpdateCustomPropertyListForPostConstruction();
    return true;
}
}
