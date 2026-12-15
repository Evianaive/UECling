#pragma once

#include "CoreTypes.h"

namespace ScoreRules
{
    // This small definition is visible to both callers.
    template <typename T>
    T Bonus(T Value)
    {
        return Value + T(1);
    }

    // Only the specializations provided by ScoreRules.cpp can be linked.
    template <typename T>
    T Scale(T Value);

    extern template int32 Scale<int32>(int32);
}
