#include "Asset/ClingScriptBlueprintEditor.h"

#include "ClingRuntime.h"
#include "ClingCompileTimeline.h"
#include "ClingScriptBlueprint.h"
#include "Asset/SClingScriptViews.h"
#include "Asset/SClingScriptResults.h"
#include "BlueprintEditorTabs.h"
#include "Editor.h"
#include "Framework/Commands/InputBindingManager.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "Framework/Docking/LayoutExtender.h"
#include "Framework/Docking/LayoutService.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "SKismetInspector.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Styling/AppStyle.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "Widgets/Docking/SDockTab.h"

const FName ClingScriptBlueprintSourceTabId(TEXT("ClingScriptBlueprint_Source"));

namespace ClingScriptClassDefaults
{
FText Label()
{
	// Use Kismet's localized label. Its command also changes selection in
	// the graph inspector, whereas our defaults tab coexists with the SCS.
	const auto Command = FInputBindingManager::Get().FindCommandInContext(TEXT("FullBlueprintEditor"), TEXT("EditClassDefaults"));
	return Command ? Command->GetLabel() : INVTEXT("Class Defaults");
}

TSharedRef<FExtender> Toolbar(const TSharedRef<FUICommandList>& Commands, TWeakPtr<FTabManager> Tabs)
{
	auto Extension = MakeShared<FExtender>();
	Extension->AddToolBarExtension("Asset", EExtensionHook::After, Commands,
		FToolBarExtensionDelegate::CreateLambda([Tabs](FToolBarBuilder& Builder)
		{
			Builder.AddToolBarButton(FUIAction(FExecuteAction::CreateLambda([Tabs]
			{
				if (const auto Host = Tabs.Pin()) Host->TryInvokeTab(FBlueprintEditorTabs::DefaultEditorID);
			})), TEXT("ClingClassDefaults"), Label(),
				NSLOCTEXT("ClingScriptViews", "OpenDefaults", "Edit this class's defaults, including inherited properties."),
				FSlateIcon(FAppStyle::GetAppStyleSetName(), "Kismet.Tabs.BlueprintDefaults"));
		}));
	return Extension;
}

// Keep the user's existing document and results stacks. Reserve a closed
// right-hand dock so the defaults view can open alongside the source.
static TSharedRef<FTabManager::FLayout> WithDefaults(const TSharedRef<FTabManager::FLayout>& Previous)
{
	const auto Saved = FLayoutSaveRestore::LoadFromConfig(GEditorLayoutIni, Previous);
	auto Layout = FTabManager::NewLayout("Standalone_ClingScriptBlueprint_Layout_Defaults_v1");
	const auto Primary = Saved->GetPrimaryArea().Pin();
	for (const auto& Area : Saved->GetAreas())
	{
		if (Primary ? Area != Primary : Area != Saved->GetAreas()[0])
		{
			Layout->AddArea(Area);
			continue;
		}
		auto Left = FTabManager::NewSplitter()->SetOrientation(Area->GetOrientation())->SetSizeCoefficient(.68f);
		for (const auto& Child : Area->GetChildNodes()) Left->Split(Child);
		Layout->AddArea(FTabManager::NewPrimaryArea()->SetOrientation(Orient_Horizontal)
			->Split(Left)
			->Split(FTabManager::NewStack()->SetSizeCoefficient(.32f)
				->AddTab(FBlueprintEditorTabs::DefaultEditorID, ETabState::ClosedTab)));
	}
	return Layout;
}
}

