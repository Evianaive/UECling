#pragma once

#include "ClingScriptCacheAbi.h"

#include <array>
#include <cstddef>
#include <string_view>
#include <type_traits>

class AActor;

namespace UECling::ScriptCache
{
struct FActorCatalogDefaults
{
    inline static constexpr int32_t DefaultValue = 0;
    inline static constexpr std::array<FIntPropertyDescriptor, 0> Properties{};
};

namespace Detail
{
constexpr bool EqualName(std::string_view Left, std::string_view Right)
{
    if (Left.size() != Right.size())
    {
        return false;
    }
    const auto Lower = [](char Ch) { return Ch >= 'A' && Ch <= 'Z' ? Ch + ('a' - 'A') : Ch; };
    for (std::size_t Index = 0; Index < Left.size(); ++Index)
    {
        if (Lower(Left[Index]) != Lower(Right[Index]))
        {
            return false;
        }
    }
    return true;
}

constexpr bool IsIdentifier(const char* Text)
{
    if (!Text)
    {
        return false;
    }
    const std::string_view Name(Text);
    const auto IsLetter = [](char Ch)
    {
        return (Ch >= 'A' && Ch <= 'Z') || (Ch >= 'a' && Ch <= 'z') || Ch == '_';
    };
    if (Name.empty() || !IsLetter(Name.front()) || EqualName(Name, "None"))
    {
        return false;
    }
    for (char Ch : Name)
    {
        if (!IsLetter(Ch) && (Ch < '0' || Ch > '9'))
        {
            return false;
        }
    }
    return true;
}

constexpr bool IsMemberName(const char* Text)
{
    return IsIdentifier(Text) &&
        !EqualName(Text, "Class") && !EqualName(Text, "Outer") && !EqualName(Text, "Name") &&
        !EqualName(Text, "ScriptValue") && !EqualName(Text, "EvaluateScriptValue");
}

template<typename Actor>
constexpr bool ValidateActorMembers()
{
    if (Actor::Components.empty() || Actor::Components.size() > MaxSceneComponentCount)
    {
        return false;
    }
    for (std::size_t Index = 0; Index < Actor::Properties.size(); ++Index)
    {
        const char* Name = Actor::Properties[Index].Name;
        if (!IsMemberName(Name))
        {
            return false;
        }
        for (std::size_t Earlier = 0; Earlier < Index; ++Earlier)
        {
            if (EqualName(Name, Actor::Properties[Earlier].Name))
            {
                return false;
            }
        }
    }
    for (std::size_t Index = 0; Index < Actor::Components.size(); ++Index)
    {
        const auto& Component = Actor::Components[Index];
        const int32_t Parent = Component.AttachParentIndex;
        const bool ValidParent = Index == 0 ? Parent == -1 : Parent >= 0 && static_cast<std::size_t>(Parent) < Index;
        if (!IsMemberName(Component.Name) || !ValidParent)
        {
            return false;
        }
        for (std::size_t Earlier = 0; Earlier < Index; ++Earlier)
        {
            if (EqualName(Component.Name, Actor::Components[Earlier].Name))
            {
                return false;
            }
        }
        for (const auto& Property : Actor::Properties)
        {
            if (EqualName(Component.Name, Property.Name))
            {
                return false;
            }
        }
    }
    return true;
}

template<typename Actor>
constexpr FTypeDescriptorV3 MakeActorType()
{
    static_assert(ValidateActorMembers<Actor>(), "Invalid reflected member name or default component attachment");
    static_assert(std::is_same_v<decltype(&Actor::Evaluate), int32_t (*)(AActor*, int32_t)>,
        "Actor::Evaluate must be a static int32_t function taking AActor* and int32_t");

    return {
        {{Actor::Name, EParentKind::Actor, Actor::DefaultValue, nullptr},
            static_cast<uint32_t>(Actor::Properties.size()), Actor::Properties.data()},
        +[](void* Object, int32_t Value) { return Actor::Evaluate(static_cast<AActor*>(Object), Value); },
        static_cast<uint32_t>(Actor::Components.size()), Actor::Components.data()
    };
}

template<std::size_t Count>
constexpr bool ValidateTypeNames(const std::array<const char*, Count>& Names)
{
    for (std::size_t Index = 0; Index < Names.size(); ++Index)
    {
        if (!IsIdentifier(Names[Index]))
        {
            return false;
        }
        for (std::size_t Earlier = 0; Earlier < Index; ++Earlier)
        {
            if (EqualName(Names[Index], Names[Earlier]))
            {
                return false;
            }
        }
    }
    return true;
}
}

template<typename... Actors>
struct TActorCatalog
{
    static_assert(sizeof...(Actors) != 0 &&
        Detail::ValidateTypeNames(std::array<const char*, sizeof...(Actors)>{Actors::Name...}),
        "The catalog must contain actors with unique stable names");

    inline static constexpr std::array<FTypeDescriptorV3, sizeof...(Actors)> Types{Detail::MakeActorType<Actors>()...};
    inline static constexpr FCatalogV3 Catalog{
        CatalogWithActorComponentsVersion, static_cast<uint32_t>(Types.size()), Types.data()
    };

    static const FCatalog* Get()
    {
        return reinterpret_cast<const FCatalog*>(&Catalog);
    }
};
}
