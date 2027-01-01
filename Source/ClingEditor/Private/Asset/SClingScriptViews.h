#pragma once

#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptCatalog.h"
#include "ClingScriptBlueprint.h"
#include "EditorUndoClient.h"
#include "Framework/Text/TextLayout.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/Views/SListView.h"

class SBox;
class SEditableTextBox;
class SClingCodeEditor;
class SClingMethodForm;
class SClingDispatcherForm;
class SClingScriptResults;
namespace ClingScriptReferences { struct FHit; }
class SGraphActionMenu;
struct FAssetData;
struct FCreateWidgetForActionData;
struct FEdGraphSchemaAction;
struct FGraphActionListBuilderBase;

/** Member and text editors are two selections into a single saved document. */
class SClingScriptViews : public SCompoundWidget, public FEditorUndoClient
{
public:
	SLATE_BEGIN_ARGS(SClingScriptViews) {}
		SLATE_ARGUMENT(TWeakPtr<class FTabManager>, TimelineHost)
	SLATE_END_ARGS()

	void Construct(const FArguments& Args, UClingScriptBlueprint* InAsset);
	virtual ~SClingScriptViews() override;
	virtual bool MatchesContext(const FTransactionContext& Context, const TArray<TPair<UObject*, FTransactionObjectEvent>>& Objects) const override;
	virtual void PostUndo(bool bSuccess) override;
	virtual void PostRedo(bool bSuccess) override { PostUndo(bSuccess); }
	virtual void OnDragLeave(const FDragDropEvent& Event) override;
	virtual FReply OnDragOver(const FGeometry& Geometry, const FDragDropEvent& Event) override;
	virtual FReply OnDrop(const FGeometry& Geometry, const FDragDropEvent& Event) override;
	virtual FReply OnPreviewKeyDown(const FGeometry& Geometry, const FKeyEvent& Event) override;
	virtual FReply OnKeyDown(const FGeometry& Geometry, const FKeyEvent& Event) override;
	virtual void Tick(const FGeometry& Geometry, double CurrentTime, float DeltaTime) override;
	bool CompileDocument();
	TSharedRef<SClingScriptResults> ResultPanel(FName Tab);
	static bool CanApplyExternalEdit(const UClingScriptBlueprint& BP);
	static void NotifyExternalEdit(const UClingScriptBlueprint& BP, bool bCompiled = false, const FString& Error = {});
	bool HasOpenMemberForm() const { return HasSignatureForm() || Adding != 0; }

private:
	friend class FClingScriptVariableDetails;
	friend class FClingClassDefaultsTest;
	friend class FClingScriptClassFilterTest;
	friend class FClingScriptSubclassTest;
	friend class FClingScriptViewsTest;
	friend class FClingDispatcherViewTest;
	friend class FClingTimelineInteractiveTest;
	friend class FClingScriptTimelineTest;
	friend class SClingScriptResults;
	friend class FClingScriptResultsTest;
	friend class FClingScriptReferencesTest;
	TWeakPtr<FTabManager> HostTabs;
	TSharedPtr<SClingScriptResults> CompilerPanel, ReferencePanel;
	TSharedRef<SClingScriptResults> ShowPanel(FName Tab);
	FReply FindReferences(bool bGlobal, FString Explicit = {});
	bool RevealResult(const ClingScriptReferences::FHit& Hit);
	bool RevealHere(const ClingScriptReferences::FHit& Hit);
	FReply NextError(int32 Step);
	bool StartDocumentCompile(bool bInteractive);
	friend class FClingMethodKindsViewTest;
	friend class FClingFragmentNavigation;
	friend class FClingScriptFieldsTest;
	friend class FClingScriptSignatureViewTest;
	friend class FClingScriptPairTest;
	friend class FClingScriptParentLoadTest;
	friend class FClingScriptWorkflowTest;
	friend class FClingScriptAssistTest;
	friend class FClingScriptInputTest;
	friend class FClingSlateKeysTest;
	friend class FClingScriptCodeViewsTest;
	friend class FClingInlineActorTest;
	friend class FClingScriptBasePageTest;
	friend class FClingMethodTabsTest;
	friend class FClingScriptAssetReferenceTest;
	friend class FClingScriptMCPTest;
	TMap<FName, FClingScriptAssetReference> FormAssets;
	bool CanInsertAsset() const;
	bool CanChangeAsset() const;
	FString AssetPickerPath(FName Key) const;
	FReply ReuseAsset(FName Key);
	FReply FindAssetUse(FName Key);
	bool InsertAsset(const FAssetData& Data, bool bLoad);
	bool InsertAssetExpression(FName Key, const FClingScriptAssetReference& Ref, bool bLoad);
	void SetAssetTarget(const FAssetData& Data, FName Key);
	TSharedRef<SWidget> MakeAssetMenu();
	TOptional<FTextLocation> AssetDropLocation(const FDragDropEvent& Event) const;
	enum class EView { Members, Text, Base };
	// Viewing an ancestor leaves the selected editor and its cursor alive.
	TSharedPtr<SBox> BaseArea;
	TSharedPtr<class SClingScriptBasePage> BasePage;
	void CloseBase();
	bool bNewCppVirtual = false;
	enum class ELevel { Source, Expanded, Worker };
	ELevel Level = ELevel::Source;
	TSharedPtr<SBox> TextArea;
	TSharedPtr<SClingCodeEditor> SourceEditor;
	FString PreviewText;
	TMap<FString, int32> BodyOffsets;
	FText ComponentTitle;
	FText ComponentDeclarations;
	bool bComponentsDirty = false;
	TSharedRef<SWidget> MakeComponentDeclarations();
	void RefreshComponentDeclarations();
	void BuildExpandedContext(FString& Before, FString& After) const;
	bool BuildPreview(ELevel Target, FClingMethodSource& Out, FString& Error) const;
	void SetLevel(ELevel Target);
	FReply RevealSource();
	void ResetPreview();
	enum { Variables = 1, Functions = 2, CppFunctions = 3, Dispatchers = 4 };

