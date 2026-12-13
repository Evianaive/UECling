#include "Asset/ClingTypedScriptAssetTypeActions.h"

#include "Asset/ClingTypedScriptAsset.h"
#include "Asset/ClingTypedScriptEditor.h"

FText FClingTypedScriptAssetTypeActions::GetName() const
{
	return NSLOCTEXT("ClingTypedScriptAsset", "AssetName", "UECling Typed Script");
}

FColor FClingTypedScriptAssetTypeActions::GetTypeColor() const
{
	return FColor(55, 171, 168);
}

UClass* FClingTypedScriptAssetTypeActions::GetSupportedClass() const
{
	return UClingTypedScriptAsset::StaticClass();
}

uint32 FClingTypedScriptAssetTypeActions::GetCategories()
{
	return EAssetTypeCategories::Misc;
}

void FClingTypedScriptAssetTypeActions::OpenAssetEditor(const TArray<UObject*>& Objects, TSharedPtr<IToolkitHost> Host)
{
	const EToolkitMode::Type Mode = Host.IsValid() ? EToolkitMode::WorldCentric : EToolkitMode::Standalone;
	for (UObject* Object : Objects)
	{
		if (UClingTypedScriptAsset* Asset = Cast<UClingTypedScriptAsset>(Object))
		{
			MakeShared<FClingTypedScriptEditor>()->InitEditor(Mode, Host, Asset);
		}
	}
}
