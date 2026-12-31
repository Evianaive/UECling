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

	// Ownership follows the saved file even if a draft removes its stamp.
	bool IsStructMirror() const;
	bool IsModified() const { return !Text.Equals(SavedText, ESearchCase::CaseSensitive); }
	bool IsInlineFragment() const { return RelativePath.EndsWith(TEXT(".inl")); }
};

bool MakeProjectRelativeSourcePath(const FString& Path, const FString& BaseDirectory, FString& OutRelative);
bool IsScriptSourceFile(const FString& Path);
TArray<FString> FindScriptSourceFiles(const FString& Directory);
bool LoadSource(const FString& RelativePath, FSource& OutSource, FText& OutError);
bool MakeStarter(const FString& AssetName, TArray<FSource>& OutSources, FText& OutError, bool bActor);
enum class ESourceWriter { Editor, ScriptStruct };
bool SaveSources(TArray<FSource>& Sources, FText& OutError, ESourceWriter Writer = ESourceWriter::Editor);
}
