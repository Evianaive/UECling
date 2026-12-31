// Optional UHT control for UECling.ScriptBlueprint.PropertySpecifiers.
// Copy to ClingWidgetLab/Public and run with -ClingScriptMethodTest
// -ClingPropertyReference=/Script/ClingWidgetLab.ClingPropertyReference
#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "ClingPropertyReference.generated.h"

UCLASS()
class CLINGWIDGETLAB_API UClingPropertyReference : public UObject
{
    GENERATED_BODY()
public:
    UPROPERTY(BlueprintReadOnly, /* intentionally reordered */
        Category = "Tuning|Stats", SaveGame, EditDefaultsOnly,
        meta=(DisplayName="Player score", ToolTip="Points, before bonus (max 50)", ClampMin="0", UIMax=50))
    int32 Score{ 7 /* base */ };

    UPROPERTY()
    int32 NativeOnlyCounter = {3};

    UPROPERTY(VisibleInstanceOnly, Category=Session, Transient)
    int32 LastTick{};

    UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category="Tuning")
    bool bArmed = true;

    UPROPERTY(EditInstanceOnly, Category=Session, BlueprintReadWrite, AdvancedDisplay,
        meta=(EditCondition="bArmed", EditConditionHides, ExposeOnSpawn=true))
    int32 Ammo = 5;

    UPROPERTY(BlueprintReadWrite, VisibleDefaultsOnly, Category="Misc")
    FString Title;

    UPROPERTY(EditAnywhere, Category=Inventory, EditFixedSize)
    TArray<int32> Indices;
};
