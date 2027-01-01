#include "Asset/ClingActorScriptEditor.h"

#include "Asset/ClingComponentPicker.h"
#include "Asset/ClingScriptBlueprintEditor.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingTypedScriptEditor.h"
#include "Asset/SClingScriptViews.h"
#include "Asset/SClingScriptResults.h"
#include "BlueprintEditorModes.h"
#include "BlueprintEditorTabs.h"
#include "ClingCompileTimeline.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptBlueprint.h"
#include "EdGraph/EdGraph.h"
#include "EdGraph/EdGraphNode.h"
#include "Framework/Commands/InputBindingManager.h"
#include "GameFramework/Actor.h"
#include "IDetailsView.h"
#include "ISCSEditorUICustomization.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "SBlueprintEditorToolbar.h"
#include "SKismetInspector.h"
#include "SSubobjectEditor.h"
#include "SubobjectEditorMenuContext.h"
#include "ToolMenus.h"
#include "Widgets/Docking/SDockTab.h"
#include "WorkflowOrientedApp/WorkflowTabFactory.h"

#define LOCTEXT_NAMESPACE "ClingActorScriptEditor"

namespace ClingActorEditor
{
const FName SourceTab(TEXT("ClingActorSharedSource"));
const FName PropertiesTab(TEXT("ClingScriptParentProperties"));
const FName MenuOwner(TEXT("UECling.ActorComponents"));

class FComponentUI final : public ISCSEditorUICustomization
{
public:
	bool HideBlueprintButtons(TArrayView<UObject*>) const override { return true; }

	// A direct engine exit can tear down editor subsystems before Slate
	// releases an open component tree. It must not rebuild from a dead
	// USubobjectDataSubsystem during the final selection change.
	bool OverrideDesiredVisibility(const UE::Editor::FSubobjectEditorContext&, EVisibility& Out) const override
	{
		if (!IsEngineExitRequested()) return false;
		Out = EVisibility::Collapsed;
		return true;
	}
};

class FActorSourceTab final : public FWorkflowTabFactory
{
public:
	explicit FActorSourceTab(const TSharedRef<FClingActorScriptEditor>& Editor)
		: FWorkflowTabFactory(Editor->IsInlineScript() ? ClingScriptBlueprintSourceTabId : SourceTab, Editor)
	{
		bIsSingleton = true;
		TabRole = ETabRole::DocumentTab;
		TabLabel = Editor->IsInlineScript() ? LOCTEXT("InlineCpp", "C++ Script") : LOCTEXT("SharedCpp", "Shared C++");
		TabIcon = FSlateIcon(FAppStyle::GetAppStyleSetName(), "ClassIcon.Class");
		ViewMenuDescription = TabLabel;
		ViewMenuTooltip = Editor->IsInlineScript()
			? LOCTEXT("InlineCppHint", "Edit this Actor's fields, functions and C++ source.")
			: LOCTEXT("SharedCppHint", "Edit the C++ parent used by all its configuration assets.");
	}

	TSharedRef<SWidget> CreateTabBody(const FWorkflowTabSpawnInfo&) const override
	{
		return StaticCastSharedPtr<FClingActorScriptEditor>(HostingApp.Pin())->CreateSourceView();
	}
};

class FCompileTimelineTab final : public FWorkflowTabFactory
{
public:
	explicit FCompileTimelineTab(const TSharedRef<FClingActorScriptEditor>& Editor)
		: FWorkflowTabFactory(ClingCompileTimeline::AssetTabId, Editor)
	{
		bIsSingleton = true;
		TabLabel = ClingCompileTimeline::Title();
		TabIcon = FSlateIcon(FAppStyle::GetAppStyleSetName(), "Profiler.Tab");
		ViewMenuDescription = TabLabel;
		ViewMenuTooltip = ClingCompileTimeline::AssetTooltip();
	}

	TSharedRef<SWidget> CreateTabBody(const FWorkflowTabSpawnInfo&) const override
	{
		const auto Editor = StaticCastSharedPtr<FClingActorScriptEditor>(HostingApp.Pin());
		return ClingCompileTimeline::ForAsset(Cast<UClingScriptBlueprint>(Editor->GetBlueprintObj()));
	}
};

class FScriptResultsTab final : public FWorkflowTabFactory
{
	const FName Id;
public:
	FScriptResultsTab(const TSharedRef<FClingActorScriptEditor>& Editor, FName InId)
		: FWorkflowTabFactory(InId, Editor), Id(InId)
	{
		bIsSingleton = true;
		ViewMenuDescription = TabLabel = ClingScriptResults::Title(Id);
		TabIcon = FSlateIcon(FAppStyle::GetAppStyleSetName(), Id == ClingScriptResults::Compiler ? "Kismet.Tabs.CompilerResults" : "Kismet.Tabs.FindResults");
	}