TSharedRef<FTabManager::FLayout> ClingScriptLayoutWithTimeline(const TSharedRef<FTabManager::FLayout>& Previous, FName Name)
{
	// An old saved layout supersedes changes to the default, so invoking a new
	// tab would open a floating window. Preserve splits and the foreground tab.
	// The toolkit loads the new name normally, respecting subsequent moves/closes.
	const auto Saved = FLayoutSaveRestore::LoadFromConfig(GEditorLayoutIni, Previous);
	auto Layout = FTabManager::NewLayout(Name);
	for (const auto& Area : Saved->GetAreas()) Layout->AddArea(Area);
	FLayoutExtender Extender;
	Extender.ExtendLayout(ClingScriptBlueprintSourceTabId, ELayoutExtensionPosition::After,
		FTabManager::FTab(ClingCompileTimeline::AssetTabId, ETabState::OpenedTab));
	Layout->ProcessExtensions(Extender);
	// Respect a timeline moved by the user. Wrap the existing primary layout
	// in a vertical split with a closed bottom stack, as in Blueprint editors.
	auto Current = FLayoutSaveRestore::LoadFromConfig(GEditorLayoutIni, Layout);
	auto WithResults = FTabManager::NewLayout(FName(*(Name.ToString() + TEXT("_Results_v1"))));
	const auto Primary = Current->GetPrimaryArea().Pin();
	for (const auto& Area : Current->GetAreas())
	{
		if (Primary ? Area != Primary : Area != Current->GetAreas()[0])
		{
			WithResults->AddArea(Area);
			continue;
		}
		auto Top = FTabManager::NewSplitter()->SetOrientation(Area->GetOrientation())->SetSizeCoefficient(.73f);
		for (const auto& Child : Area->GetChildNodes()) Top->Split(Child);
		WithResults->AddArea(FTabManager::NewPrimaryArea()->SetOrientation(Orient_Vertical)
			->Split(Top)
			->Split(FTabManager::NewStack()->SetSizeCoefficient(.27f)
				->AddTab(ClingScriptResults::Compiler, ETabState::ClosedTab)
				->AddTab(ClingScriptResults::References, ETabState::ClosedTab)));
	}
	return WithResults;
}

void FClingScriptBlueprintEditor::InitEditor(const EToolkitMode::Type Mode, const TSharedPtr<IToolkitHost>& EditWithinLevelEditor, UClingScriptBlueprint* InBlueprint)
{
	BlueprintAsset = InBlueprint;

	auto Documents = FTabManager::NewStack()->AddTab(ClingScriptBlueprintSourceTabId, ETabState::OpenedTab);
	TSharedRef<FTabManager::FLayout> StandaloneLayout = FTabManager::NewLayout("Standalone_ClingScriptBlueprint_Layout")
	->AddArea
	(
		FTabManager::NewPrimaryArea()
		->SetOrientation(Orient_Vertical)
		->Split
		(
			Documents->SetForegroundTab(ClingScriptBlueprintSourceTabId)
		)
	);

	if (BlueprintAsset->bNativeMethod)
	{
		StandaloneLayout = ClingScriptClassDefaults::WithDefaults(
			ClingScriptLayoutWithTimeline(StandaloneLayout, TEXT("Standalone_ClingScriptBlueprint_Layout_v2")));
		BlueprintAsset->OnCompiled().AddSP(this, &FClingScriptBlueprintEditor::RefreshDefaults);
	}
	FAssetEditorToolkit::InitAssetEditor(Mode, EditWithinLevelEditor, TEXT("ClingScriptBlueprintEditor"), StandaloneLayout, true, true, InBlueprint);
	if (BlueprintAsset->bNativeMethod)
	{
		AddToolbarExtender(ClingScriptClassDefaults::Toolbar(GetToolkitCommands(), GetTabManager()));
		RegenerateMenusAndToolbars();
	}
}

FName FClingScriptBlueprintEditor::GetToolkitFName() const
{
	return FName("ClingScriptBlueprintEditor");
}

FText FClingScriptBlueprintEditor::GetBaseToolkitName() const
{
	return INVTEXT("Cling Script Blueprint Editor");
}

FString FClingScriptBlueprintEditor::GetWorldCentricTabPrefix() const
{
	return TEXT("ClingScriptBlueprint");
}

