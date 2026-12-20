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
	// The text editor, validation and UHT exporter use the same resolved base.
	struct FResolvedParent
	{
		FString Type;
		FString Include;
		FString Identity;
		UClingScriptStruct* Script = nullptr;
		UScriptStruct* Native = nullptr;
	};
	bool ResolveParent(const FClingStructParent& Base, FResolvedParent& Result, FString& Error);
}

struct FClingStructDocument
{
	static bool Read(const UClingScriptStruct& Asset, FString& Text, FString& Error);
	static bool HasDraft(const UClingScriptStruct& Asset);
	static void Edit(UClingScriptStruct& Asset, const FString& Text);
	static void Discard(UClingScriptStruct& Asset);
	static bool Apply(UClingScriptStruct& Asset, FString& Error);
	// Only declared methods are copied into the mirror. Data always goes
	// through the reflected field model and its saved-schema checks.
	static bool ExportMethods(const UClingScriptStruct& Asset, const FString& Type, TArray<FString>& Includes,
		FString& Methods, FString& Wrappers, TSet<FName>& Names, FString& Error);
};
