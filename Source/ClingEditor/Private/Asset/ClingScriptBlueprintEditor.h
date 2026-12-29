#pragma once

#include "CoreMinimal.h"
#include "Framework/Docking/TabManager.h"
#include "Toolkits/AssetEditorToolkit.h"

class UClingScriptBlueprint;
class SClingCodeEditor;
class SDockTab;
class FSpawnTabArgs;

extern const FName ClingScriptBlueprintSourceTabId;

/** Seed the new toolkit layout from the user's existing source stack. */
TSharedRef<FTabManager::FLayout> ClingScriptLayoutWithTimeline(const TSharedRef<FTabManager::FLayout>& Previous, FName Name);

class FClingScriptBlueprintEditor : public FAssetEditorToolkit
{
public:
	void InitEditor(const EToolkitMode::Type Mode, const TSharedPtr<class IToolkitHost>& EditWithinLevelEditor, UClingScriptBlueprint* InBlueprint);

	virtual FName GetToolkitFName() const override;
	virtual FText GetBaseToolkitName() const override;
	virtual FString GetWorldCentricTabPrefix() const override;
	virtual FLinearColor GetWorldCentricTabColorScale() const override;
	virtual void RegisterTabSpawners(const TSharedRef<FTabManager>& TabManager) override;
	virtual void UnregisterTabSpawners(const TSharedRef<FTabManager>& TabManager) override;

private:
	virtual void SaveAsset_Execute() override;
	TSharedRef<SDockTab> SpawnTab_Source(const FSpawnTabArgs& Args);
	void HandleSourceChanged(const FText& NewText);
	friend class FClingScriptViewsTest;
	friend class FClingMethodKindsViewTest;
	friend class FClingScriptSignatureViewTest;
	friend class FClingScriptPairTest;
	friend class FClingLegacyCodeTest;
	TSharedPtr<class SClingScriptViews> MethodViews;

	UClingScriptBlueprint* BlueprintAsset = nullptr;
	TSharedPtr<SClingCodeEditor> SourceEditor;
};