	void OpenDocument();
	void SwitchTo(EView Target);
	bool ReadDraft();
	TSharedPtr<SClingCodeEditor> ActiveEditor() const;
	void RefreshCompilerHint();
	FText CompilerHint;
	void BuildContext(FString& Before, FString& After) const;
	bool OnContextLocation(int32 Line, int32 Column);
	void ShowText();
	void ShowMembers();
	void ShowSelection();
	// One asset draft. Only the selected tab can edit it or answer context
	// requests. Inactive tabs retain the Slate editor's selection and undo.
	struct FMethodTab
	{
		FString Name;
		TSharedPtr<SClingCodeEditor> Editor;
		uint64 EditorId = 0;
	};
	TArray<FMethodTab> MethodTabs;
	TSharedPtr<class SScrollBox> TabStrip;
	uint64 NextEditorId = 0;
	TSharedRef<SWidget> MakeTabBar();
	TSharedRef<SWidget> MakeTabMenu();
	void RefreshTabs();
	int32 TabIndex(const FString& Name) const;
	bool IsActiveBody(uint64 EditorId) const;
	void OpenBody(const FClingScriptDocument::FMember& Member);
	bool ReadForNavigation();
	bool ProjectMemberEdit(const FString& Draft, const FClingScriptDocument::FMember& Edited,
		const FString& Value, bool bRemoveInitializer = false);
	FReply ActivateTab(FString Name);
	FReply CloseTab(FString Name);
	void CloseOtherTabs(bool bAll);
	FReply HandleTabKey(const FKeyEvent& Key);
	TSharedRef<SWidget> MakeDefaultValue(const FClingScriptDocument::FMember& Field);
	TSharedRef<SWidget> MakeVariableDetails(const FClingScriptDocument::FMember& Field);
	uint32 VariableSelection = 0;
	TWeakPtr<class FClingScriptVariableDetails> VariableDetails;
	void OnCodeChanged(const FText& Text);
	void OnFormBodyChanged(const FText& Text);
	using FSuggestion = TSharedPtr<FClingScriptSuggestion>;
	TSharedRef<SWidget> MakeAssistPanel();
	TSharedRef<SWidget> MakeEditorArea();
	FMargin GetSuggestionPlacement() const;
	TSharedRef<ITableRow> MakeCompletionRow(FSuggestion Item, const TSharedRef<STableViewBase>& Owner);
	TSharedRef<ITableRow> MakeSuggestionRow(FSuggestion Item, const TSharedRef<STableViewBase>& Owner);
	FReply ToggleBrowser();
	FReply FixIncludes();
	FReply HandleAssistKey(const FKeyEvent& Event);
	bool HasLanguageCompletion() const;
	bool ShowAssistPanel() const;
	void UseSuggestion(FSuggestion Item);
	void RefreshSuggestions();
	void DismissSuggestions();
	void QueueAssistance();
	void ResetAssistance();
	void DiscoverIncludes(const FString& Previous, const FString& Input);
	FString WithAssistedIncludes(FString Text) const;
	void SyncEditorIncludes();
	FClingScriptCatalog Catalog;
	TArray<FSuggestion> Suggestions;
	TSharedPtr<SListView<FSuggestion>> SuggestionList;
	TSharedPtr<SListView<FSuggestion>> BrowserList;
	TSharedPtr<class SOverlay> EditorOverlay;
	TSharedPtr<SBox> CallHint;
	TSharedPtr<SBox> CandidatePopup;
	TSharedPtr<SSearchBox> SymbolSearch;
	FString AssistedIncludes;
	FString PreviousFormBody;
	FString AssistNotice;
	TArray<FString> ChosenHeaders;
	TWeakPtr<SClingCodeEditor> SuggestedEditor;
	FTextLocation AssistLocation;
	bool bBrowser = false;
	bool bManualPick = false;
	bool bAssistQueued = false;
	bool bDismissQueuedPopup = false;
	bool bHadLanguageService = false;
	bool bAutoInclude = true;
	void UpdateSearch(const FText& Text);
	void JumpTo(int32 LineIndex, int32 Column);
	void Collect(FGraphActionListBuilderBase& Actions);
	TSharedRef<SWidget> MakeRow(FCreateWidgetForActionData* const Data);
	TSharedRef<SWidget> MakeSection(TSharedRef<SWidget> Row, int32 Section);
	TSharedRef<SWidget> OverrideMenu();
	void AddOverride(FClingMethodSignature Signature);
	void OnSelected(const TArray<TSharedPtr<FEdGraphSchemaAction>>& Actions, ESelectInfo::Type Cause);
	FReply BeginAdd(int32 Section);
	bool CanRemoveDispatcher(const FClingScriptDocument::FMember& Member) const;
	bool CanRemoveSelection() const;
	TSharedPtr<SWidget> OpenMemberMenu();
	FReply DeleteMember(bool bConfirm);
	FReply ChangeParent();
	FReply EditSignature(bool bNew);
	FReply EditDispatcher(bool bNew, bool bDuplicate);
	FReply ApplyDispatcher();
	bool HasSignatureForm() const { return MethodForm.IsValid() || DispatcherForm.IsValid(); }
	FReply CancelSignature();
	FReply AddMember();
	FReply Compile();
	FReply GoToError();
	FReply Revert();
	void SetStatus(const FText& Message, bool bFailure = false);
	bool PollCompile(float);
	void ShowCompileResult(bool bCompiled, const FString& Error);
	struct FPendingCompile;
	TSharedPtr<FPendingCompile> PendingCompile;
	bool CanEdit() const;
	void SelectInTree();

