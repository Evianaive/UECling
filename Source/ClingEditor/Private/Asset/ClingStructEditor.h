#pragma once

#include "CoreMinimal.h"
#include "AssetTypeActions_Base.h"
#include "EditorUndoClient.h"
#include "Toolkits/AssetEditorToolkit.h"

class IDetailsView;
class SBox;
class SClingCodeEditor;
class SSearchBox;
class UClingScriptStruct;
enum class EClingStructMethod : uint8;

class FClingStructActions : public FAssetTypeActions_Base
{
public:
	virtual FText GetName() const override { return INVTEXT("Cling Script Struct"); }
	virtual FColor GetTypeColor() const override { return FColor(55, 168, 159); }
	virtual UClass* GetSupportedClass() const override;
	virtual uint32 GetCategories() override { return EAssetTypeCategories::Misc; }
	virtual void OpenAssetEditor(const TArray<UObject*>& Objects, TSharedPtr<IToolkitHost> Host = nullptr) override;
};

class FClingStructEditor : public FAssetEditorToolkit, public FEditorUndoClient
{
public:
	void Init(UClingScriptStruct* InAsset, TSharedPtr<IToolkitHost> Host);
	virtual ~FClingStructEditor() override;
	virtual FName GetToolkitFName() const override { return TEXT("ClingScriptStructEditor"); }
	virtual FText GetBaseToolkitName() const override { return INVTEXT("Cling Script Struct"); }
	virtual FString GetWorldCentricTabPrefix() const override { return TEXT("Cling Script Struct"); }
	virtual FLinearColor GetWorldCentricTabColorScale() const override { return FLinearColor::White; }
	virtual void RegisterTabSpawners(const TSharedRef<FTabManager>& Manager) override;
	virtual void UnregisterTabSpawners(const TSharedRef<FTabManager>& Manager) override;

private:
	friend class FClingStructViewsTest;
	friend class FClingStructAppendTest;
	friend class FClingStructLibraryTest;
	virtual bool MatchesContext(const FTransactionContext& Context, const TArray<TPair<UObject*, FTransactionObjectEvent>>& Objects) const override;
	virtual void PostUndo(bool bSuccess) override;
	virtual void PostRedo(bool bSuccess) override { PostUndo(bSuccess); }

	TSharedRef<SDockTab> Spawn(const FSpawnTabArgs& Args);
	void Switch(bool bSource);
	void Refresh();
	void RefreshBuildStatus();
	void Edit(const FText& Text);
	TSharedRef<SWidget> MethodMenu();
	void JumpToMethod(int32 Line);
	void AddMethod(EClingStructMethod Kind);
	FReply OnKey(const FGeometry&, const FKeyEvent& Key);
	FReply Discard();
	FReply Compile();
	bool CanEdit() const;

	TWeakObjectPtr<UClingScriptStruct> Asset;
	TWeakPtr<SDockTab> ActiveTab;
	TSharedPtr<IDetailsView> Details;
	TSharedPtr<SClingCodeEditor> Code;
	TSharedPtr<SSearchBox> Search;
	TSharedPtr<SBox> Content;
	bool bText = false;
	bool bEditing = false;
	bool bUpdating = false;
	FString Error;
	FText RequestStatus;
	FText BuildLabel;
	FText BuildDetail;
};
