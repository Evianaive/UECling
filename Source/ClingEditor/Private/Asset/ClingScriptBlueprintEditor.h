#pragma once

#include "CoreMinimal.h"
#include "Toolkits/AssetEditorToolkit.h"

class UClingScriptBlueprint;
class SCppMultiLineEditableTextBox;
class SDockTab;
class FSpawnTabArgs;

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
	TSharedRef<SWidget> MakeMethodPanel();
	FReply AddField();
	FReply CompileMethod();

	TArray<TSharedPtr<FString>> PropertyTypes;
	TSharedPtr<FString> SelectedType;
	TSharedPtr<class SEditableTextBox> FieldName;
	FText MethodStatus;

	UClingScriptBlueprint* BlueprintAsset = nullptr;
	TSharedPtr<SCppMultiLineEditableTextBox> SourceEditor;
};
