#pragma once

#include "Asset/ClingScriptStruct.h"

// Shared with the existing UHT exporter. The editor only stages declarations
// in the asset. File ownership and project checks remain with the exporter.
namespace ClingScriptStructPrivate
{
	bool IsIdentifier(const FString& Value);
	FString SuggestedType(const FString& Package);
	FString DisplayType(const FClingStructField& Field);
	FString FieldDeclaration(const FClingStructField& Field, FString& Type, const FString* PropertyMacro = nullptr);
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

enum class EClingStructMethod : uint8 { Callable, Pure, Cpp };

struct FClingStructDocument
{
	struct FLocation
	{
		EClingStructMethod Kind;
		FString Signature;
		int32 Line;
	};
	static bool ListMethods(const FString& Text, TArray<FLocation>& Entries, FString& Error);
	static bool AppendMethod(FString& Text, EClingStructMethod Kind, int32& Line, FString& Error);
	static bool Read(const UClingScriptStruct& Asset, FString& Text, FString& Error);
	static bool HasDraft(const UClingScriptStruct& Asset);
	static void Edit(UClingScriptStruct& Asset, const FString& Text);
	static void Discard(UClingScriptStruct& Asset);
	static bool Apply(UClingScriptStruct& Asset, FString& Error);
	// Preserve validated property macros. Field names, types and defaults
	// still go through the reflected field model and its saved-schema checks.
	struct FExport
	{
		TMap<FName, FString> PropertyMacros;
		TSet<FName> Names;
		TArray<FString> Includes;
		TMap<FString, TSoftObjectPtr<UClingScriptStruct>> SignatureTypes;
		FString Declarations;
		FString Definitions;
		FString Wrappers;
	};
	static bool ExportDeclaration(const UClingScriptStruct& Asset, const FString& Type, FExport& Out, FString& Error);
};
