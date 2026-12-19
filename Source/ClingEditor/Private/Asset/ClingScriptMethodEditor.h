#pragma once

#include "CoreMinimal.h"

class UClingScriptBlueprint;
class UEdGraph;
class UEdGraphNode;
struct FEdGraphPinType;
struct FClingMethodSignature;
struct FClingMethodParameter;

namespace ClingScriptMethodEditor
{
	TArray<FString> LegacyFieldTypes();
	TArray<FString> FieldPresets();
	bool MakeFieldPin(const FString& Type, FEdGraphPinType& Pin, FString& Reason);
	bool MakePin(const FString& Type, FEdGraphPinType& Pin);
	bool MakeMethodPin(const FString& Type, FEdGraphPinType& Pin, FString& Reason);
	bool SetMethodDefault(FClingMethodParameter& Parameter);
	bool IsParameterName(const FString& Name);
	bool IsMemberName(const FString& Name);
	bool AddField(UClingScriptBlueprint& Asset, const FString& Name, const FString& Type, FString& Error);
	struct FGraphEdits
	{
		TMap<UEdGraph*, TArray<TObjectPtr<UEdGraphNode>>> Replaced;
		TArray<UEdGraph*> Added;
		void Restore(UClingScriptBlueprint& Asset);
	};
	bool CheckGraphs(UClingScriptBlueprint& Asset, TConstArrayView<FClingMethodSignature> Methods, FString& Error);
	bool EnsureGraphs(UClingScriptBlueprint& Asset, TConstArrayView<FClingMethodSignature> Methods, FGraphEdits& Edits, FString& Error);
	bool Build(UClingScriptBlueprint& Asset, FString& Error);
}
