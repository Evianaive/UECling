#pragma once

#include "CoreMinimal.h"
#include "UObject/Object.h"
#include "ClingTypedScriptAsset.generated.h"

UCLASS()
class UClingTypedScriptAsset final : public UObject
{
	GENERATED_BODY()

public:
	/** Path to the reflected header relative to the project directory. */
	UPROPERTY(EditAnywhere, Category = "Sources")
	FString HeaderPath;

	/** Paths to implementation files relative to the project directory. */
	UPROPERTY(EditAnywhere, Category = "Sources")
	TArray<FString> ImplementationPaths;
};
