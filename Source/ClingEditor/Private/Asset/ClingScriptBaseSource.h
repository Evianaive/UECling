// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "ClingMethodSignature.h"

// Read-only snapshot of a *single* selected, already loaded parent. The
// source also remains usable when no declaration is safe to suggest.
struct FClingScriptBaseSource
{
	struct FMethod
	{
		FClingMethodSignature Signature;
		int32 Line = 0;
	};
	FString Name, Path, Text;
	TArray<FMethod> Methods;
	int32 ClassLine = 0;
	bool bScript = false;
	bool bHasSource = false;

	void Read(const UClass& Base);
	void FindNativeMethods(const UClass& Base);
};
