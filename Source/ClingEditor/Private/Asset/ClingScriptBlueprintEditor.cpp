#include "Asset/ClingScriptBlueprintEditor.h"

#include "ClingRuntime.h"
#include "ClingScriptBlueprint.h"
#include "Asset/SClingScriptViews.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "UObject/ObjectSaveContext.h"
#include "UObject/Package.h"
#include "Widgets/Docking/SDockTab.h"

const FName ClingScriptBlueprintSourceTabId(TEXT("ClingScriptBlueprint_Source"));

void FClingScriptBlueprintEditor::InitEditor(const EToolkitMode::Type Mode, const TSharedPtr<IToolkitHost>& EditWithinLevelEditor, UClingScriptBlueprint* InBlueprint)
{
	BlueprintAsset = InBlueprint;

	TSharedRef<FTabManager::FLayout> StandaloneLayout = FTabManager::NewLayout("Standalone_ClingScriptBlueprint_Layout")
	->AddArea
	(
		FTabManager::NewPrimaryArea()
		->SetOrientation(Orient_Vertical)
		->Split
		(
			FTabManager::NewStack()
			->AddTab(ClingScriptBlueprintSourceTabId, ETabState::OpenedTab)
		)
	);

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
}

void FClingScriptBlueprintEditor::UnregisterTabSpawners(const TSharedRef<FTabManager>& InTabManager)
{
	FAssetEditorToolkit::UnregisterTabSpawners(InTabManager);
	InTabManager->UnregisterTabSpawner(ClingScriptBlueprintSourceTabId);
}

TSharedRef<SDockTab> FClingScriptBlueprintEditor::SpawnTab_Source(const FSpawnTabArgs& Args)
{
	if (BlueprintAsset && BlueprintAsset->bNativeMethod)
	{
		return SNew(SDockTab)[SAssignNew(MethodViews, SClingScriptViews, BlueprintAsset)];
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
