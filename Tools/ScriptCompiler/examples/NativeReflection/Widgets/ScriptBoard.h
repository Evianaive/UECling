#pragma once

#include "../ScriptRich.h"
#include "Blueprint/UserWidget.h"
#include "ScriptBoard.generated.h"

UCLASS(BlueprintType)
class UScriptBoard : public UScriptRich
{
    GENERATED_BODY()

public:
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    FClingScore Display;

    UPROPERTY(Transient, BlueprintReadOnly, Category="Script")
    TObjectPtr<UUserWidget> Widget;

    UFUNCTION(BlueprintCallable, Category="Script")
    int32 RefreshScore();
};
