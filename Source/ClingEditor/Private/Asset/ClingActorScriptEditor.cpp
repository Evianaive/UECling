#include "Asset/ClingActorScriptEditor.h"

#include "Asset/ClingTypedScriptEditor.h"
#include "BlueprintEditorModes.h"
#include "BlueprintEditorTabs.h"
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
const FName MenuOwner(TEXT("UECling.ActorComponents"));

class FComponentUI final : public ISCSEditorUICustomization
{
public:
	bool HideBlueprintButtons(TArrayView<UObject*>) const override { return true; }
};

class FSharedSourceTab final : public FWorkflowTabFactory
{
public:
	explicit FSharedSourceTab(const TSharedRef<FClingActorScriptEditor>& Editor)
		: FWorkflowTabFactory(SourceTab, Editor)
	{
		bIsSingleton = true;
		TabRole = ETabRole::DocumentTab;
		TabLabel = LOCTEXT("SharedCpp", "Shared C++");
		TabIcon = FSlateIcon(FAppStyle::GetAppStyleSetName(), "ClassIcon.Class");
		ViewMenuDescription = TabLabel;
		ViewMenuTooltip = LOCTEXT("SharedCppHint", "Edit the C++ parent used by all its configuration assets.");
	}

	TSharedRef<SWidget> CreateTabBody(const FWorkflowTabSpawnInfo&) const override
	{
		return StaticCastSharedPtr<FClingActorScriptEditor>(HostingApp.Pin())->GetSourcePane().CreateSourceView();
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
		TabLabel = LOCTEXT("Defaults", "Asset Defaults");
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
		BlueprintComponentsTabFactories.RegisterFactory(MakeShared<FSharedSourceTab>(Editor));
		TabLayout = FTabManager::NewLayout(TEXT("ClingActorScript_Components_v1"))
			->AddArea(FTabManager::NewPrimaryArea()->SetOrientation(Orient_Horizontal)
				->Split(FTabManager::NewStack()->SetSizeCoefficient(0.19f)
					->AddTab(FBlueprintEditorTabs::ConstructionScriptEditorID, ETabState::OpenedTab))
				->Split(FTabManager::NewStack()->SetSizeCoefficient(0.55f)
					->AddTab(FBlueprintEditorTabs::SCSViewportID, ETabState::OpenedTab)
					->AddTab(SourceTab, ETabState::OpenedTab)
					->SetForegroundTab(FBlueprintEditorTabs::SCSViewportID))
				->Split(FTabManager::NewStack()->SetSizeCoefficient(0.26f)
					->AddTab(FBlueprintEditorTabs::DetailsID, ETabState::OpenedTab)
					->AddTab(FBlueprintEditorTabs::DefaultEditorID, ETabState::OpenedTab)
					->SetForegroundTab(FBlueprintEditorTabs::DetailsID)));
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
	return !Asset.NativeScriptHeader.IsEmpty() && Asset.ParentClass && Asset.ParentClass->IsChildOf<AActor>() &&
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
	Pane = MakeShared<FClingScriptSourcePane>();
	Pane->Init(nullptr, Asset, FSimpleDelegate::CreateSPLambda(this, [this] { FBlueprintEditor::SaveAsset_Execute(); }));
	// Keep the standard asset menu. FBlueprintEditor's full menu contains
	// graph commands and is shared between all editors with the same name.
	if (!UToolMenus::Get()->IsMenuRegistered(GetToolMenuName()))
	{
		UToolMenus::Get()->RegisterMenu(GetToolMenuName(), TEXT("MainFrame.MainMenu"));
	}
	InitBlueprintEditor(Mode, Host, {Asset}, true, MakeShared<ClingActorEditor::FComponentUI>());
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
}

void FClingActorScriptEditor::RegisterApplicationModes(const TArray<UBlueprint*>&, bool, bool)
{
	ClingActorEditor::HideEventButtons(GetInspector());
	ClingActorEditor::HideEventButtons(GetDefaultEditor());
	const FName Mode = FBlueprintEditorApplicationModes::BlueprintComponentsMode;
	// Keep UE's compile button but omit Class Settings (reparent, interfaces).
	// The parent is fixed by the source header recorded on this configuration.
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
	// A restored layout may have Asset Defaults on top of Details. Only
	// surface an existing inspector on component selection, never on root
	// selection or when the user has explicitly closed the Details tab.
	if (SelectedNodes.ContainsByPredicate([](const auto& Node) { return Node && Node->GetComponentTemplate(); }))
	{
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
	Pane->SaveEditedAsset();
}

bool FClingActorScriptEditor::OnRequestClose(EAssetEditorCloseReason Reason)
{
	return Pane->ConfirmClose() && FBlueprintEditor::OnRequestClose(Reason);
}

#undef LOCTEXT_NAMESPACE
