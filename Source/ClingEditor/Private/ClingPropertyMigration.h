#pragma once

#include "CoreMinimal.h"
#include "Engine/ObjectReferencer.h"
#include "UObject/StrongObjectPtr.h"

class UBlueprint;

// UE's reload pass skips transient instances. A Blueprint CDO can also
// retain the old inherited value after an int32/float type conversion.
class FClingPropertyMigration
{
public:
	explicit FClingPropertyMigration(UClass* Previous);
	static int32 RebindPackageTypes(UClass* Previous, UClass* Replacement);
	void Apply(UClass* Replacement) const;

private:
	struct FValue
	{
		FName Name;
		FString Text;
		TOptional<double> Number;
		bool bFloat = false;

		bool Read(const FProperty* Property, UObject* Object);
		bool Matches(const FValue& Current) const;
	};
	struct FChild
	{
		TWeakObjectPtr<UBlueprint> Blueprint;
		int32 Depth = 0;
		TArray<FValue> Fields;
	};

	static TArray<FValue> Capture(UClass* Previous, UObject* Object, const UObject* Defaults);
	static void Propagate(UClass* Replacement, UObject* Object, const UObject* Defaults, const TArray<FValue>& Fields);

	TArray<FChild> Children;
	TStrongObjectPtr<UObjectReferencer> References;
	TArray<TArray<FValue>> Inherited;
};
