#pragma once

#include "BlueprintEditor.h"

class FClingScriptSourcePane;
class SClingScriptViews;
class UClingScriptBlueprint;

/** Native SCS editor for inline Actor scripts and shared-parent configurations. */
class FClingActorScriptEditor final : public FBlueprintEditor
{
public:
	static bool Supports(const UClingScriptBlueprint& Asset);
	static void RegisterComponentMenu();
	static void UnregisterComponentMenu();

	void Init(EToolkitMode::Type Mode, const TSharedPtr<IToolkitHost>& Host, UClingScriptBlueprint* Asset);
	bool IsInlineScript() const { return !Pane.IsValid(); }
	TSharedRef<SWidget> CreateSourceView();
	TSharedPtr<SClingScriptViews> OpenInlineSource();
	void Compile() override;
	FClingScriptSourcePane& GetSourcePane() const { return *Pane; }
	FName GetToolkitFName() const override;
	FName GetToolkitContextFName() const override { return GetToolkitFName(); }
	FText GetBaseToolkitName() const override;
	void SetCurrentMode(FName NewMode) override;
	void OnSelectionUpdated(const TArray<TSharedPtr<FSubobjectEditorTreeNode>>& SelectedNodes) override;
	bool IsInAScriptingMode() const override { return false; }
	bool ReparentBlueprint_IsVisible() const override { return false; }
	bool IsEditable(UEdGraph*) const override { return false; }
	bool NewDocument_IsVisibleForType(ECreatedDocumentType) const override { return false; }
	void NewDocument_OnClicked(ECreatedDocumentType) override {}
	bool ShouldLoadBPLibrariesFromAssetRegistry() override { return false; }
	void JumpToHyperlink(const UObject* Reference, bool bRequestRename = false) override;
	void JumpToPin(const UEdGraphPin*) override {}

private:
	void RefreshScriptDefaults();
	TWeakObjectPtr<UClass> PickerParent;
	void RegisterApplicationModes(const TArray<UBlueprint*>&, bool, bool) override;
	void SaveAsset_Execute() override;
	bool OnRequestClose(EAssetEditorCloseReason Reason) override;
	TSharedPtr<FClingScriptSourcePane> Pane;
	TSharedPtr<SClingScriptViews> MethodViews;
};