	TSharedRef<SWidget> CreateTabBody(const FWorkflowTabSpawnInfo&) const override
	{
		auto Editor = StaticCastSharedPtr<FClingActorScriptEditor>(HostingApp.Pin());
		return StaticCastSharedRef<SClingScriptViews>(Editor->CreateSourceView())->ResultPanel(Id);
	}
};

class FParentPropertiesTab final : public FWorkflowTabFactory
{
public:
	explicit FParentPropertiesTab(const TSharedRef<FClingActorScriptEditor>& Editor)
		: FWorkflowTabFactory(PropertiesTab, Editor)
	{
		bIsSingleton = true;
		TabLabel = LOCTEXT("ParentFields", "C++ Fields");
		TabIcon = FSlateIcon(FAppStyle::GetAppStyleSetName(), "Kismet.Tabs.Variables");
		ViewMenuDescription = TabLabel;
		ViewMenuTooltip = LOCTEXT("FieldsHint", "Edit the parent header shared by all configurations.");
	}

	TSharedRef<SWidget> CreateTabBody(const FWorkflowTabSpawnInfo&) const override
	{
		auto Host = StaticCastSharedPtr<FClingActorScriptEditor>(HostingApp.Pin());
		return Host->GetSourcePane().CreatePropertyView(FSimpleDelegate::CreateSPLambda(Host.Get(),
			[Weak = HostingApp] { if (auto Editor = Weak.Pin()) Editor->GetTabManager()->TryInvokeTab(SourceTab); }));
	}
};

// The stock Defaults tab can offer to reopen the full graph editor. Use the
// same native property inspector, without that extra entry point.
class FAssetDefaultsTab final : public FWorkflowTabFactory
{
public:
	explicit FAssetDefaultsTab(const TSharedRef<FClingActorScriptEditor>& Editor)
		: FWorkflowTabFactory(FBlueprintEditorTabs::DefaultEditorID, Editor)
	{
		bIsSingleton = true;
		TabLabel = Editor->IsInlineScript() ? ClingScriptClassDefaults::Label() : LOCTEXT("Defaults", "Asset Defaults");
		TabIcon = FSlateIcon(FAppStyle::GetAppStyleSetName(), "Kismet.Tabs.BlueprintDefaults");
		ViewMenuDescription = TabLabel;
		ViewMenuTooltip = LOCTEXT("DefaultsHint", "Edit defaults for this asset only.");
	}

