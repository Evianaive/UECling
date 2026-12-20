#pragma once

#include "CoreMinimal.h"
#include "K2Node_CallFunction.h"
#include "K2Node_ClingMethodCall.generated.h"

/** K2's function metadata map has no parameter namespace. Keep the data on
 *  the owning node so rebuilding a saved graph never needs the source parser. */
USTRUCT()
struct FClingPinMetadata
{
	GENERATED_BODY()

	UPROPERTY()
	FName Parameter;

	UPROPERTY()
	FName Key;

	UPROPERTY()
	FString Value;
};

/** Private implementation of a Script Blueprint function graph. Pin order
 *  follows the C++ declaration, including interleaved outputs, then return.
 *  Saving the types makes node reconstruction independent of a live Worker. */
UCLASS()
class CLINGKISMET_API UK2Node_ClingMethodCall : public UK2Node_CallFunction
{
	GENERATED_BODY()

public:
	UPROPERTY()
	TArray<FEdGraphPinType> ArgumentTypes;

	UPROPERTY()
	TArray<bool> OutputFlags;

	UPROPERTY()
	FString Declaration;

	UPROPERTY()
	TArray<FClingPinMetadata> ParameterMetadata;

	static FName ArgumentName(int32 Index);
	virtual void AllocateDefaultPins() override;
	virtual void GetMenuActions(FBlueprintActionDatabaseRegistrar& ActionRegistrar) const override {}
	virtual bool CanUserDeleteNode() const override { return false; }
	virtual bool CanDuplicateNode() const override { return false; }
};
