#pragma once

#include "CoreMinimal.h"

// Only around a synchronous Kismet structural edit. Never hold old UObject
// references (or an address into an old instance) past a replacement.
class FClingScriptInstanceState
{
public:
	static bool Supports(const FString& Type);

	explicit FClingScriptInstanceState(const UClass* Root);
	~FClingScriptInstanceState();
	FClingScriptInstanceState(const FClingScriptInstanceState&) = delete;
	FClingScriptInstanceState& operator=(const FClingScriptInstanceState&) = delete;

private:
	struct FValue
	{
		FString Owner;
		FName Name;
		FString Type;
		int32 Size;
		int32 Alignment;
		TFunction<void(void*)> Restore;
	};
	struct FSnapshot
	{
		const UObject* Key;
		TArray<FValue> Values;
	};
	TArray<FSnapshot> Objects;
	FDelegateHandle Handle;
};
