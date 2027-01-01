#pragma once

#include "Asset/ClingPropertySpecifiers.h"

/** A single change to one UPROPERTY(...) range. Never pretty-print the class. */
struct FClingScriptPropertyEdit
{
	enum class EAction { SetValue, SetFlag, RemoveMetadata, EnableSpecifier, DisableSpecifier };
	EAction Action;
	FString Key;
	FString Value;

	bool Apply(const FString& Macro, FString& Updated, FString& Error) const;
	static FString SelectedOption(const FString& Macro, FClingPropertySpecifiers::EGroup Group);
};