FLinearColor FClingScriptBlueprintEditor::GetWorldCentricTabColorScale() const
{
	return FLinearColor::White;
}

void FClingScriptBlueprintEditor::RegisterTabSpawners(const TSharedRef<FTabManager>& InTabManager)
{
	WorkspaceMenuCategory = InTabManager->AddLocalWorkspaceMenuCategory(INVTEXT("Cling Script Blueprint Editor"));

	FAssetEditorToolkit::RegisterTabSpawners(InTabManager);

	InTabManager->RegisterTabSpawner(ClingScriptBlueprintSourceTabId, FOnSpawnTab::CreateSP(this, &FClingScriptBlueprintEditor::SpawnTab_Source))
		.SetDisplayName(INVTEXT("Source"))
		.SetGroup(WorkspaceMenuCategory.ToSharedRef());
	if (BlueprintAsset && BlueprintAsset->bNativeMethod)
	{
		InTabManager->RegisterTabSpawner(FBlueprintEditorTabs::DefaultEditorID, FOnSpawnTab::CreateSP(this, &FClingScriptBlueprintEditor::SpawnTab_Defaults))
			.SetDisplayName(ClingScriptClassDefaults::Label())
			.SetIcon(FSlateIcon(FAppStyle::GetAppStyleSetName(), "Kismet.Tabs.BlueprintDefaults"))
			.SetGroup(WorkspaceMenuCategory.ToSharedRef());
		InTabManager->RegisterTabSpawner(ClingCompileTimeline::AssetTabId, FOnSpawnTab::CreateSPLambda(this, [this](const FSpawnTabArgs&)
		{
			return SNew(SDockTab).TabRole(ETabRole::PanelTab)[ClingCompileTimeline::ForAsset(BlueprintAsset)];
		}))
			.SetDisplayName(ClingCompileTimeline::Title())
			.SetTooltipText(ClingCompileTimeline::AssetTooltip())
			.SetIcon(FSlateIcon(FAppStyle::GetAppStyleSetName(), "Profiler.Tab"))
			.SetGroup(WorkspaceMenuCategory.ToSharedRef());
		for (const FName Id : {ClingScriptResults::Compiler, ClingScriptResults::References})
		{
			InTabManager->RegisterTabSpawner(Id, FOnSpawnTab::CreateSPLambda(this, [this, Id](const FSpawnTabArgs&)
			{
				if (!MethodViews) MethodViews = SNew(SClingScriptViews, BlueprintAsset).TimelineHost(GetTabManager());
				return SNew(SDockTab).TabRole(ETabRole::PanelTab)[MethodViews->ResultPanel(Id)];
			}))
				.SetDisplayName(ClingScriptResults::Title(Id))
				.SetIcon(FSlateIcon(FAppStyle::GetAppStyleSetName(), Id == ClingScriptResults::Compiler ? "Kismet.Tabs.CompilerResults" : "Kismet.Tabs.FindResults"))
				.SetGroup(WorkspaceMenuCategory.ToSharedRef());
		}
	}
}

void FClingScriptBlueprintEditor::UnregisterTabSpawners(const TSharedRef<FTabManager>& InTabManager)
{
	FAssetEditorToolkit::UnregisterTabSpawners(InTabManager);
	InTabManager->UnregisterTabSpawner(ClingScriptBlueprintSourceTabId);
	InTabManager->UnregisterTabSpawner(FBlueprintEditorTabs::DefaultEditorID);
	InTabManager->UnregisterTabSpawner(ClingCompileTimeline::AssetTabId);
	InTabManager->UnregisterTabSpawner(ClingScriptResults::Compiler);
	InTabManager->UnregisterTabSpawner(ClingScriptResults::References);
}

