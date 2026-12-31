#pragma once

#include "CoreMinimal.h"

// Plain C++ state. This class has no UHT declarations and owns no UObjects.
class FScoreLedger
{
public:
    int32 Credit(int32 Points);
    static int32 Preview(int32 Points);

private:
    TArray<int32> History;
};
