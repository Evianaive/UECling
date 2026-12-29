#pragma once

#include "CoreMinimal.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "ClingScriptBlueprintGeneratedClass.generated.h"

#if WITH_EDITOR
struct FClingScriptClassLayout
{
	struct FField
	{
		FName Name;
		FString Type;
		int32 Offset, Size, Alignment;
		bool bReflected;
		FString Initializer;
		FString ComponentClassPath;
	};

	using FConstruct = void(*)(const FObjectInitializer&, const uint8*);
	FGuid Generation = FGuid::NewGuid();
	FConstruct Construct = nullptr;
	FString Type;
	FString NativePath;
	// Ordered declarations with compiler type identities, including overrides
	// which may change only the vfptr and leave sizeof completely unchanged.
	TArray<FString> Virtuals;
	int32 NativeSize = 0, NativeAlignment = 0;
	int32 Size = 0, Alignment = 0, BaseSize = 0, BaseAlignment = 0;
	int32 ParentTail = 0;
	int32 InheritedCount = 0;
	TArray<FField> Fields;
	TSharedPtr<const FClingScriptClassLayout> Parent;

	CLINGRUNTIME_API bool Matches(const FClingScriptClassLayout& Other) const;
	bool CanReadAs(const FClingScriptClassLayout& Expected) const;
	CLINGRUNTIME_API bool CheckBase(const UClass* Base, FString& Error) const;
};
#endif

UCLASS()
class CLINGRUNTIME_API UClingScriptBlueprintGeneratedClass : public UBlueprintGeneratedClass
{
	GENERATED_BODY()

public:
	UPROPERTY()
	FString SourceCode;

	virtual void Serialize(FArchive& Ar) override;
#if WITH_EDITOR
	virtual void Bind() override;
	virtual void Link(FArchive& Ar, bool bRelinkExistingProperties) override;
	void StageLayout(TSharedPtr<const FClingScriptClassLayout> InLayout);
	bool UsesLayout(const FClingScriptClassLayout& Expected) const;
	const TSharedPtr<const FClingScriptClassLayout>& GetCppLayout() const { return Layout; }
private:
	static void ConstructInstance(const FObjectInitializer& Initializer);
	TSharedPtr<const FClingScriptClassLayout> Layout;
	TArray<uint8> ZeroFields;
	bool bLinkedCpp = false;
public:
#endif

	FORCEINLINE static UClingScriptBlueprintGeneratedClass* GetClingScriptGeneratedClass(UClass* InClass)
	{
		UClingScriptBlueprintGeneratedClass* ScriptClass = nullptr;
		for (UClass* MyClass = InClass; MyClass && !ScriptClass; MyClass = MyClass->GetSuperClass())
		{
			ScriptClass = Cast<UClingScriptBlueprintGeneratedClass>(MyClass);
		}
		return ScriptClass;
	}
};
