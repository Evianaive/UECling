#pragma once

#include "Asset/ClingScriptDelegate.h"

class UClingScriptBlueprint;
struct FClingScriptDocument;

/** One property and its multicast signature, staged until Apply. No second asset representation. */
struct FClingDispatcherEdit
{
	using FInput = FClingScriptDelegate::FInput;
	FString OriginalName;
	FString Name;
	FString Category;
	FString ExistingType;
	TArray<FInput> Inputs;
	uint64 Flags = CPF_BlueprintAssignable | CPF_BlueprintCallable;
	bool bPublished = false;
	bool bNative = false;
	bool bShared = false;

	bool Load(const UClingScriptBlueprint& Asset, const FClingScriptDocument& Doc, const FString& FieldName);
	bool CanEditInputs() const { return !bPublished && !bNative && (!OriginalName.IsEmpty() || ExistingType.IsEmpty()); }
	FString TypeName(const FClingScriptDocument& Doc) const;
	bool PropertyText(const FClingScriptDocument& Doc, FString& Text, FString& Error) const;
	bool Write(const UClingScriptBlueprint& Asset, const FClingScriptDocument& Doc, FString& Updated, FString& Error) const;
};
