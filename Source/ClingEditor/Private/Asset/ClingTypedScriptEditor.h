#pragma once

#include "Asset/ClingTypedScriptSource.h"
#include "Asset/ClingScriptIncludes.h"
#include "EditorUndoClient.h"
#include "Framework/Text/TextLayout.h"
#include "Toolkits/AssetEditorToolkit.h"

class IHostedCppEditor;
class SMultiLineEditableText;
class SScrollBox;
class SEditableTextBox;
class IDetailsView;
namespace ClingFileScripts { struct FDiagnostic; }
class UClingTypedScriptAsset;
class UClingScriptBlueprint;
struct FPropertyChangedEvent;

/** Shared file buffers and commands. Each host owns its own tabs and package save lifecycle. */
class FClingScriptSourcePane : public TSharedFromThis<FClingScriptSourcePane>, public FEditorUndoClient
{
public:
	~FClingScriptSourcePane();
	void Init(UClingTypedScriptAsset* InAsset, UClingScriptBlueprint* InChild, FSimpleDelegate InSavePackage);
	TSharedRef<SWidget> CreateSourceView();
	TSharedRef<SWidget> CreatePropertyView(FSimpleDelegate ShowSource);
	bool ConfirmClose();
	/** Do not publish external script changes over pending edits in any
	 * configuration of the same C++ parent. */
	static bool HasPendingEditsFor(const FString& Header, const FString& Body);
	bool SaveEditedAsset();
	virtual bool MatchesContext(const FTransactionContext& Context, const TArray<TPair<UObject*, FTransactionObjectEvent>>& Objects) const override;
	virtual void PostUndo(bool bSuccess) override;
	virtual void PostRedo(bool bSuccess) override { PostUndo(bSuccess); }

private:
	friend class FClingTypedScriptEditor;
	friend class FClingActorScriptEditor;
	friend class SClingNativePropertyPanel;
	TWeakPtr<class SClingNativePropertyPanel> FieldPanel;
	FSimpleDelegate OnParentChanged;
	bool HasUnappliedFields() const;
	void RefreshFields();
	FSimpleDelegate SavePackage;
#if WITH_DEV_AUTOMATION_TESTS
	friend struct FClingTypedEditorProbe;
	friend class FClingScriptIncludeEditorTest;
	friend class FClingFileCodeTest;
	friend class FClingScriptHelperEditorTest;
	friend struct FClingStarterProbe;
	friend struct FClingTypedSaveProbe;
	friend class FClingNativeChildTest;
	friend class FClingFileReparentTest;
	friend class FClingNativeCreationTest;
	friend class FClingNativePropertyTest;
#endif
	void OnDefaultsChanged(const FPropertyChangedEvent& Event);
	void RefreshScriptDefaults();
	FReply ChangeParent();
	bool ApplyParent(UClass* Parent, FString& Error);
	void RefreshParent();
	FString DisplayedHeader;
	TWeakObjectPtr<UClass> DisplayedParent;
	TWeakPtr<IDetailsView> AssetDefaults;
	void ReloadSources();
	bool CanInsertIncludes() const { return Sources.IsValidIndex(SelectedSource) && !Sources[SelectedSource].IsInlineFragment(); }
	FReply CreateStarter(bool bActor);
	FReply ReloadCurrentSource();
	void RefreshFileTabs();
	TSharedRef<SWidget> MakeFileMenu();
	void OpenScriptFile(FString Path);
	int32 FindOrLoadSource(const FString& Path);
	void SelectSource(int32 Index);
	FTextLocation FileCaret() const;
	FString GetHiddenPrefix() const { return HiddenPrefix; }
	void ExpandIncludes();
	bool ApplyPendingIncludes(float);
	TOptional<FString> PendingBefore;
	FReply ToggleIncludes();
	void OnSourceTextChanged(const FText& Text);
	void OnPathsChanged(const FPropertyChangedEvent& Event);
	bool HasSourceEdits() const;
	bool SaveSourceEdits();
	FReply ReloadFromDisk();
	void OnSourceChanged(const FString& Path);
	void RefreshDiagnostics();
	FReply GoToDiagnostic(const ClingFileScripts::FDiagnostic& Item);
	FReply OnEditorKey(const FGeometry& Geometry, const FKeyEvent& Event);
	FReply ShowFind(bool bReplace, bool bLine);
	FReply HideFind();
	FReply FindNext(bool bReverse);
	FReply ReplaceNext();
	FReply SaveAndBuild();
	void SearchChanged(const FText& Text);
	void Navigate(FTextLocation Location);
	TSharedRef<SWidget> CreateSearchBar();
	TSharedRef<SWidget> CreateCodeView();
	bool NavigateToSource(const FString& Path, int32 Line, int32 Column);
	FSlateColor StatusColor() const;
	FText BuildStatusText() const;
	int32 FindSource(const FString& Path) const;

	UClingTypedScriptAsset* Asset = nullptr;
	UClingScriptBlueprint* NativeChild = nullptr;
	TArray<ClingTypedScriptAssets::FSource> Sources;
	TSharedPtr<SMultiLineEditableText> SourceEditor;
	TSharedPtr<IHostedCppEditor> CppEditor;
	TSharedPtr<SScrollBox> FileTabs;
	TSharedPtr<SScrollBox> Problems;
	TSharedPtr<SEditableTextBox> SearchBox, ReplaceBox;
	TMap<FString, FTextLocation> Carets;
	TSet<FString> Conflicts;
	TSet<FString> ExpandedFiles;
	ClingTypedScriptAssets::FScriptHeaderIndex ScriptHeaders;
	FString HiddenPrefix;
	int32 HiddenLines = 0;
	int32 IncludeCount = 0;
	bool bAutoInclude = true;
	FString IncludeHint;
	FString LastQuery;
	bool bShowFind = false;
	bool bShowReplace = false;
	bool bGoToLine = false;
	int32 MatchCount = 0;
	int32 IssueCount = 0;
	FText Notice;
	int32 SelectedSource = INDEX_NONE;
	bool bSyncingText = false;
	bool bStarterDraft = false;
	bool bAutomaticSources = false;
	bool bSourcePathsChanged = false;
};

class FClingTypedScriptEditor final : public FAssetEditorToolkit
{
public:
	void InitEditor(EToolkitMode::Type Mode, const TSharedPtr<IToolkitHost>& Host, UClingTypedScriptAsset* InAsset);
	void InitNativeChild(EToolkitMode::Type Mode, const TSharedPtr<IToolkitHost>& Host, UClingScriptBlueprint* InChild);
	FName GetToolkitFName() const override;
	FText GetBaseToolkitName() const override;
	FString GetWorldCentricTabPrefix() const override;
	FLinearColor GetWorldCentricTabColorScale() const override;
	void RegisterTabSpawners(const TSharedRef<FTabManager>& InTabManager) override;
	void UnregisterTabSpawners(const TSharedRef<FTabManager>& InTabManager) override;

	FClingScriptSourcePane& GetSourcePane() const { return *Pane; }

private:
	void InitSources(EToolkitMode::Type Mode, const TSharedPtr<IToolkitHost>& Host, UObject* Owner);
	void SaveAsset_Execute() override;
	bool OnRequestClose(EAssetEditorCloseReason CloseReason) override;
	TSharedRef<SDockTab> SpawnSources(const FSpawnTabArgs& Args);
	TSharedRef<SDockTab> SpawnProperties(const FSpawnTabArgs& Args);
	TSharedRef<SDockTab> SpawnDetails(const FSpawnTabArgs& Args);
	TSharedRef<FClingScriptSourcePane> Pane = MakeShared<FClingScriptSourcePane>();
};
