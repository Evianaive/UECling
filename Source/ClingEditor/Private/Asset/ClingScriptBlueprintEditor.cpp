#include "Asset/ClingScriptBlueprintEditor.h"

#include "ClingRuntime.h"
#include "ClingScriptBlueprint.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "Editor.h"
#include "EdGraphSchema_K2.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SComboBox.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Layout/SSplitter.h"
#include "Widgets/Text/STextBlock.h"
#include "SlateWidgets/CppMultiLineEditableTextBox.h"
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
		return SNew(SDockTab)[MakeMethodPanel()];
	}
	return SNew(SDockTab)
	[
		SAssignNew(SourceEditor, SCppMultiLineEditableTextBox)
		.Text(BlueprintAsset ? FText::FromString(BlueprintAsset->SourceCode) : FText::GetEmpty())
		.OnTextChanged(this, &FClingScriptBlueprintEditor::HandleSourceChanged)
	];
}

TSharedRef<SWidget> FClingScriptBlueprintEditor::MakeMethodPanel()
{
	PropertyTypes.Reset();
	for (const FString& Type : ClingScriptMethodEditor::Types()) PropertyTypes.Add(MakeShared<FString>(Type));
	SelectedType = PropertyTypes[0];
	MethodStatus = BlueprintAsset->HasCompiledMethod() ? INVTEXT("A compiled version is available in this session.")
		: INVTEXT("Compile once per Editor session. Save stores the source and Blueprint fields.");
	return SNew(SSplitter)
	+ SSplitter::Slot().Value(.30f)
	[
		SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight().Padding(10)[SNew(STextBlock).Text(INVTEXT("Blueprint properties"))]
		+ SVerticalBox::Slot().AutoHeight().Padding(10, 2)
		[
			SAssignNew(FieldName, SEditableTextBox).HintText(INVTEXT("Property name, e.g. Score"))
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(10, 4)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1)
			[
				SNew(SComboBox<TSharedPtr<FString>>)
				.OptionsSource(&PropertyTypes).InitiallySelectedItem(SelectedType)
				.OnGenerateWidget_Lambda([](TSharedPtr<FString> Type) { return SNew(STextBlock).Text(FText::FromString(*Type)); })
				.OnSelectionChanged_Lambda([this](TSharedPtr<FString> Type, ESelectInfo::Type) { if (Type) SelectedType = Type; })
				[SNew(STextBlock).Text_Lambda([this] { return FText::FromString(*SelectedType); })]
			]
			+ SHorizontalBox::Slot().AutoWidth().Padding(6, 0)
			[
				SNew(SButton).Text(INVTEXT("+ Add")).OnClicked(this, &FClingScriptBlueprintEditor::AddField)
				.IsEnabled_Lambda([] { return GEditor && !GEditor->PlayWorld; })
			]
		]
		+ SVerticalBox::Slot().FillHeight(1).Padding(10)
		[
			SNew(SScrollBox)
			+ SScrollBox::Slot()
			[
				SNew(STextBlock).Text_Lambda([this]
				{
					FString List;
					for (const auto& Field : BlueprintAsset->NewVariables)
					{
						List += UEdGraphSchema_K2::TypeToText(Field.VarType).ToString() + TEXT("   ") + Field.VarName.ToString() + TEXT("\n");
					}
					return List.IsEmpty() ? INVTEXT("No properties yet") : FText::FromString(List);
				})
			]
		]
	]
	+ SSplitter::Slot().Value(.70f)
	[
		SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight().Padding(8)
		[
			SNew(SHorizontalBox)
			+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
			[SNew(STextBlock).Text(INVTEXT("int32 Evaluate(int32 Value)  —  C++ body"))]
			+ SHorizontalBox::Slot().AutoWidth()
			[
				SNew(SButton).Text(INVTEXT("Compile C++")).OnClicked(this, &FClingScriptBlueprintEditor::CompileMethod)
				.IsEnabled_Lambda([] { return GEditor && !GEditor->PlayWorld; })
			]
		]
		+ SVerticalBox::Slot().FillHeight(1).Padding(8, 0)
		[
			SAssignNew(SourceEditor, SCppMultiLineEditableTextBox)
			.Text(FText::FromString(BlueprintAsset->SourceCode))
			.OnTextChanged(this, &FClingScriptBlueprintEditor::HandleSourceChanged)
		]
		+ SVerticalBox::Slot().AutoHeight().Padding(8)
		[SNew(STextBlock).Text(INVTEXT("Use properties by name. Self is the receiving UObject*. Return an int32."))]
		+ SVerticalBox::Slot().AutoHeight().Padding(8, 0, 8, 10)
		[
			SNew(SBox).MaxDesiredHeight(165)
			[SNew(SScrollBox) + SScrollBox::Slot()[SNew(STextBlock).AutoWrapText(true).Text_Lambda([this] { return MethodStatus; })]]
		]
	];
}

FReply FClingScriptBlueprintEditor::AddField()
{
	FString Error;
	if (ClingScriptMethodEditor::AddField(*BlueprintAsset, FieldName->GetText().ToString().TrimStartAndEnd(), *SelectedType, Error))
	{
		FieldName->SetText(FText::GetEmpty());
		MethodStatus = INVTEXT("Property added. Compile C++ to bind the new layout.");
	}
	else MethodStatus = FText::FromString(Error);
	return FReply::Handled();
}

FReply FClingScriptBlueprintEditor::CompileMethod()
{
	FString Error;
	MethodStatus = ClingScriptMethodEditor::Build(*BlueprintAsset, Error)
		? INVTEXT("Evaluate compiled. Save to persist the Blueprint and source.")
		: FText::FromString(Error);
	return FReply::Handled();
}

void FClingScriptBlueprintEditor::HandleSourceChanged(const FText& NewText)
{
	if (!BlueprintAsset)
	{
		return;
	}

	BlueprintAsset->Modify();
	BlueprintAsset->SourceCode = NewText.ToString();
	if (BlueprintAsset->bNativeMethod) MethodStatus = INVTEXT("Source changed. Compile C++ to apply.");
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
