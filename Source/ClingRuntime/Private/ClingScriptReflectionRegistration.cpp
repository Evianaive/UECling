#include "ClingScriptReflectionRegistration.h"

#include "Containers/Map.h"
#include "Containers/StringConv.h"
#include "Misc/PackageName.h"

namespace ClingScriptReflection
{
namespace
{
using namespace UECling::ScriptCache;

constexpr TCHAR ScriptClassPrefix[] = TEXT("/Script/UEClingCachedScripts.");
constexpr uint32 ClassFlags = static_cast<uint32>(EReflectedClassFlags::BlueprintType)
    | static_cast<uint32>(EReflectedClassFlags::Blueprintable)
    | static_cast<uint32>(EReflectedClassFlags::Abstract);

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
    return Descriptor.Parent && *Descriptor.Parent && !(Descriptor.Flags & ~ClassFlags)
        && IsValidTable(Descriptor.PropertyCount, Descriptor.Properties)
        && IsValidTable(Descriptor.FunctionCount, Descriptor.Functions)
        && IsValidTable(Descriptor.ComponentCount, Descriptor.Components)
        && IsValidTable(Descriptor.InterfaceCount, Descriptor.Interfaces)
        && IsValidTable(Descriptor.MetadataCount, Descriptor.Metadata);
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

    // Each declaration has one parent. Walk dependencies without recursion, so
    // even an unusually deep generated hierarchy does not consume stack space.
    enum class EVisit : uint8 { Unseen, Visiting, Linked };
    TArray<EVisit> Visited;
    Visited.Init(EVisit::Unseen, Plan.Classes.Num());
    TArray<int32> Chain;
    for (int32 Root = 0; Root < Plan.Classes.Num(); ++Root)
    {
        int32 Index = Root;
        while (Index != INDEX_NONE && Visited[Index] == EVisit::Unseen)
        {
            Visited[Index] = EVisit::Visiting;
            Chain.Add(Index);
            Index = Plan.Classes[Index].ParentIndex;
        }
        if (Index != INDEX_NONE && Visited[Index] == EVisit::Visiting)
        {
            Error = FString::Printf(TEXT("script_inheritance_cycle class=%s"), *Plan.Classes[Index].Name.ToString());
            return false;
        }
        for (int32 Cursor = Chain.Num() - 1; Cursor >= 0; --Cursor)
        {
            Visited[Chain[Cursor]] = EVisit::Linked;
            Plan.LinkOrder.Add(Chain[Cursor]);
        }
        Chain.Reset();
    }
    OutPlan = MoveTemp(Plan);
    return true;
}
}
