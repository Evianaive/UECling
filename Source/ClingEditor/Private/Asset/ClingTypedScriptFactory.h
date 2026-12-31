#pragma once

#include "Factories/Factory.h"
#include "ClingTypedScriptFactory.generated.h"

UCLASS()
class UClingTypedScriptFactory final : public UFactory
{
	GENERATED_BODY()

public:
	UClingTypedScriptFactory();

	UObject* FactoryCreateNew(UClass* InClass, UObject* InParent, FName InName, EObjectFlags Flags,
		UObject* Context, FFeedbackContext* Warn) override;
};
