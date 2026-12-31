#pragma once

#include "CoreMinimal.h"
#include "Engine/EngineTypes.h"
#include "GameFramework/Actor.h"
#include "ScriptPanelActor.generated.h"

UCLASS(Blueprintable)
class AScriptPanelActor : public AActor
{
	GENERATED_BODY()

public:
	// Shared value. One child overrides this.
	UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Combat")
	int32 Power = 10;

	UPROPERTY(EditDefaultsOnly, BlueprintReadOnly, Category="Components")
	FComponentReference HitZone;

	UFUNCTION(BlueprintCallable, Category="Combat")
	int32 ReadHitZone();

	UFUNCTION(BlueprintCallable, Category="Combat")
	int32 ReadByTag();
};
