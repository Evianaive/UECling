#pragma once

#include "CoreMinimal.h"
#include "HAL/IConsoleManager.h"

namespace ClingConsoleAssist
{
	struct FSignature
	{
		FString Label;
		FString Active;

		void Set(const FString& InLabel, int32 Start, int32 End);
		FString Help() const;
	};

	// Only successful cells are visible. Empty input discards the completion context.
	void Commit(const FString& Source);
	const FString& Context();
	void InsertHeader(FString& Command, const FString& Directive);
	void Suggest(const FString& Input, TArray<FConsoleSuggestion>& Out, bool bAutoInclude, FSignature& Signature);
}
