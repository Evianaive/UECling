#include "MethodCounter.h"

int32 ReadPanel();

int32 UMethodCounter::Compute(int32 Delta) const
{
    return Value + Delta + ReadPanel();
}
