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
	struct FInput
	{
		FString Name;
		FString Type;
		FEdGraphPinType Pin;
	};
	TArray<FInput> Inputs;

	static bool ReadDeclarations(FClingMethodDeclarationReader& Reader, FClingScriptDocument& Doc);
	static bool ReadField(FClingMethodDeclarationReader& Reader, FClingScriptDocument& Doc,
		const FString& Type, FClingPropertySpecifiers& Property, FEdGraphPinType& Pin);
	bool AddGraph(UClingScriptBlueprint& Asset, FName Name, TArray<UEdGraph*>& Added, FString& Error) const;
	bool Validate(const UClingScriptBlueprint& Asset, FName Name, const FClingMethodBinding& Binding, FString& Error) const;
};
