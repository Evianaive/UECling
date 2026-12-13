#include "ClingScriptReflectionRegistration.h"

#include "Containers/Map.h"
#include "Containers/StringConv.h"
#include "Misc/PackageName.h"
#include "Misc/CString.h"

namespace ClingScriptReflection
{
namespace
{
using namespace UECling::ScriptCache;

constexpr TCHAR ScriptClassPrefix[] = TEXT("/Script/UEClingCachedScripts.");
constexpr uint32 ClassFlags = static_cast<uint32>(EReflectedClassFlags::BlueprintType)
    | static_cast<uint32>(EReflectedClassFlags::Blueprintable)
    | static_cast<uint32>(EReflectedClassFlags::Abstract)
    | static_cast<uint32>(EReflectedClassFlags::Interface);

bool IsIdentifier(const FString& Name)
{
    const auto IsLetter = [](TCHAR Character)
    {
        return (Character >= 'a' && Character <= 'z') || (Character >= 'A' && Character <= 'Z');
    };
    if (Name.IsEmpty() || Name.Len() >= NAME_SIZE || !(IsLetter(Name[0]) || Name[0] == '_'))
    {
        return false;
    }
    for (TCHAR Character : Name)
    {
        if (!IsLetter(Character) && !(Character >= '0' && Character <= '9') && Character != '_')
        {
            return false;
        }
    }
    return true;
}

template <typename T>
bool IsValidTable(uint32 Count, const T* Values)
{
    return Count <= MAX_uint16 && (Count == 0 || Values != nullptr);
}

bool ValidateShape(const FReflectedTypeDescriptor& Descriptor)
{
    if (!(Descriptor.Parent && *Descriptor.Parent && !(Descriptor.Flags & ~ClassFlags)
        && IsValidTable(Descriptor.PropertyCount, Descriptor.Properties)
        && IsValidTable(Descriptor.FunctionCount, Descriptor.Functions)
        && IsValidTable(Descriptor.ComponentCount, Descriptor.Components)
        && IsValidTable(Descriptor.InterfaceCount, Descriptor.Interfaces)
        && IsValidTable(Descriptor.MetadataCount, Descriptor.Metadata)))
    {
        return false;
    }
    for (uint32 Index = 0; Index < Descriptor.FunctionCount; ++Index)
    {
        const FReflectedFunctionDescriptor& Function = Descriptor.Functions[Index];
        if (Function.ParameterCount > MAX_uint8 || !IsValidTable(Function.ParameterCount, Function.Parameters))
        {
            return false;
        }
    }
    return true;
}

bool EqualText(const char* A, const char* B)
{
    return A && B ? FCStringAnsi::Strcmp(A, B) == 0 : A == B;
}

template <typename T, typename F>
bool EqualTable(uint32 CountA, const T* A, uint32 CountB, const T* B, F Equal)
{
    if (CountA != CountB || (CountA && (!A || !B)))
    {
        return false;
    }
    for (uint32 Index = 0; Index < CountA; ++Index)
    {
        if (!Equal(A[Index], B[Index]))
        {
            return false;
        }
    }
    return true;
}

bool EqualType(const FReflectedPropertyType* A, const FReflectedPropertyType* B)
{
    // The installed tree is finite and each recursive step walks that tree,
    // so a malformed candidate cannot recurse past the validated depth.
    if (!A || !B)
    {
        return A == B;
    }
    return A->Kind == B->Kind && EqualText(A->TypePath, B->TypePath)
        && EqualType(A->Element, B->Element) && EqualType(A->Key, B->Key);
}

bool EqualProperty(const FReflectedPropertyDescriptor& A, const FReflectedPropertyDescriptor& B)
{
    return A.Flags == B.Flags && EqualText(A.Name, B.Name)
        && EqualText(A.DefaultValue, B.DefaultValue) && EqualType(A.Type, B.Type);
}

bool EqualFunction(const FReflectedFunctionDescriptor& A, const FReflectedFunctionDescriptor& B)
{
    return A.Flags == B.Flags && EqualText(A.Name, B.Name)
        && EqualTable(A.ParameterCount, A.Parameters, B.ParameterCount, B.Parameters, EqualProperty);
}

bool EqualComponent(const FReflectedComponentDescriptor& A, const FReflectedComponentDescriptor& B)
{
    return A.Flags == B.Flags && EqualText(A.Name, B.Name) && EqualText(A.ClassPath, B.ClassPath)
        && EqualText(A.AttachParent, B.AttachParent) && EqualText(A.PropertyName, B.PropertyName)
        && A.RelativeX == B.RelativeX && A.RelativeY == B.RelativeY && A.RelativeZ == B.RelativeZ;
}

void CollectLocalClass(const char* Text, const TMap<FName, int32>& Indices, TSet<int32>& Dependencies)
{
    if (!Text)
    {
        return;
    }
    FString Path(UTF8_TO_TCHAR(Text));
    if (Path.StartsWith(TEXT("/")) && !Path.RemoveFromStart(ScriptClassPrefix, ESearchCase::IgnoreCase))
    {
        return;
    }
    if (IsIdentifier(Path))
    {
        if (const int32* Index = Indices.Find(FName(*Path)))
        {
            Dependencies.Add(*Index);
        }
    }
}

void CollectPropertyClasses(const FReflectedPropertyType* Root, const TMap<FName, int32>& Indices,
    TSet<const FReflectedPropertyType*>& Visited, TSet<int32>& Dependencies)
{
    TArray<const FReflectedPropertyType*, TInlineAllocator<16>> Pending;
    if (Root)
    {
        Pending.Add(Root);
    }
    while (!Pending.IsEmpty())
    {
        const FReflectedPropertyType* Type = Pending.Pop(EAllowShrinking::No);
        if (Visited.Contains(Type))
        {
            continue;
        }
        Visited.Add(Type);
        CollectLocalClass(Type->TypePath, Indices, Dependencies);
        if (Type->Element)
        {
            Pending.Add(Type->Element);
        }
        if (Type->Key)
        {
            Pending.Add(Type->Key);
        }
    }
}
}

bool PlanClassRegistration(TConstArrayView<const FReflectedTypeDescriptor*> Descriptors,
    FClassRegistrationPlan& OutPlan, FString& Error)
{
    FClassRegistrationPlan Plan;
    Plan.Classes.Reserve(Descriptors.Num());
    Plan.LinkOrder.Reserve(Descriptors.Num());
    TMap<FName, int32> ClassIndices;
    ClassIndices.Reserve(Descriptors.Num());
    for (int32 Index = 0; Index < Descriptors.Num(); ++Index)
    {
        const FReflectedTypeDescriptor* Descriptor = Descriptors[Index];
        const FString Name = Descriptor && Descriptor->Name ? UTF8_TO_TCHAR(Descriptor->Name) : TEXT("");
        if (!Descriptor || !IsIdentifier(Name) || !ValidateShape(*Descriptor))
        {
            Error = FString::Printf(TEXT("invalid_reflected_class index=%d name=%s"), Index, *Name);
            return false;
        }
        const FName ClassName(*Name);
        if (ClassName.IsNone() || ClassIndices.Contains(ClassName))
        {
            Error = FString::Printf(TEXT("duplicate_or_reserved_reflected_class name=%s"), *Name);
            return false;
        }
        ClassIndices.Add(ClassName, Index);
        Plan.Classes.Add({Descriptor, ClassName, INDEX_NONE, {}});
    }

    for (FClassDeclaration& Class : Plan.Classes)
    {
        FString Parent(UTF8_TO_TCHAR(Class.Descriptor->Parent));
        const bool bScriptPath = Parent.RemoveFromStart(ScriptClassPrefix, ESearchCase::IgnoreCase);
        if (bScriptPath || !Parent.StartsWith(TEXT("/")))
        {
            const int32* Index = IsIdentifier(Parent) ? ClassIndices.Find(FName(*Parent)) : nullptr;
            if (!Index)
            {
                Error = FString::Printf(TEXT("unknown_script_parent class=%s parent=%s"), *Class.Name.ToString(), *Parent);
                return false;
            }
            Class.ParentIndex = *Index;
        }
        else
        {
            if (!FPackageName::IsValidObjectPath(Parent))
            {
                Error = FString::Printf(TEXT("invalid_parent_path class=%s parent=%s"), *Class.Name.ToString(), *Parent);
                return false;
            }
            Class.ExternalParentPath = MoveTemp(Parent);
        }
    }

    // Reflected field constraints need only an allocated shell. Superclasses
    // and implemented interfaces must both be linked before their consumers.
    TArray<TArray<int32>> Dependents;
    Dependents.SetNum(Plan.Classes.Num());
    TArray<int32> Remaining;
    Remaining.SetNum(Plan.Classes.Num());
    for (int32 Index = 0; Index < Plan.Classes.Num(); ++Index)
    {
        const FClassDeclaration& Class = Plan.Classes[Index];
        TSet<int32> Dependencies;
        if (Class.ParentIndex != INDEX_NONE)
        {
            Dependencies.Add(Class.ParentIndex);
        }
        for (uint32 Interface = 0; Interface < Class.Descriptor->InterfaceCount; ++Interface)
        {
            CollectLocalClass(Class.Descriptor->Interfaces[Interface], ClassIndices, Dependencies);
        }
        Remaining[Index] = Dependencies.Num();
        if (Dependencies.IsEmpty())
        {
            Plan.LinkOrder.Add(Index);
        }
        for (int32 Dependency : Dependencies)
        {
            Dependents[Dependency].Add(Index);
        }
    }
    for (int32 Cursor = 0; Cursor < Plan.LinkOrder.Num(); ++Cursor)
    {
        for (int32 Index : Dependents[Plan.LinkOrder[Cursor]])
        {
            if (--Remaining[Index] == 0)
            {
                Plan.LinkOrder.Add(Index);
            }
        }
    }
    if (Plan.LinkOrder.Num() != Plan.Classes.Num())
    {
        for (int32 Index = 0; Index < Remaining.Num(); ++Index)
        {
            if (Remaining[Index] != 0)
            {
                Error = FString::Printf(TEXT("script_inheritance_cycle class=%s"), *Plan.Classes[Index].Name.ToString());
                break;
            }
        }
        return false;
    }
    OutPlan = MoveTemp(Plan);
    return true;
}

bool HasSameClassLayout(const FReflectedTypeDescriptor& Current, const FReflectedTypeDescriptor& Candidate)
{
    return Current.Flags == Candidate.Flags && EqualText(Current.Name, Candidate.Name)
        && EqualText(Current.Parent, Candidate.Parent)
        && EqualTable(Current.PropertyCount, Current.Properties, Candidate.PropertyCount, Candidate.Properties, EqualProperty)
        && EqualTable(Current.FunctionCount, Current.Functions, Candidate.FunctionCount, Candidate.Functions, EqualFunction)
        && EqualTable(Current.ComponentCount, Current.Components, Candidate.ComponentCount, Candidate.Components, EqualComponent)
        && EqualTable(Current.InterfaceCount, Current.Interfaces, Candidate.InterfaceCount, Candidate.Interfaces, EqualText)
        && EqualTable(Current.MetadataCount, Current.Metadata, Candidate.MetadataCount, Candidate.Metadata,
            [](const FReflectedMetadata& A, const FReflectedMetadata& B)
            {
                return EqualText(A.Key, B.Key) && EqualText(A.Value, B.Value);
            });
}

void ExpandClassReplacementSet(const FClassRegistrationPlan& Plan, TSet<FName>& Replaced)
{
    TMap<FName, int32> Indices;
    TArray<TArray<int32>> Dependents;
    Dependents.SetNum(Plan.Classes.Num());
    TArray<int32> Queue;
    for (int32 Index = 0; Index < Plan.Classes.Num(); ++Index)
    {
        FName Name = Plan.Classes[Index].Name;
        Indices.Add(Name, Index);
        if (Replaced.Contains(Name))
        {
            Queue.Add(Index);
        }
    }
    for (int32 Index = 0; Index < Plan.Classes.Num(); ++Index)
    {
        const FClassDeclaration& Class = Plan.Classes[Index];
        const FReflectedTypeDescriptor& Definition = *Class.Descriptor;
        TSet<int32> Dependencies;
        TSet<const FReflectedPropertyType*> Visited;
        if (Class.ParentIndex != INDEX_NONE)
        {
            Dependencies.Add(Class.ParentIndex);
        }
        for (uint32 Field = 0; Field < Definition.PropertyCount; ++Field)
        {
            CollectPropertyClasses(Definition.Properties[Field].Type, Indices, Visited, Dependencies);
        }
        for (uint32 Method = 0; Method < Definition.FunctionCount; ++Method)
        {
            const FReflectedFunctionDescriptor& Function = Definition.Functions[Method];
            for (uint32 Parameter = 0; Function.Parameters && Parameter < Function.ParameterCount; ++Parameter)
            {
                CollectPropertyClasses(Function.Parameters[Parameter].Type, Indices, Visited, Dependencies);
            }
        }
        for (uint32 Component = 0; Component < Definition.ComponentCount; ++Component)
        {
            CollectLocalClass(Definition.Components[Component].ClassPath, Indices, Dependencies);
        }
        for (uint32 Interface = 0; Interface < Definition.InterfaceCount; ++Interface)
        {
            CollectLocalClass(Definition.Interfaces[Interface], Indices, Dependencies);
        }
        for (int32 Dependency : Dependencies)
        {
            Dependents[Dependency].Add(Index);
        }
    }
    for (int32 Cursor = 0; Cursor < Queue.Num(); ++Cursor)
    {
        for (int32 Index : Dependents[Queue[Cursor]])
        {
            FName Name = Plan.Classes[Index].Name;
            if (!Replaced.Contains(Name))
            {
                Replaced.Add(Name);
                Queue.Add(Index);
            }
        }
    }
}
}
