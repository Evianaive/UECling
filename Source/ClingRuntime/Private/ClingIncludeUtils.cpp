// Copyright Epic Games, Inc. All Rights Reserved.

#include "ClingIncludeUtils.h"
#include "HAL/FileManager.h"
#include "Misc/Paths.h"
#include "ClingSetting.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"

TMap<FString, FString> FClingIncludeUtils::IncludePathCache;

FString FClingIncludeUtils::FindIncludeFilePath(const FString& IncludePath)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Cling::FindIncludeFilePath)
	// Check cache first
	if (FString* CachedPath = IncludePathCache.Find(IncludePath))
	{
		// Verify cached file still exists
		if (IFileManager::Get().FileExists(**CachedPath))
		{
			return *CachedPath;
		}
		else
		{
			// Remove invalid cache entry
			IncludePathCache.Remove(IncludePath);
		}
	}

	UClingSetting* ClingSetting = GetMutableDefault<UClingSetting>();
	if (!ClingSetting)
	{
		return FString();
	}

	FString FoundPath;

	// Search through all include paths
	ClingSetting->IterThroughIncludePaths([&](const FString& IncludePathDir)
	{
		if (!FoundPath.IsEmpty())
		{
			return; // Already found
		}

		// Normalize the include path directory
		FString NormalizedDir = IncludePathDir;
		FPaths::NormalizeDirectoryName(NormalizedDir);
		
		// Construct the full path
		FString TestPath = FPaths::Combine(NormalizedDir, IncludePath);
		TestPath = FPaths::ConvertRelativePathToFull(TestPath);
		FPaths::NormalizeFilename(TestPath);

		// Check if file exists
		if (IFileManager::Get().FileExists(*TestPath))
		{
			FoundPath = TestPath;
		}
	});

	// Cache the result if found
	if (!FoundPath.IsEmpty())
	{
		IncludePathCache.Add(IncludePath, FoundPath);
	}

	return FoundPath;
}

TArray<FString> FClingIncludeUtils::ExtractIncludeDirectives(const FString& CodeText)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Cling::ExtractIncludeDirectives)
	TArray<FString> Result;

	// Split text into lines for processing
	TArray<FString> Lines;
	CodeText.ParseIntoArrayLines(Lines, false);

	for (const FString& Line : Lines)
	{
		// Trim leading whitespace
		FString Trimmed = Line.TrimStart();

		// Skip lines that begin with a line comment
		if (Trimmed.StartsWith(TEXT("//")))
		{
			continue;
		}

		// Strip inline // comment before parsing
		// (block comments /* */ are intentionally not handled — edge case)
		int32 CommentIdx = INDEX_NONE;
		if (Trimmed.FindChar(TEXT('/'), CommentIdx))
		{
			if (CommentIdx + 1 < Trimmed.Len() && Trimmed[CommentIdx + 1] == TEXT('/'))
			{
				Trimmed = Trimmed.Left(CommentIdx).TrimEnd();
			}
		}

		// Must start with #include (possibly with spaces between # and include)
		if (!Trimmed.StartsWith(TEXT("#")))
		{
			continue;
		}

		// Remove '#' and trim
		FString AfterHash = Trimmed.Mid(1).TrimStart();
		if (!AfterHash.StartsWith(TEXT("include")))
		{
			continue;
		}

		FString AfterInclude = AfterHash.Mid(7 /*len("include")*/).TrimStart();
		if (AfterInclude.IsEmpty())
		{
			continue;
		}

		const TCHAR FirstChar = AfterInclude[0];
		TCHAR ClosingChar = TEXT('\0');

		if (FirstChar == TEXT('"'))
		{
			ClosingChar = TEXT('"');
		}
		else if (FirstChar == TEXT('<'))
		{
			ClosingChar = TEXT('>');
		}
		else
		{
			continue; // Malformed or macro-based include — skip
		}

		// Find closing delimiter
		int32 CloseIdx = INDEX_NONE;
		for (int32 i = 1; i < AfterInclude.Len(); ++i)
		{
			if (AfterInclude[i] == ClosingChar)
			{
				CloseIdx = i;
				break;
			}
		}

		if (CloseIdx == INDEX_NONE || CloseIdx <= 1)
		{
			continue; // No closing delimiter or empty path
		}

		FString IncludePath = AfterInclude.Mid(1, CloseIdx - 1);
		if (!IncludePath.IsEmpty())
		{
			Result.Add(MoveTemp(IncludePath));
		}
	}

	return Result;
}

void FClingIncludeUtils::ResolveModulesFromCode(
	const FString& CodeText,
	UClingSetting* Setting,
	TArray<FName>& OutModuleNames,
	TArray<FString>& OutSearchPaths)
{
	TRACE_CPUPROFILER_EVENT_SCOPE(Cling::ResolveModulesFromCode)
	if (!Setting)
	{
		return;
	}

	// Step 1: Extract all #include directives from the code
	TArray<FString> IncludeDirectives = ExtractIncludeDirectives(CodeText);

	// Track which modules have already been processed (avoid duplicate path collection)
	TSet<FName> ProcessedModules;
	TSet<FString> UniqueSearchPaths;

	for (const FString& IncludePath : IncludeDirectives)
	{
		// Step 2: Resolve include path to absolute file path
		FString AbsoluteFilePath = FindIncludeFilePath(IncludePath);
		if (AbsoluteFilePath.IsEmpty())
		{
			continue;
		}

		// Step 3: Look up owning module
		FName ModuleName;
		if (!Setting->TryGetModuleByFilePath(AbsoluteFilePath, ModuleName))
		{
			continue;
		}

		// Skip already-processed modules
		if (ProcessedModules.Contains(ModuleName))
		{
			continue;
		}
		ProcessedModules.Add(ModuleName);
		OutModuleNames.Add(ModuleName);

		// Step 4: Collect search paths for the module and its public dependencies
		TArray<FString> ModulePaths;
		Setting->GetModuleSearchPaths(ModuleName, ModulePaths, /*bIncludeDependencies=*/true);

		// Step 5: Merge into output, de-duplicating
		for (FString& Path : ModulePaths)
		{
			if (!UniqueSearchPaths.Contains(Path))
			{
				UniqueSearchPaths.Add(Path);
				OutSearchPaths.Add(MoveTemp(Path));
			}
		}
	}
}
