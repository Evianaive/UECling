#pragma once

#include "CoreMinimal.h"
#include "Engine/DataAsset.h"
#include "ClingScriptStruct.generated.h"

class UClingScriptStruct;

UENUM()
enum class EClingStructField : uint8
{
	Int32, Int64, Float, Double, Bool, Name, String, Text, Vector, Rotator, LinearColor, ScriptStruct
};

USTRUCT()
struct FClingStructField
{
	GENERATED_BODY()

	UPROPERTY(EditAnywhere, Category = "Field")
	FString Name;

	UPROPERTY(EditAnywhere, Category = "Field")
	EClingStructField Type = EClingStructField::Int32;

	UPROPERTY(EditAnywhere, Category = "Field", meta = (EditCondition = "Type == EClingStructField::ScriptStruct", EditConditionHides))
	TSoftObjectPtr<UClingScriptStruct> Struct;

	UPROPERTY(EditAnywhere, Category = "Field")
	bool bArray = false;

	UPROPERTY(EditAnywhere, Category = "Field", meta = (EditCondition = "!bArray && Type == EClingStructField::Int32", EditConditionHides))
	int32 InitialInteger = 0;

	UPROPERTY(EditAnywhere, Category = "Field", meta = (EditCondition = "!bArray && Type == EClingStructField::String", EditConditionHides))
	FString InitialString;
};

/** Editor definition only. Both Blueprint pins and scripts refer to the native USTRUCT produced by UHT. */
UCLASS(NotBlueprintable, DisplayName = "Cling Script Struct")
class UClingScriptStruct final : public UDataAsset
{
	GENERATED_BODY()

public:
	/** Leave blank to derive a name such as FCombatDamage from /Game/Combat/Damage on first compile. */
	UPROPERTY(EditAnywhere, Category = "Script", meta = (EditCondition = "!bPublished"))
	FString CppType;

	UPROPERTY(EditAnywhere, Category = "Script", meta = (TitleProperty = "Name"))
	TArray<FClingStructField> Fields;

	/** Use this path in a quoted C++ include. */
	UPROPERTY(VisibleAnywhere, Category = "Script")
	FString IncludePath;

	UPROPERTY(VisibleAnywhere, Transient, Category = "Script")
	FString LastRequest;

	UFUNCTION(CallInEditor, Category = "Script", meta = (DisplayName = "Compile Script Struct"))
	void CompileScriptStruct();

	bool GenerateHeaders(FText& Error);
	virtual bool IsEditorOnly() const override { return true; }
	virtual void PostInitProperties() override;
	virtual void PostLoad() override;
	virtual void PostSaveRoot(FObjectPostSaveRootContext Context) override;
	virtual void PostDuplicate(EDuplicateMode::Type DuplicateMode) override;

private:
	friend struct FClingStructExport;

	UPROPERTY()
	FGuid DefinitionId;

	UPROPERTY()
	bool bPublished = false;

	UPROPERTY()
	FString PublishedType;

	// Saving an uncompiled edit must not turn it into an approved change to the schema.
	UPROPERTY()
	TMap<FName, FString> GeneratedFields;

	// A preview can be reverted until the definition is actually saved.
	TMap<FName, FString> SavedFields;
};
