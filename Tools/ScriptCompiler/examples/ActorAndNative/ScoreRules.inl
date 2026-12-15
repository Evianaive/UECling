#pragma once

namespace ScoreRules
{
    template <typename T>
    T Scale(T Value)
    {
        return Value * T(2);
    }
}
