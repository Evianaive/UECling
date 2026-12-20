#pragma once

#include "CoreMinimal.h"

class UClingScriptBlueprint;
class FProperty;

// Literal defaults are data, never C++ expressions evaluated inside the editor.
struct FClingScriptDefault
{
	int64 Integer = 0;
	double Number[4] = {};
	FString String;

	static bool HasLiteral(const FString& Type);
	bool Parse(const FString& Type, const FString& Literal);
	FString Literal(const FString& Type) const;
	bool Read(const UClingScriptBlueprint& Asset, FName Name, const FString& Type);
	bool Write(UClingScriptBlueprint& Asset, FName Name, const FString& Type) const;
	bool ReadValue(FProperty* Property, void* Container, const FString& Type);
	bool WriteValue(FProperty* Property, void* Container, const FString& Type) const;
};
