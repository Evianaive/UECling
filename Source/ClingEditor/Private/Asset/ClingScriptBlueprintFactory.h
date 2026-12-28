#pragma once

#include "CoreMinimal.h"
#include "Factories/Factory.h"
#include "ClingScriptBlueprintFactory.generated.h"

class UClingScriptBlueprint;
struct FAssetData;

UCLASS()
class UClingScriptBlueprintFactory : public UFactory
{
	GENERATED_BODY()

public:
	UClingScriptBlueprintFactory();

	UPROPERTY(EditAnywhere, Category = "Cling")
	TSubclassOf<class UObject> ParentClass;

	/** The original single-document format remains available to callers editing
	 * legacy assets. It is never a fallback for a failed native build. */
	static UClingScriptBlueprintFactory* ForInlineDocument();
	/** Derive from the selected C++ type, without inheriting an asset's defaults or components. */
	static UClingScriptBlueprintFactory* ForNativeSubclass(UClass* Base);
	static bool IsSupportedParent(const UClass* Candidate);
	static bool IsScriptParentAsset(const FAssetData& Data);
	static UClingScriptBlueprint* InlineParent(const UClass* Candidate);
	static bool ResolveNativeHeader(const UClass& Parent, FString& NativeHeader);
	static UClass* PickNewParent(class UClingScriptBlueprint& Asset);
	virtual bool ConfigureProperties() override;
	virtual UObject* FactoryCreateNew(UClass* InClass, UObject* InParent, FName InName, EObjectFlags Flags, UObject* Context, FFeedbackContext* Warn) override;

private:
	enum class ECreation { Automatic, NativeSubclass, InlineDocument };
	ECreation Creation = ECreation::Automatic;
	static UClass* CreateNativeParent(UClass& Base, FName AssetName, FString& Header, FText& Error);
};
