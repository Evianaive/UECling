#pragma once

#include "ClingMethodSignature.h"
#include "UObject/StrongObjectPtr.h"

class SMyBlueprint;
class SKismetInspector;
class UBlueprint;
class UEdGraph;
class UK2Node_FunctionEntry;
class UK2Node_FunctionResult;
struct FUserPinInfo;
struct FEdGraphPinType;

namespace ClingSignatureGraph
{
	bool TypeFromPin(const FEdGraphPinType& Pin, FClingMethodParameter& Param, FString& Error,
		TMap<FString, FString>* ScriptClassPaths = nullptr);
}

// The real Kismet inspector is free to reconstruct nodes and change pin types.
// It works exclusively on this transient, non-published Blueprint.
class FClingSignatureGraph
{
public:
	bool Initialize(const FClingMethodSignature& Signature, FString& Error);
	bool Read(FClingMethodSignature& Signature, FString& Error) const;
	bool AddPin(FClingMethodParameter Param, FString& Error);
	bool SetReturn(const FString& Type, FString& Error);
	bool SetPrecision(const TSharedPtr<FUserPinInfo>& Info, bool bMapValue, FName Precision);
	using FParameterEntries = TArray<TSharedPtr<FClingFunctionMeta>>;
	FParameterEntries& MetadataFor(const TSharedPtr<FUserPinInfo>& Info) { return PinMetadata.FindOrAdd(Info); }
	UK2Node_FunctionEntry* Entry() const;
	UK2Node_FunctionResult* Result() const;
	TSharedPtr<SKismetInspector> Inspector;
	void Refresh() const;
private:
	TStrongObjectPtr<UBlueprint> Scratch;
	TWeakObjectPtr<UEdGraph> Graph;
	TSharedPtr<SMyBlueprint> Context;
	FClingMethodSignature Original;
	TMap<TSharedPtr<FUserPinInfo>, FClingMethodParameter> InitialPins;
	// Track the editor's pin object, not its editable name or its row index.
	TMap<TSharedPtr<FUserPinInfo>, FParameterEntries> PinMetadata;
};
