#pragma once

#include "CoreMinimal.h"

class UClingScriptBlueprint;
struct FEdGraphPinType;

namespace ClingScriptMethodEditor
{
	TArray<FString> Types();
	bool MakePin(const FString& Type, FEdGraphPinType& Pin);
	bool IsMemberName(const FString& Name);
	bool AddField(UClingScriptBlueprint& Asset, const FString& Name, const FString& Type, FString& Error);
	bool EnsureGraphs(UClingScriptBlueprint& Asset, const TArray<FName>& Names, FString& Error);
	bool Build(UClingScriptBlueprint& Asset, FString& Error);
}
