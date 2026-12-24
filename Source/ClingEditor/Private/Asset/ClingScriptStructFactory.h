#pragma once

#include "Factories/Factory.h"
#include "ClingScriptStructFactory.generated.h"

/** Direct Content Browser entry for the same definition used by the Data Asset picker. */
UCLASS()
class UClingScriptStructFactory final : public UFactory
{
	GENERATED_BODY()

public:
	UClingScriptStructFactory();
	virtual FText GetDisplayName() const override { return INVTEXT("Cling Script Struct"); }
	virtual UObject* FactoryCreateNew(UClass* Class, UObject* Parent, FName Name, EObjectFlags Flags,
		UObject* Context, FFeedbackContext* Warn) override;
};