	TSharedRef<SWidget> CreateTabBody(const FWorkflowTabSpawnInfo&) const override
	{
		return StaticCastSharedPtr<FBlueprintEditor>(HostingApp.Pin())->GetDefaultEditor();
	}
};

class FActorMode final : public FBlueprintComponentsApplicationMode
{
public:
	explicit FActorMode(const TSharedRef<FClingActorScriptEditor>& Editor)
		: FBlueprintComponentsApplicationMode(Editor)
	{
		BlueprintComponentsTabFactories.UnregisterFactory(FBlueprintEditorTabs::FindResultsID);
		BlueprintComponentsTabFactories.UnregisterFactory(FBlueprintEditorTabs::DefaultEditorID);
		BlueprintComponentsTabFactories.RegisterFactory(MakeShared<FAssetDefaultsTab>(Editor));
		BlueprintComponentsTabFactories.RegisterFactory(MakeShared<FActorSourceTab>(Editor));
		const bool bInline = Editor->IsInlineScript();
		auto Components = FTabManager::NewStack()->SetSizeCoefficient(bInline ? 0.18f : 0.23f)
			->AddTab(FBlueprintEditorTabs::ConstructionScriptEditorID, ETabState::OpenedTab);
		if (!bInline)
		{
			BlueprintComponentsTabFactories.RegisterFactory(MakeShared<FParentPropertiesTab>(Editor));
			Components->AddTab(PropertiesTab, ETabState::OpenedTab);
		}
		// Keep saved layouts independent. An inline document has no parent header tab.
		auto Documents = FTabManager::NewStack()->SetSizeCoefficient(bInline ? 0.60f : 0.52f)
			->AddTab(FBlueprintEditorTabs::SCSViewportID, ETabState::OpenedTab)
			->AddTab(bInline ? ClingScriptBlueprintSourceTabId : SourceTab, ETabState::OpenedTab);
		if (bInline)
		{
			BlueprintComponentsTabFactories.RegisterFactory(MakeShared<FCompileTimelineTab>(Editor));
			BlueprintComponentsTabFactories.RegisterFactory(MakeShared<FScriptResultsTab>(Editor, ClingScriptResults::Compiler));
			BlueprintComponentsTabFactories.RegisterFactory(MakeShared<FScriptResultsTab>(Editor, ClingScriptResults::References));
		}
		TabLayout = FTabManager::NewLayout(bInline ? TEXT("ClingActorInline_Components_v1") : TEXT("ClingActorScript_Components_v3"))
			->AddArea(FTabManager::NewPrimaryArea()->SetOrientation(Orient_Horizontal)
				->Split(Components->SetForegroundTab(FBlueprintEditorTabs::ConstructionScriptEditorID))
				->Split(Documents->SetForegroundTab(FBlueprintEditorTabs::SCSViewportID))
				->Split(FTabManager::NewStack()->SetSizeCoefficient(bInline ? 0.22f : 0.25f)
					->AddTab(FBlueprintEditorTabs::DetailsID, ETabState::OpenedTab)
					->AddTab(FBlueprintEditorTabs::DefaultEditorID, ETabState::OpenedTab)
					->SetForegroundTab(FBlueprintEditorTabs::DetailsID)));
		if (bInline)
			TabLayout = ClingScriptLayoutWithTimeline(TabLayout.ToSharedRef(), TEXT("ClingActorInline_Components_v2"));
	}
};

void HideEventButtons(const TSharedRef<SKismetInspector>& Inspector)
{
	const auto Details = Inspector->GetPropertyView();
	const FIsCustomRowVisible Previous = Details->GetIsCustomRowVisibleDelegate();
	Details->SetIsCustomRowVisibleDelegate(FIsCustomRowVisible::CreateLambda([Previous](FName Row, FName Category)
	{
		return Category != TEXT("Events") && (!Previous.IsBound() || Previous.Execute(Row, Category));
	}));
}
}

bool FClingActorScriptEditor::Supports(const UClingScriptBlueprint& Asset)
{
	// Legacy full-source assets still need their submit-on-save editor.
	return (Asset.bNativeMethod || !Asset.NativeScriptHeader.IsEmpty()) &&
		Asset.ParentClass && Asset.ParentClass->IsChildOf<AActor>() &&
		Asset.GeneratedClass && Asset.GeneratedClass->ClassGeneratedBy == &Asset &&
		Asset.GeneratedClass->GetSuperClass() == Asset.ParentClass && FBlueprintEditorUtils::DoesSupportComponents(&Asset);
}

void FClingActorScriptEditor::RegisterComponentMenu()
{
	if (!UToolMenus::IsToolMenuUIEnabled()) return;
	FToolMenuOwnerScoped Owner(ClingActorEditor::MenuOwner);
	UToolMenu* Menu = UToolMenus::Get()->ExtendMenu(TEXT("Kismet.SubobjectEditorContextMenu"));
	Menu->AddDynamicSection(TEXT("ClingScriptComponentActions"), FNewToolMenuDelegate::CreateLambda([](UToolMenu* Generated)
	{
		const auto* Context = Generated->FindContext<USubobjectEditorMenuContext>();
		const auto Tree = Context ? Context->SubobjectEditor.Pin() : nullptr;
		const auto* Asset = Tree ? Cast<UClingScriptBlueprint>(Tree->GetBlueprint()) : nullptr;
		if (Asset && Supports(*Asset))
		{
			// This UE 5.9 section contains only graph actions (Find References,
			// Add Event). Set visibility on this generated menu, not the template.
			Generated->AddSection(TEXT("BlueprintSCS")).Visibility = TAttribute<bool>(false);
		}
	}));
}

void FClingActorScriptEditor::UnregisterComponentMenu()
{
	UToolMenus::UnregisterOwner(ClingActorEditor::MenuOwner);
}

