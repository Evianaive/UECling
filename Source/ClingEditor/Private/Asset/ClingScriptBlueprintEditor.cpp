#include "Asset/ClingScriptBlueprintEditor.h"

#include "ClingRuntime.h"
#include "ClingCompileTimeline.h"
#include "ClingScriptBlueprint.h"
#include "Asset/SClingScriptViews.h"
#include "Asset/SClingScriptResults.h"
#include "Framework/Docking/LayoutExtender.h"
#include "Framework/Docking/LayoutService.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Styling/AppStyle.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "Widgets/Docking/SDockTab.h"

const FName ClingScriptBlueprintSourceTabId(TEXT("ClingScriptBlueprint_Source"));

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
		StandaloneLayout = ClingScriptLayoutWithTimeline(StandaloneLayout, TEXT("Standalone_ClingScriptBlueprint_Layout_v2"));
	FAssetEditorToolkit::InitAssetEditor(Mode, EditWithinLevelEditor, TEXT("ClingScriptBlueprintEditor"), StandaloneLayout, true, true, InBlueprint);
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
	InTabManager->UnregisterTabSpawner(ClingCompileTimeline::AssetTabId);
	InTabManager->UnregisterTabSpawner(ClingScriptResults::Compiler);
	InTabManager->UnregisterTabSpawner(ClingScriptResults::References);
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
