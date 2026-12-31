#pragma once

#include "CoreMinimal.h"

// A projection of one named UCLASS in an ordinary header. Never used as a
// compiler input, layout description or hot-reload compatibility decision.
namespace ClingNativeProperties
{
struct FDeclaration
{
	FString Name;
	FString Type = TEXT("int32");
	FString Edit = TEXT("EditDefaultsOnly");
	FString Blueprint = TEXT("BlueprintReadOnly");
	FString Category = TEXT("Gameplay");
	FString Initial = TEXT("0");
};

struct FField
{
	FDeclaration Value;
	int32 Line = 0;
	int32 Begin = 0;
	int32 SpecStart = 0, SpecEnd = 0;
	int32 InitialStart = 0, InitialEnd = 0;
	TArray<FString> Extra;
	bool bEditable = false;
};

struct FDocument
{
	FString Source;
	FString ClassName;
	FString Error;
	TArray<FField> Fields;
	TSet<FString> Members;
	int32 InsertAt = INDEX_NONE;
	bool bAddPublic = false;

	bool Read(const FString& Header, const FString& Class);
	// INDEX_NONE appends a public property. For existing fields only the
	// requested specifiers and literal initializer may change.
	bool Apply(int32 Index, const FDeclaration& Value, FString& Out, FString& Reason) const;
};

const TArray<FString>& Types();
const TArray<FString>& EditModes();
const TArray<FString>& BlueprintModes();
FString DefaultFor(const FString& Type);
}
