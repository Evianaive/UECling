#pragma once

#include "CoreMinimal.h"
#include "EdGraph/EdGraphPin.h"

class UClingScriptBlueprint;
class UEdGraph;
struct FClingMethodBinding;
struct FClingMethodDeclarationReader;
struct FClingPropertySpecifiers;
struct FClingScriptDocument;

/** One C++ delegate type can back multiple separately named K2 dispatchers. */
struct FClingScriptDelegate
{
	static constexpr const TCHAR* SignatureKey = TEXT("UEClingDelegateSignature");
	FString Type;
	FString Declaration;
	FString Signature;
	// Local macro through ')' only. An included delegate has no editable range.
	int32 Begin = INDEX_NONE;
	int32 End = INDEX_NONE;
	int32 FirstLine = 0;
	int32 LastLine = 0;
	bool IsNative() const { return Begin == INDEX_NONE; }
	struct FInput
	{
		FString Name;
		FString Type;
		FEdGraphPinType Pin;
		// K2 also marks by-value containers as const references.
		bool bConstReference = false;
	};
	TArray<FInput> Inputs;

	static FString Macro(const FString& Type, TConstArrayView<FInput> Inputs);
	static bool ReadDeclarations(FClingMethodDeclarationReader& Reader, FClingScriptDocument& Doc);
	static bool ReadField(FClingMethodDeclarationReader& Reader, FClingScriptDocument& Doc,
		const FString& Type, FClingPropertySpecifiers& Property, FEdGraphPinType& Pin);
	bool AddGraph(UClingScriptBlueprint& Asset, FName Name, TArray<UEdGraph*>& Added, FString& Error) const;
	bool Validate(const UClingScriptBlueprint& Asset, FName Name, const FClingMethodBinding& Binding, FString& Error) const;
};
