// Fill out your copyright notice in the Description page of Project Settings.

#pragma once

#include "CoreMinimal.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "ClingBlueprintFunctionLibrary.generated.h"


/**
 * 
 */
UCLASS()
class CLINGRUNTIME_API UClingBlueprintFunctionLibrary : public UBlueprintFunctionLibrary
{
	GENERATED_BODY()

public:
	UFUNCTION(BlueprintCallable,CustomThunk,Category = "Cling|Execution",meta=(Variadic, BlueprintInternalUseOnly="true"))
	static bool RunCppScript(
		int32 ArgCount);
	DECLARE_FUNCTION(execRunCppScript);

	// UHT generates execInvokeClingMethod, including the VM argument/return marshalling.
	UFUNCTION(BlueprintCallable, Category="Cling|Execution", meta=(BlueprintInternalUseOnly="true", DefaultToSelf="Receiver"))
	static int32 InvokeClingMethod(UObject* Receiver, int32 Value);

	UFUNCTION(BlueprintCallable, Category="Cling|Execution", meta=(BlueprintInternalUseOnly="true", DefaultToSelf="Receiver"))
	static int32 InvokeClingNamedMethod(UObject* Receiver, FName MethodName, int32 Value);
};