void FClingScriptBlueprintEditor::RefreshDefaults(UBlueprint* Blueprint)
{
	if (auto Inspector = DefaultsInspector.Pin())
	{
		UObject* CDO = Blueprint && Blueprint->GeneratedClass ? Blueprint->GeneratedClass->GetDefaultObject() : nullptr;
		SKismetInspector::FShowDetailsOptions Options(FText::GetEmpty(), true);
		Options.bShowComponents = false;
		Inspector->ShowDetailsForSingleObject(CDO, Options);
	}
}

TSharedRef<SDockTab> FClingScriptBlueprintEditor::SpawnTab_Defaults(const FSpawnTabArgs&)
{
	const auto Inspector = SNew(SKismetInspector)
		.SetNotifyHook(false)
		.ShowSectionSelector(true)
		.IsPropertyEditingEnabledDelegate(FIsPropertyEditingEnabled::CreateLambda([Weak = MakeWeakObjectPtr(BlueprintAsset)]
		{
			return Weak.IsValid() && !Weak->bBeingCompiled && GEditor && !GEditor->PlayWorld;
		}))
		.OnFinishedChangingProperties(FOnFinishedChangingProperties::FDelegate::CreateSPLambda(this, [this](const FPropertyChangedEvent& Event)
		{
			if (BlueprintAsset && !BlueprintAsset->bBeingCompiled && Event.ChangeType != EPropertyChangeType::Interactive)
				FBlueprintEditorUtils::MarkBlueprintAsModified(BlueprintAsset, Event);
		}));
	DefaultsInspector = Inspector;
	const auto Tab = SNew(SDockTab).TabRole(ETabRole::PanelTab)[Inspector];
	Inspector->SetOwnerTab(Tab);
	RefreshDefaults(BlueprintAsset);
	return Tab;
}

TSharedRef<SDockTab> FClingScriptBlueprintEditor::SpawnTab_Source(const FSpawnTabArgs& Args)
{
	if (BlueprintAsset && BlueprintAsset->bNativeMethod)
	{
		if (!MethodViews) MethodViews = SNew(SClingScriptViews, BlueprintAsset).TimelineHost(GetTabManager());
		return SNew(SDockTab)[MethodViews.ToSharedRef()];
	}
	return SNew(SDockTab)
	[
		SAssignNew(SourceEditor, SClingCodeEditor)
		.DocumentKey(GetPathNameSafe(BlueprintAsset))
		.BuildContext_Lambda([](FString& Before, FString&) { Before = TEXT("#include \"CoreMinimal.h\"\n"); })
		.Text(BlueprintAsset ? FText::FromString(BlueprintAsset->SourceCode) : FText::GetEmpty())
		.OnTextChanged(this, &FClingScriptBlueprintEditor::HandleSourceChanged)
	];
}

void FClingScriptBlueprintEditor::HandleSourceChanged(const FText& NewText)
{
	if (!BlueprintAsset)
	{
		return;
	}

	BlueprintAsset->Modify();
	BlueprintAsset->SourceCode = NewText.ToString();
	BlueprintAsset->MarkPackageDirty();
}

void FClingScriptBlueprintEditor::SaveAsset_Execute()
{
	if (BlueprintAsset && BlueprintAsset->bNativeMethod)
	{
		FAssetEditorToolkit::SaveAsset_Execute();
		return;
	}
	UPackage* Package = BlueprintAsset ? BlueprintAsset->GetOutermost() : nullptr;
	const FDelegateHandle Saved = UPackage::PackageSavedWithContextEvent.AddLambda(
		[this, Package](const FString& Filename, UPackage* SavedPackage, FObjectPostSaveContext Context)
		{
			if (IsInGameThread() && Package && SavedPackage == Package && !Context.IsProceduralSave() &&
				BlueprintAsset && BlueprintAsset->GetOutermost() == Package)
			{
				FClingRuntimeModule::Get().SubmitSavedScriptAsset(Package->GetName(), BlueprintAsset->SourceCode, Filename);
			}
		});
	FAssetEditorToolkit::SaveAsset_Execute();
	UPackage::PackageSavedWithContextEvent.Remove(Saved);
}
