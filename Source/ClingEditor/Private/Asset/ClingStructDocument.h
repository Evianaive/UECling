#pragma once

#include "Asset/ClingScriptStruct.h"

// Shared with the existing UHT exporter. The editor only stages declarations
// in the asset. File ownership and project checks remain with the exporter.
namespace ClingScriptStructPrivate
{
	bool IsIdentifier(const FString& Value);
	FString SuggestedType(const FString& Package);
	FString DisplayType(const FClingStructField& Field);
	FString FieldDeclaration(const FClingStructField& Field, FString& Type);
}

struct FClingStructDocument
{
	static bool Read(const UClingScriptStruct& Asset, FString& Text, FString& Error);
	static bool HasDraft(const UClingScriptStruct& Asset);
	static void Edit(UClingScriptStruct& Asset, const FString& Text);
	static void Discard(UClingScriptStruct& Asset);
	static bool Apply(UClingScriptStruct& Asset, FString& Error);
};
