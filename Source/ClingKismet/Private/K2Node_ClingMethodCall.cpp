#include "K2Node_ClingMethodCall.h"

FName UK2Node_ClingMethodCall::ArgumentName(int32 Index)
{
	return FName(*FString::Printf(TEXT("ClingArg_%d"), Index));
}

void UK2Node_ClingMethodCall::AllocateDefaultPins()
{
	Super::AllocateDefaultPins();
	if (ArgumentTypes.Num() != OutputFlags.Num()) return;
	for (int32 Index = 0; Index < ArgumentTypes.Num(); ++Index)
	{
		CreatePin(OutputFlags[Index] ? EGPD_Output : EGPD_Input, ArgumentTypes[Index], ArgumentName(Index));
	}
}
