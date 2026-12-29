// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "ClingFileScriptWorkspace.h"

struct FClingScriptDocument;

namespace ClingScriptDiagnostics
{
struct FItem : ClingFileScripts::FDiagnostic
{
	FString Method;
	bool bInScript = false;
};

using FEntry = TSharedPtr<FItem>;

// Lines and columns are one-based and relative to the saved/draft document,
// even for a single-line function compiled using a virtual #line filename.
TArray<FEntry> Parse(const FString& Output, const FString& AssetName, const FClingScriptDocument& Doc,
	const FString& Source, bool bSuccess);
}
