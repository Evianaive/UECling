// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "Async/Future.h"
#include <atomic>

class UClingScriptBlueprint;
class FFindInBlueprintsResult;
class FStreamSearch;

namespace ClingScriptReferences
{
void Startup();
void Shutdown();

struct FQuery
{
	FString Name;
	FString Target;
	FString Type;
	FString BlueprintTerm;
	bool bMember = false;
	bool bGlobal = false;
};

struct FHit
{
	FString Target;
	FString Member;
	FString Text;
	int32 Line = 0, Column = 0;
	uint32 Revision = 0;
	bool bPossible = false, bFile = false;
	// FiB result parents are weak. Retain the root for navigation to the graph.
	TSharedPtr<FFindInBlueprintsResult> Root, Node;
};
using FMatch = TSharedPtr<FHit>;

struct FResults
{
	TArray<FMatch> Matches;
	TArray<FSoftObjectPath> Missing;
	int32 Unreadable = 0;
	int32 UnindexedGraphs = 0;
	int32 Total = 0;
	int32 BlueprintProgress = INDEX_NONE;
};

bool IsSymbol(const FString& Name);
FString WordAt(const FString& Text, int32 Offset);
bool DeclaresMember(const FString& Draft, const FString& Name);
FQuery Query(const UClingScriptBlueprint& Asset, const FString& Name, bool bMember, bool bGlobal);
void FindInSource(const FQuery& Query, const FString& Target, const FString& Source, bool bFile, FResults& Results);

// One user-initiated search. UObject and Asset Registry access stays on the game
// thread. The worker sees only text, registry tags and script file paths.
class FSearch
{
public:
	FSearch(const FQuery& Query, const UClingScriptBlueprint& Asset);
	~FSearch();
	bool Poll(FResults& Out);

private:
	TUniquePtr<FStreamSearch> Graphs;
	FString GraphQuery;
	TSet<FString> ScriptPaths;
	TFuture<FResults> Scripts;
	TSharedPtr<std::atomic_bool, ESPMode::ThreadSafe> Cancelled;
};
}
