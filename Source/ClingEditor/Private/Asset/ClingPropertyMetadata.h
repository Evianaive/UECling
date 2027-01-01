#pragma once

#include "CoreMinimal.h"

struct FEdGraphPinType;

/** Suggestions for the variable editor. Source and custom keys remain open-ended. */
namespace ClingPropertyMetadata
{
enum class EInput { Flag, Enabled, Boolean, Text, Number, Positive, Integer, PositiveInteger };

struct FOption
{
	FString Key;
	FText Section;
	FText Help;
	EInput Input;
	FString Initial;
	// Optional suggested values for the dropdown.
	TArray<FString> Choices;
	int64 MinInteger = MIN_int32;
	int64 MaxInteger = MAX_int32;
};

// Include applicable existing keys so their edit rows can use the same help and value rules.
TArray<FOption> Describe(const FEdGraphPinType& Pin, uint64 PropertyFlags, const TMap<FName, FString>& Metadata,
	const UClass* Owner = nullptr);
const FOption* Find(const TArray<FOption>& Options, const FString& Key);
bool Validate(const FOption& Option, const FString& Value, const TMap<FName, FString>& Metadata, FString& Error);
}