void FClingActorScriptEditor::Init(EToolkitMode::Type Mode, const TSharedPtr<IToolkitHost>& Host, UClingScriptBlueprint* Asset)
{
	check(Asset && Supports(*Asset));
	if (!Asset->NativeScriptHeader.IsEmpty())
	{
		Pane = MakeShared<FClingScriptSourcePane>();
		Pane->Init(nullptr, Asset, FSimpleDelegate::CreateSPLambda(this, [this] { FBlueprintEditor::SaveAsset_Execute(); }));
	}
	// Keep the standard asset menu. FBlueprintEditor's full menu contains
	// graph commands and is shared between all editors with the same name.
	if (!UToolMenus::Get()->IsMenuRegistered(GetToolMenuName()))
	{
		UToolMenus::Get()->RegisterMenu(GetToolMenuName(), TEXT("MainFrame.MainMenu"));
	}
	InitBlueprintEditor(Mode, Host, {Asset}, true, MakeShared<ClingActorEditor::FComponentUI>());
	if (Pane) Pane->OnParentChanged.BindSP(this, &FClingActorScriptEditor::RefreshScriptDefaults);
	// The stock editor binds keyboard actions independently of tab visibility.
	// Use the public binding registry, leave normal Blueprint editors untouched.
	for (FName Name : {FName("AddNewVariable"), FName("AddNewLocalVariable"), FName("AddNewFunction"),
		FName("AddNewMacroDeclaration"), FName("AddNewEventGraph"), FName("AddNewDelegate"),
		FName("ReparentBlueprint"), FName("FindInBlueprint"), FName("FindInBlueprints")})
	{
		if (const auto Command = FInputBindingManager::Get().FindCommandInContext(TEXT("BlueprintEditor"), Name))
			ToolkitCommands->UnmapAction(Command);
	}
	StartEditingDefaults(false, true);
	if (IsInlineScript())
	{
		AddToolbarExtender(ClingScriptClassDefaults::Toolbar(GetToolkitCommands(), GetTabManager()));
		RegenerateMenusAndToolbars();
	}
	if (Pane) ClingFileScripts::OnActiveClassChanged().AddSP(this, &FClingActorScriptEditor::RefreshScriptDefaults);
}

TSharedRef<SWidget> FClingActorScriptEditor::CreateSourceView()
{
	if (Pane) return Pane->CreateSourceView();
	if (!MethodViews)
		MethodViews = SNew(SClingScriptViews, CastChecked<UClingScriptBlueprint>(GetBlueprintObj()))
			.TimelineHost(GetTabManager());
	return MethodViews.ToSharedRef();
}

TSharedPtr<SClingScriptViews> FClingActorScriptEditor::OpenInlineSource()
{
	if (IsInlineScript() && GetTabManager()->TryInvokeTab(ClingScriptBlueprintSourceTabId))
		return MethodViews;
	return nullptr;
}

void FClingActorScriptEditor::Compile()
{
	// The stock toolbar must not report a successful compile of the previous
	// graphs while an inline C++ draft is pending. Surface errors in that tab.
	const auto* BP = Cast<UClingScriptBlueprint>(GetBlueprintObj());
	if (IsInlineScript() && BP && (BP->bHasMethodDraft || !BP->HasCompiledMethod() ||
		FClingScriptDocument::ComponentFieldsChanged(*BP) ||
		(MethodViews && MethodViews->HasOpenMemberForm())))
	{
		if (!MethodViews) OpenInlineSource();
		if (MethodViews && !MethodViews->CompileDocument()) OpenInlineSource();
		return;
	}
	FBlueprintEditor::Compile();
}

void FClingActorScriptEditor::RefreshScriptDefaults()
{
	const UBlueprint* BP = GetBlueprintObj();
	if (!IsValid(BP) || !BP->ParentClass || !BP->GeneratedClass || BP->GeneratedClass->GetSuperClass() != BP->ParentClass)
		return;
	// UE keys an inspector customization by UStruct identity. Reinstancing
	// gives us a different class at the same path. Bind the new layout before
	// asking the inspector to rebuild, without changing component selection.
	const auto DefaultsInspector = GetDefaultEditor();
	const auto Details = DefaultsInspector->GetPropertyView();
	if (!Details) return;
	if (PickerParent.Get() != BP->ParentClass)
	{
		if (UClass* Prior = PickerParent.Get()) Details->UnregisterInstancedCustomPropertyLayout(Prior);
		PickerParent = BP->ParentClass;
		SClingComponentPicker::Install(Details.ToSharedRef(), PickerParent.Get());
	}
	else if (Details->GetSelectedObjects().Contains(BP->GeneratedClass->GetDefaultObject())) return;
	DefaultsInspector->ShowDetailsForSingleObject(BP->GeneratedClass->GetDefaultObject(),
		SKismetInspector::FShowDetailsOptions(FText::GetEmpty(), true));
}

