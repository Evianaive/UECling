#pragma once

#include "CoreMinimal.h"

class SWidget;
class FJsonObject;
class UClingScriptBlueprint;

namespace ClingCompileTimeline
{
void Startup();
void Shutdown();
void Open();
FText Title();
FText AssetTooltip();
extern const FName AssetTabId;
TSharedRef<SWidget> ForAsset(UClingScriptBlueprint* Asset);
void ScriptStarted(const FString& Target, const FString& Directory);

struct FMarker
{
	FString Label;
	double Ms = 0;
	TSharedPtr<const FJsonObject> Link = nullptr;

	FString LinkSummary() const;
};

/** Presentation data only. Editor and service offsets never share an origin. */
struct FRecord
{
	FString Id, Kind, Target, Plan, State;
	double StartSeconds = 0, EndMs = -1, ServiceMs = -1;
	int32 Created = -1, Cached = -1, Actions = -1;
	TArray<FMarker> Editor, Service;

	bool Read(const FString& Directory);
	bool Parse(const FString& Directory, FString Data);
	bool IsRunning() const { return State == TEXT("running"); }
	double Elapsed() const;
};

struct FHistory
{
	FString Selected;
	bool bFollow = true;
	void Update(const TArray<TSharedPtr<FString>>& NewestFirst);
	void Pin(const FString& Key);
};
}
