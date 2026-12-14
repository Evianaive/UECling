#pragma once
#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "Templates/SubclassOf.h"
#include "UObject/SoftObjectPtr.h"
#include "ScriptRich.generated.h"

UENUM(BlueprintType)
enum class EClingPhase : uint8 { Ready, Complete };

USTRUCT(BlueprintType)
struct FClingScore
{
    GENERATED_BODY()
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    FString Label;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    int32 Count = 0;
};

DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FClingChanged, const FString&, Message);

UCLASS(BlueprintType, Blueprintable)
class UScriptRich : public UObject
{
    GENERATED_BODY()
public:
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    bool bEnabled = true;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    FString Title = TEXT("demo");
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    FName Tag;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    FText Caption;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    double Weight = 2.5;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    int64 Total = 2;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    FVector Location;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    TArray<FClingScore> Scores;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    TMap<FName, int32> Counts;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    TSet<FString> Keys;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    EClingPhase Phase = EClingPhase::Ready;
    UPROPERTY(Transient, BlueprintReadOnly, Category="Script")
    TObjectPtr<UObject> Target;
    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category="Script")
    TSubclassOf<UObject> Kind;
    UPROPERTY(EditAnywhere, Category="Script")
    TSoftObjectPtr<UObject> Soft;
    UPROPERTY(BlueprintAssignable, Category="Script")
    FClingChanged Changed;
    UFUNCTION(BlueprintCallable, Category="Script")
    FString Describe(const FString& Prefix, int32 Amount, bool bDouble, int32& OutValue) const;
    UFUNCTION(BlueprintCallable, Category="Script")
    void Assign(UObject* Object, const TArray<int32>& Values);
    UFUNCTION(BlueprintPure, Category="Script")
    static FClingScore MakeScore(FName Name, int32 Count);
    UFUNCTION(BlueprintNativeEvent, Category="Script")
    bool Enabled() const;
    UFUNCTION(BlueprintImplementableEvent, Category="Script")
    void Notify(const FText& Message);
};
