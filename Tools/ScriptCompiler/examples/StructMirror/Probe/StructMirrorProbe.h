#pragma once
#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "Game/Combat/Damage.h"
#include "StructMirrorProbe.generated.h"

UCLASS(BlueprintType)
class UStructMirrorProbe : public UObject
{
    GENERATED_BODY()
public:
    UFUNCTION(BlueprintCallable, Category="Mirror")
    int32 Evaluate() const;

    UFUNCTION(BlueprintCallable, Category="Mirror")
    FCombatDamage EchoDamage(const FCombatDamage& Value) const;
};
