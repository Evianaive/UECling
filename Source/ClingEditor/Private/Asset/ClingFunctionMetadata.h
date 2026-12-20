#pragma once

#include "ClingMethodSignature.h"

class UK2Node_FunctionEntry;

namespace ClingFunctionMetadata
{
	bool Validate(const FClingMethodSignature& Method, FString& Error);
	void Apply(UK2Node_FunctionEntry& Entry, const FClingMethodSignature& Method);
	bool Read(const UK2Node_FunctionEntry& Entry, FClingMethodSignature& Method, FString& Error);
	bool IsInspectorKey(const FString& Key);
}
