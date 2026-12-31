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

	// Only emitted by the generated Script Blueprint function graphs.
	UFUNCTION(BlueprintCallable, CustomThunk, Category="Cling|Execution", meta=(Variadic, BlueprintInternalUseOnly="true"))
	static void InvokeClingFrame();
	DECLARE_FUNCTION(execInvokeClingFrame);

	// Keep both legacy thunks so existing bytecode and assets remain valid.
	UFUNCTION(BlueprintCallable, Category="Cling|Execution", meta=(BlueprintInternalUseOnly="true", DefaultToSelf="Receiver"))
	static int32 InvokeClingMethod(UObject* Receiver, int32 Value);

	UFUNCTION(BlueprintCallable, Category="Cling|Execution", meta=(BlueprintInternalUseOnly="true", DefaultToSelf="Receiver"))
	static int32 InvokeClingNamedMethod(UObject* Receiver, FName MethodName, int32 Value);
};
