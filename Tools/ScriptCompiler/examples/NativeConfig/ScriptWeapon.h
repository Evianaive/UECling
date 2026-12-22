#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "ScriptWeapon.generated.h"

class AScriptPlayer;

UCLASS(Blueprintable)
class AScriptWeapon : public AActor
{
	GENERATED_BODY()

public:
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Combat")
	int32 Power = 10;

	UFUNCTION(BlueprintPure, Category="Combat")
	int32 CalculateDamage(int32 Bonus) const;

	UFUNCTION(BlueprintCallable, Category="Combat")
	int32 DamageFor(AScriptPlayer* Player);
};
