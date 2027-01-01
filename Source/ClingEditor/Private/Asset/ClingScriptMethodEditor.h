#pragma once

#include "CoreMinimal.h"
#include "UObject/StrongObjectPtr.h"

class UClingScriptBlueprint;
class UDelegateFunction;
class UK2Node_FunctionEntry;
class UK2Node_FunctionResult;
class UEdGraph;
class UEdGraphNode;
struct FEdGraphPinType;
struct FClingMethodSignature;
struct FClingMethodParameter;
struct FClingPropertySpecifiers;

namespace ClingScriptMethodEditor
{
	TArray<FString> LegacyFieldTypes();
	TArray<FString> FieldPresets();
	bool MakeFieldPin(const FString& Type, FEdGraphPinType& Pin, FString& Reason,
		const TMap<FString, FString>* VisibleClasses = nullptr);
	UDelegateFunction* FindNativeMulticast(const FString& Type);
	UDelegateFunction* FindNativeGetter(const FString& Type, const UClass* Scope = nullptr);
	bool MakePin(const FString& Type, FEdGraphPinType& Pin);
	bool MakeMethodPin(const FString& Type, FEdGraphPinType& Pin, FString& Reason,
		const TMap<FString, FString>* VisibleClasses = nullptr, TMap<FString, FString>* UsedClasses = nullptr);
	bool MakeParameterPin(const FClingMethodParameter& Param, FEdGraphPinType& Pin, FString& Error,
		const TMap<FString, FString>* VisibleClasses = nullptr);
	bool SetMethodDefault(FClingMethodParameter& Parameter);
	bool IsParameterName(const FString& Name);
	bool IsMemberName(const FString& Name);
	bool AddField(UClingScriptBlueprint& Asset, const FString& Name, const FString& Type, FString& Error);
	bool AddField(UClingScriptBlueprint& Asset, const FString& Name, const FEdGraphPinType& Pin, FString& Error,
		const FClingPropertySpecifiers* Property);
	struct FGraphEdits
	{
		TMap<UEdGraph*, TArray<TObjectPtr<UEdGraphNode>>> Replaced;
		TArray<UEdGraph*> Added;
		TArray<TPair<int32, TStrongObjectPtr<UEdGraph>>> Removed;
		TArray<TFunction<void()>> RevertMetadata;
		bool Changed() const { return !Added.IsEmpty() || !Removed.IsEmpty() || !Replaced.IsEmpty() || !RevertMetadata.IsEmpty(); }
		void Restore(UClingScriptBlueprint& Asset);
		void CommitRemovals(UClingScriptBlueprint& Asset);
	};
	bool CheckGraphs(UClingScriptBlueprint& Asset, TConstArrayView<FClingMethodSignature> Methods, FString& Error, bool* ChangesGraphs = nullptr);
	bool EnsureGraphs(UClingScriptBlueprint& Asset, TConstArrayView<FClingMethodSignature> Methods, FGraphEdits& Edits, FString& Error);
	bool Build(UClingScriptBlueprint& Asset, FString& Error);
}
