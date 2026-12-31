#pragma once

#include "Asset/CppLanguageService.h"
#include "ClingConsoleAssist.h"
#include "HAL/IConsoleManager.h"

// One in-flight query for the Output Log, whose API replaces the entire buffer.
// Keep document coordinates private. Only edits of the current suffix are valid.
class FClingConsoleLanguage
{
public:
	bool Prepare(const FString& Input);
	void Request(ICppLanguageSession& Session, const FString& Workspace);
	bool Poll(const ICppLanguageSession& Session);
	double NextIndexRetryDelay();
	void Suggest(const ICppLanguageSession* Session, TArray<FConsoleSuggestion>& Out, bool bAutoInclude);
	const ClingConsoleAssist::FSignature& Signature() const { return CurrentSignature; }
	const FString& Input() const { return Buffer; }

private:
	FString Buffer;
	ClingConsoleAssist::FSignature CurrentSignature;
	int32 Line = 0;
	int32 Column = 0;
	int32 Prefix = 0;
	int32 EmptyReplies = 0;
	bool bComplete = false;
	bool bSignature = false;
	bool bSent = false;
	bool bReceived = false;
	uint64 Version = 0;
};