	TWeakObjectPtr<UClingScriptBlueprint> Asset;
	FClingScriptDocument Doc;
	FString ParentPrelude;
	FString Selected = TEXT("Evaluate");
	EView View = EView::Members;
	FText Status;
	bool bError = false;
	bool bCompileFailure = false;
	TMap<FString, FText> MethodErrors;
	TSharedRef<SWidget> MemberIcon(const FString& Name, const FSlateBrush* Icon, FSlateColor Color) const;
	int32 ErrorLine = 0;
	int32 ErrorColumn = 0;
	bool bUpdating = false;
	bool bEditing = false;
	bool bFinding = false;
	TSharedPtr<class SSearchBox> Search;
	int32 Adding = 0;
	TSharedPtr<FClingMethodParameter> FieldType;
	TSharedPtr<SBox> Content;
	TSharedPtr<SBox> Right;
	TSharedPtr<SBox> AddForm;
	TSharedPtr<SGraphActionMenu> Tree;
	TSharedPtr<SEditableTextBox> NewName;
	TSharedPtr<SClingMethodForm> MethodForm;
	TSharedPtr<SClingDispatcherForm> DispatcherForm;
	bool bNewMethod = false;
	TSharedPtr<class ISinglePropertyView> PropertyView;
	FString DefaultLiteral;
	TSharedPtr<SEditableTextBox> DefaultEditor;
	TSharedPtr<SClingCodeEditor> Code;
};
