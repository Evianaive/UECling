// Copyright 2027 Evianaive
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "AssetRegistry/AssetData.h"

struct FClingPropertySpecifiers;
struct FEdGraphPinType;

/** Per declaration or picker. Never retain generated classes across reinstancing. */
class FClingScriptClassFilter
{
public:
	static bool Supports(const FEdGraphPinType& Pin, FName Key);
	// Menu spelling to generated class path. Use the package when the name is ambiguous.
	TMap<FString, FString> Choices(TMap<FString, FString>* ObjectPaths = nullptr);
	bool Resolve(const FEdGraphPinType& Pin, FClingPropertySpecifiers& Property,
		const TMap<FString, FString>& VisibleClasses, FString& Error);

private:
	struct FEntry
	{
		FString Type;
		FString Package;
		FString ObjectPath;
		FString ClassPath;
	};
	bool bIndexed = false;
	TArray<FAssetData> Assets;
	TArray<FEntry> Matches(const FString& TypeOrPackage = {});
	bool ResolveOne(FString& Token, const TMap<FString, FString>& VisibleClasses, FString& Error);
};
