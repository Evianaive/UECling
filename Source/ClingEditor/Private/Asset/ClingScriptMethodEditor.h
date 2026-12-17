#pragma once

#include "CoreMinimal.h"

class UClingScriptBlueprint;

namespace ClingScriptMethodEditor
{
	TArray<FString> Types();
	bool AddField(UClingScriptBlueprint& Asset, const FString& Name, const FString& Type, FString& Error);
	bool Build(UClingScriptBlueprint& Asset, FString& Error);
}
