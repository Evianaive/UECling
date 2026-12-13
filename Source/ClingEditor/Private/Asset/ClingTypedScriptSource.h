#pragma once

#include "CoreMinimal.h"

namespace ClingTypedScriptAssets
{
struct FSource
{
	FString RelativePath;
	FString Text;
	FString SavedText;
	TArray<uint8> SavedBytes;
	bool bExists = false;

	bool IsModified() const { return !Text.Equals(SavedText, ESearchCase::CaseSensitive); }
};

bool MakeProjectRelativeSourcePath(const FString& Path, const FString& BaseDirectory, FString& OutRelative);
bool LoadSource(const FString& RelativePath, FSource& OutSource, FText& OutError);
bool MakeStarter(const FString& AssetName, TArray<FSource>& OutSources, FText& OutError);
bool SaveSources(TArray<FSource>& Sources, FText& OutError);
}
