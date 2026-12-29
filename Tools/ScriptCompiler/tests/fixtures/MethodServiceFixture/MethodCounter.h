#pragma once

#include "UObject/Object.h"
#include "UObject/UObjectGlobals.h"
#include "MethodCounter.generated.h"

UCLASS(BlueprintType)
class UMethodCounter : public UObject
{
    GENERATED_BODY()

public:
    UPROPERTY(EditAnywhere, Category = "Test")
    int32 Value = 7;

    UFUNCTION(BlueprintCallable, Category = "Test")
    int32 Compute(int32 Delta) const;
};
