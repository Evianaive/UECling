#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "ScriptPlayer.generated.h"

class AScriptWeapon;

UCLASS(Blueprintable)
class AScriptPlayer : public AActor
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Combat")
	int32 Strength = 3;

	UFUNCTION(BlueprintPure, Category="Combat")
	int32 GetAttackBonus() const;

	UFUNCTION(BlueprintCallable, Category="Combat")
	int32 Attack(AScriptWeapon* Weapon, int32 Bonus = 0);
};