void FClingActorScriptEditor::RegisterApplicationModes(const TArray<UBlueprint*>&, bool, bool)
{
	ClingActorEditor::HideEventButtons(GetInspector());
	ClingActorEditor::HideEventButtons(GetDefaultEditor());
	if (const UBlueprint* BP = GetBlueprintObj(); Pane && BP)
	{
		PickerParent = BP->ParentClass;
		SClingComponentPicker::Install(GetDefaultEditor()->GetPropertyView().ToSharedRef(), BP->ParentClass);
	}
	const FName Mode = FBlueprintEditorApplicationModes::BlueprintComponentsMode;
	// The source tab handles reparenting together with the document or recorded header.
	// Do not expose the stock Class Settings command that changes only the UClass.
	if (auto* ModeToolbar = RegisterModeToolbarIfUnregistered(Mode))
		GetToolbarBuilder()->AddCompileToolbar(ModeToolbar);
	AddApplicationMode(Mode, MakeShared<ClingActorEditor::FActorMode>(SharedThis(this)));
	// UE 5.9's component mode normally follows a mode that has suspended
	// preview. PostActivateMode removes that override, even on first entry.
	EnableSubobjectPreview(false);
	SetCurrentMode(Mode);
}

void FClingActorScriptEditor::SetCurrentMode(FName NewMode)
{
	if (NewMode == FBlueprintEditorApplicationModes::BlueprintComponentsMode)
	{
		FBlueprintEditor::SetCurrentMode(NewMode);
	}
}

void FClingActorScriptEditor::OnSelectionUpdated(const TArray<TSharedPtr<FSubobjectEditorTreeNode>>& SelectedNodes)
{
	FBlueprintEditor::OnSelectionUpdated(SelectedNodes);
	// A restored layout may have either of the authoring tabs in front.
	// Reveal the selection without reopening explicitly closed panels or
	// switching away from code when a preview rebuild reselects the root.
	if (SelectedNodes.ContainsByPredicate([](const auto& Node) { return Node && Node->GetComponentTemplate(); }))
	{
		if (auto Tabs = GetTabManager())
		{
			auto View = Tabs->FindExistingLiveTab(FBlueprintEditorTabs::SCSViewportID);
			auto Tree = Tabs->FindExistingLiveTab(FBlueprintEditorTabs::ConstructionScriptEditorID);
			if (View && View->IsForeground() && Tree && !Tree->IsForeground())
				Tree->ActivateInParent(ETabActivationCause::SetDirectly);
		}
		const auto Details = GetInspector()->GetOwnerTab();
		if (Details && !Details->IsForeground())
			Details->ActivateInParent(ETabActivationCause::SetDirectly);
	}
}

void FClingActorScriptEditor::JumpToHyperlink(const UObject* Reference, bool bRequestRename)
{
	if (Reference && !Reference->IsA<UEdGraph>() && !Reference->IsA<UEdGraphNode>())
	{
		FBlueprintEditor::JumpToHyperlink(Reference, bRequestRename);
	}
}

FName FClingActorScriptEditor::GetToolkitFName() const
{
	return TEXT("ClingActorScriptEditor");
}

FText FClingActorScriptEditor::GetBaseToolkitName() const
{
	return LOCTEXT("ActorEditor", "Cling Script Blueprint");
}

void FClingActorScriptEditor::SaveAsset_Execute()
{
	if (Pane) Pane->SaveEditedAsset();
	else FBlueprintEditor::SaveAsset_Execute();
}

bool FClingActorScriptEditor::OnRequestClose(EAssetEditorCloseReason Reason)
{
	return (!Pane || Pane->ConfirmClose()) && FBlueprintEditor::OnRequestClose(Reason);
}

#undef LOCTEXT_NAMESPACE
