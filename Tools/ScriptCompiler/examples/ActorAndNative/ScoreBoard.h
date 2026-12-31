#pragma once

#include "CoreMinimal.h"
#include "Components/ActorComponent.h"
#include "GameFramework/Actor.h"
#include "ScoreLedger.h"
#include "ScoreBoard.generated.h"

USTRUCT(BlueprintType)
struct FScriptScoreSummary
{
    GENERATED_BODY()

    UPROPERTY(BlueprintReadOnly, Category="Score")
    int32 Total = 0;
};

UCLASS(ClassGroup=(Custom), meta=(BlueprintSpawnableComponent))
class UScriptScoreComponent : public UActorComponent
{
    GENERATED_BODY()

public:
    UFUNCTION(BlueprintCallable, Category="Score")
    int32 Credit(int32 Points);

    UPROPERTY(BlueprintReadOnly, Category="Score")
    FScriptScoreSummary Summary;

private:
    FScoreLedger Ledger;
};

UCLASS(BlueprintType, Blueprintable)
class AScriptScoreBoard : public AActor
{
    GENERATED_BODY()

public:
    AScriptScoreBoard();

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Score")
    TObjectPtr<UScriptScoreComponent> Score;

    UFUNCTION(BlueprintCallable, Category="Score")
    int32 Award(int32 Points);

    UFUNCTION(BlueprintPure, Category="Score")
    int32 Preview(int32 Points) const;
};
