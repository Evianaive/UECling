#include "ClingScriptReflectionComponents.h"

#include "Components/SceneComponent.h"
#include "Containers/Map.h"
#include "Containers/StringConv.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "Engine/SCS_Node.h"
#include "Engine/SimpleConstructionScript.h"
#include "GameFramework/Actor.h"
#include "UObject/Class.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

namespace ClingScriptReflection
{
namespace
{
FName ComponentName(const char* Name)
{
    if (!Name || !*Name)
    {
        return NAME_None;
    }
    const FString Value(UTF8_TO_TCHAR(Name));
    if (Value.Len() >= NAME_SIZE)
    {
        return NAME_None;
    }
    for (TCHAR Character : Value)
    {
        if (!FChar::IsAlnum(Character) && Character != '_')
        {
            return NAME_None;
        }
    }
    return FName(*Value);
}

bool HasParentSubobject(const UClass& Owner, FName Name)
{
    for (UClass* Base = Owner.GetSuperClass(); Base; Base = Base->GetSuperClass())
    {
        if (UObject* Default = Base->GetDefaultObject(false))
        {
            if (Default->GetDefaultSubobjectByName(Name))
            {
                return true;
            }
        }
        if (const UBlueprintGeneratedClass* Blueprint = Cast<UBlueprintGeneratedClass>(Base))
        {
            if (const USimpleConstructionScript* Script = Blueprint->SimpleConstructionScript)
            {
                for (const USCS_Node* Node : Script->GetAllNodes())
                {
                    if (Node && Node->GetVariableName() == Name)
                    {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}
}

bool PlanDefaultComponents(UClass& Owner, const UECling::ScriptCache::FReflectedTypeDescriptor& Definition,
    TConstArrayView<FDefaultComponent> Inherited, FResolveType ResolveType,
    TArray<FDefaultComponent>& OutComponents, FString& Error)
{
    TArray<FDefaultComponent> Planned(Inherited);
    if (!Definition.ComponentCount)
    {
        OutComponents = MoveTemp(Planned);
        return true;
    }
    if (!Owner.IsChildOf(AActor::StaticClass()))
    {
        Error = TEXT("default_components_require_actor");
        return false;
    }

    TMap<FName, UClass*> ComponentClasses;
    TSet<const FObjectProperty*> BoundProperties;
    bool bHasRoot = false;
    for (const FDefaultComponent& Component : Planned)
    {
        ComponentClasses.Add(Component.Name, Component.Class);
        if (Component.Property)
        {
            BoundProperties.Add(Component.Property);
        }
        bHasRoot |= Component.bRoot;
    }
    constexpr uint32 RootFlag = static_cast<uint32>(UECling::ScriptCache::EReflectedComponentFlags::Root);
    for (uint32 Index = 0; Index < Definition.ComponentCount; ++Index)
    {
        const auto& Descriptor = Definition.Components[Index];
        const FName Name = ComponentName(Descriptor.Name);
        const FName Attach = ComponentName(Descriptor.AttachParent);
        const FName PropertyName = ComponentName(Descriptor.PropertyName);
        const FVector Location(Descriptor.RelativeX, Descriptor.RelativeY, Descriptor.RelativeZ);
        const bool bRoot = (Descriptor.Flags & RootFlag) != 0;
        UClass* ComponentClass = Descriptor.ClassPath ? Cast<UClass>(ResolveType(UTF8_TO_TCHAR(Descriptor.ClassPath))) : nullptr;
        if (Name.IsNone() || ComponentClasses.Contains(Name) || HasParentSubobject(Owner, Name) || (Descriptor.Flags & ~RootFlag)
            || !ComponentClass || !ComponentClass->IsChildOf(UActorComponent::StaticClass())
            || ComponentClass->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists)
            || (ComponentClass->ClassWithin && !Owner.IsChildOf(ComponentClass->ClassWithin))
            || Location.ContainsNaN())
        {
            Error = FString::Printf(TEXT("invalid_default_component index=%u name=%s"), Index, *Name.ToString());
            return false;
        }
        if ((Descriptor.AttachParent && Attach.IsNone()) || (Descriptor.PropertyName && PropertyName.IsNone()))
        {
            Error = FString::Printf(TEXT("invalid_component_reference name=%s"), *Name.ToString());
            return false;
        }

        if ((bRoot || !Attach.IsNone() || !Location.IsZero()) && !ComponentClass->IsChildOf(USceneComponent::StaticClass()))
        {
            Error = FString::Printf(TEXT("scene_component_required name=%s"), *Name.ToString());
            return false;
        }
        if (bRoot && (bHasRoot || !Attach.IsNone()))
        {
            Error = FString::Printf(TEXT("multiple_or_attached_component_root name=%s"), *Name.ToString());
            return false;
        }
        if (!Attach.IsNone())
        {
            UClass* AttachClass = ComponentClasses.FindRef(Attach);
            if (!AttachClass)
            {
                // A native parent can expose a named default subobject outside
                // the script component declarations.
                for (UClass* Base = Owner.GetSuperClass(); Base && !AttachClass; Base = Base->GetSuperClass())
                {
                    if (Base->HasAnyClassFlags(CLASS_Native))
                    {
                        if (UObject* Default = Base->GetDefaultObject(false))
                        {
                            if (UObject* Subobject = Default->GetDefaultSubobjectByName(Attach))
                            {
                                AttachClass = Subobject->GetClass();
                            }
                        }
                    }
                }
            }
            if (!AttachClass || !AttachClass->IsChildOf(USceneComponent::StaticClass()))
            {
                Error = FString::Printf(TEXT("unknown_scene_attachment name=%s parent=%s"),
                    *Name.ToString(), *Attach.ToString());
                return false;
            }
        }

        FObjectProperty* Property = PropertyName.IsNone() ? nullptr : FindFProperty<FObjectProperty>(&Owner, PropertyName);
        if (!PropertyName.IsNone() && (!Property || !ComponentClass->IsChildOf(Property->PropertyClass)
            || BoundProperties.Contains(Property)))
        {
            Error = FString::Printf(TEXT("invalid_component_property name=%s property=%s"),
                *Name.ToString(), *PropertyName.ToString());
            return false;
        }
        if (Property)
        {
            for (uint32 Field = 0; Field < Definition.PropertyCount; ++Field)
            {
                const auto& Declaration = Definition.Properties[Field];
                if (Declaration.DefaultValue && ComponentName(Declaration.Name) == PropertyName)
                {
                    Error = FString::Printf(TEXT("component_property_has_text_default name=%s"), *PropertyName.ToString());
                    return false;
                }
            }
            BoundProperties.Add(Property);
        }
        ComponentClasses.Add(Name, ComponentClass);
        bHasRoot |= bRoot;
        Planned.Add({Name, Attach, ComponentClass, Property, Location, bRoot});
    }
    OutComponents = MoveTemp(Planned);
    return true;
}

void ConstructDefaultComponents(const FObjectInitializer& Initializer, TConstArrayView<FDefaultComponent> Components)
{
    AActor* Actor = CastChecked<AActor>(Initializer.GetObj());
    TArray<TPair<FObjectProperty*, UObject*>, TInlineAllocator<8>> PropertyValues;
    TArray<TPair<USceneComponent*, FName>, TInlineAllocator<8>> Attachments;
    USceneComponent* ScriptRoot = nullptr;
    for (const FDefaultComponent& Component : Components)
    {
        UObject* Object = Initializer.CreateDefaultSubobject(
            Actor, Component.Name, Component.Class, Component.Class, true, false);
        if (!Object)
        {
            continue;
        }
        if (Component.Property)
        {
            PropertyValues.Emplace(Component.Property, Object);
        }
        if (USceneComponent* Scene = Cast<USceneComponent>(Object))
        {
            if (Component.bRoot)
            {
                ScriptRoot = Scene;
                Actor->SetRootComponent(Scene);
            }
            else if (!Component.AttachParent.IsNone())
            {
                Attachments.Emplace(Scene, Component.AttachParent);
                if (USceneComponent* Attach = Cast<USceneComponent>(Actor->GetDefaultSubobjectByName(Component.AttachParent)))
                {
                    Scene->SetupAttachment(Attach);
                }
            }
            Scene->SetRelativeLocation(Component.RelativeLocation);
        }
    }
    if (ScriptRoot || !PropertyValues.IsEmpty() || !Attachments.IsEmpty())
    {
        FObjectInitializer::Get().AddPropertyPostInitCallback(
            [Actor, ScriptRoot, Values = MoveTemp(PropertyValues), Links = MoveTemp(Attachments)]
        {
            // Generated script classes can receive the archetype's direct
            // component pointers after construction. Repair those links while
            // preserving an instance-owned root or attachment from the archetype.
            USceneComponent* Root = Actor->GetRootComponent();
            if (ScriptRoot && (!Root || Root->GetOwner() != Actor))
            {
                USceneComponent* InstanceRoot = Root
                    ? Cast<USceneComponent>(Actor->GetDefaultSubobjectByName(Root->GetFName())) : nullptr;
                Actor->SetRootComponent(InstanceRoot ? InstanceRoot : ScriptRoot);
            }
            for (const TPair<USceneComponent*, FName>& Link : Links)
            {
                USceneComponent* Parent = Link.Key->GetAttachParent();
                if (!Parent || Parent->GetOwner() != Actor)
                {
                    USceneComponent* InstanceParent = Parent
                        ? Cast<USceneComponent>(Actor->GetDefaultSubobjectByName(Parent->GetFName())) : nullptr;
                    if (!InstanceParent)
                    {
                        InstanceParent = Cast<USceneComponent>(Actor->GetDefaultSubobjectByName(Link.Value));
                    }
                    if (InstanceParent)
                    {
                        Link.Key->SetupAttachment(InstanceParent, Link.Key->GetAttachSocketName());
                    }
                }
            }
            for (const TPair<FObjectProperty*, UObject*>& Entry : Values)
            {
                Entry.Key->SetObjectPropertyValue_InContainer(Actor, Entry.Value);
            }
        });
    }
}
}
