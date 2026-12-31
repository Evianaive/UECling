#include "Asset/ClingScriptBlueprintAssetTypeActions.h"

#include "Asset/ClingScriptBlueprintEditor.h"
#include "Asset/ClingActorScriptEditor.h"
#include "Asset/ClingTypedScriptEditor.h"
#include "ClingScriptBlueprint.h"

FText FClingScriptBlueprintAssetTypeActions::GetName() const
{
	return INVTEXT("Cling Script Blueprint");
}

FColor FClingScriptBlueprintAssetTypeActions::GetTypeColor() const
{
	return FColor(201, 29, 85);
}

UClass* FClingScriptBlueprintAssetTypeActions::GetSupportedClass() const
{
	return UClingScriptBlueprint::StaticClass();
}

uint32 FClingScriptBlueprintAssetTypeActions::GetCategories()
{
	return EAssetTypeCategories::Misc;
}

void FClingScriptBlueprintAssetTypeActions::OpenAssetEditor(const TArray<UObject*>& InObjects, TSharedPtr<IToolkitHost> EditWithinLevelEditor)
{
	EToolkitMode::Type Mode = EditWithinLevelEditor.IsValid() ? EToolkitMode::WorldCentric : EToolkitMode::Standalone;

	for (auto ObjIt = InObjects.CreateConstIterator(); ObjIt; ++ObjIt)
	{
		if (UClingScriptBlueprint* ScriptBlueprint = Cast<UClingScriptBlueprint>(*ObjIt))
		{
			if (FClingActorScriptEditor::Supports(*ScriptBlueprint))
			{
				MakeShared<FClingActorScriptEditor>()->Init(Mode, EditWithinLevelEditor, ScriptBlueprint);
				continue;
			}
			if (!ScriptBlueprint->NativeScriptHeader.IsEmpty())
			{
				MakeShared<FClingTypedScriptEditor>()->InitNativeChild(Mode, EditWithinLevelEditor, ScriptBlueprint);
				continue;
			}
			TSharedRef<FClingScriptBlueprintEditor> NewEditor(new FClingScriptBlueprintEditor());
			NewEditor->InitEditor(Mode, EditWithinLevelEditor, ScriptBlueprint);
		}
	}
}
