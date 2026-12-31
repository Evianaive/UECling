#pragma once

#include "Asset/ClingTypedScriptSource.h"

namespace ClingTypedScriptAssets
{
// Offsets refer to the editor's LF-normalized source, including hidden lines.
struct FIncludeBlock
{
	int32 End = 0;
	int32 Lines = 0;
	int32 Count = 0;
	int32 Insert = 0;
	bool bSafe = true;
	TSet<FString> Paths;
};

FIncludeBlock ReadIncludes(const FString& Text);
// Resolve only a single unambiguous public header from the target's UHT export.
FString FindPublicTypeHeader(const FString& Type);
// Only UHT-exported, unambiguous public types. The caller must not load a package.
FString FindPublicTypePath(const FString& Type);
struct FIncludeEdit
{
	int32 Offset = 0;
	int32 Line = 0;
	int32 Count = 0;
	FString Insert;
	FString Ambiguous;
};

// Only the editor reads this index. Dirty buffers override matching disk files.
struct FScriptHeaderIndex
{
	struct FHeader
	{
		TSet<FString> Names;
		bool bScriptStruct = false;
	};

	// Return the discovered source paths so the asset can reuse this walk.
	TArray<FString> Scan(const FString& Directory);
	void Refresh(const FString& File);
	FString Root;
	TMap<FString, FHeader> ByFile;
};

FIncludeEdit FindIncludes(const TArray<FSource>& Files, int32 Current, const FString& Before, const FString& Now,
	const FScriptHeaderIndex* Index = nullptr);

// The Output Log has no script directory. Only use unambiguous public headers.
FIncludeEdit FindConsoleIncludes(const FString& Input);

/** Script Blueprint sources see native public types and an editor-only set of declared script interfaces. */
FIncludeEdit FindBlueprintIncludes(const TMultiMap<FString, FString>& Interfaces, const FString& Before, const FString& Now,
	const FString& ScriptParent = {});

// Reuse the include lexer's comment, literal, macro and conditional handling for completion.
bool TokensBeforeCaret(const FString& BeforeCaret, TArray<FString>& Tokens);
void FindPublicTypes(const FString& Prefix, TArray<TPair<FString, FString>>& Names);
}
