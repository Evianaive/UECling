#pragma once

#include "CoreMinimal.h"
#include "Engine/Blueprint.h"
#include "ClingScriptBlueprintGeneratedClass.h"
#include "ClingScriptBlueprint.generated.h"

UCLASS(BlueprintType)
class CLINGRUNTIME_API UClingScriptBlueprint : public UBlueprint
{
	GENERATED_BODY()

public:
	UPROPERTY()
	FString SourceCode;

	/** Existing assets retain their original full-source save path. */
	UPROPERTY()
	bool bNativeMethod = false;

#if WITH_EDITOR
	bool CompileMethod(FString& Error);
	bool InvokeMethod(UObject* Instance, int32 Value, int32& Result) const;
	bool HasCompiledMethod() const { return EntryPoint != nullptr; }

	virtual UClass* GetBlueprintClass() const override;

	virtual bool SupportedByDefaultBlueprintFactory() const override
	{
		return false;
	}

	static bool ValidateGeneratedClass(const UClass* InClass);

private:
	// Session-only. Never persist a code address or property offsets in an asset.
	using FEntry = int32 (*)(UObject*, int32, void**);
	FEntry EntryPoint = nullptr;
	TArray<TPair<FName, FString>> BoundFields;
#endif
};
