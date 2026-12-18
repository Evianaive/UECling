#pragma once

#include "CoreMinimal.h"

class UClingScriptBlueprint;
class FProperty;

// Literal defaults are data, never C++ expressions evaluated inside the editor.
struct FClingScriptDefault
{
	double Number[4] = {};
	FString String;

	bool Parse(const FString& Type, const FString& Literal);
	FString Literal(const FString& Type) const;
	bool Read(const UClingScriptBlueprint& Asset, FName Name, const FString& Type);
	bool Write(UClingScriptBlueprint& Asset, FName Name, const FString& Type) const;
	bool ReadValue(FProperty* Property, void* Container, const FString& Type);
	bool WriteValue(FProperty* Property, void* Container, const FString& Type) const;
};
