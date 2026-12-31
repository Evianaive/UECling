// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "Features/IModularFeature.h"

// Core-only contract. Clients can ship this header without linking either editor.
// Bump the feature name for any ABI change. Positions are zero-based UTF-16.
struct FCppLanguageRange
{
    int32 Line = 0;
    int32 Character = 0;
    int32 EndLine = 0;
    int32 EndCharacter = 0;
};

struct FCppLanguageEdit : FCppLanguageRange
{
    FString Text;
};

struct FCppLanguageCompletion
{
    FString Label;
    FString InsertText;
    FString Detail;
    FString Parameters;
    FString Description;
    TOptional<FCppLanguageRange> Replacement;
    TArray<FCppLanguageEdit> AdditionalEdits;
};

struct FCppLanguageSignature
{
    FString Label;
    int32 Start = INDEX_NONE;
    int32 End = INDEX_NONE;
};

// Each session owns one virtual document. Use on the game thread. A new request
// supersedes the previous one. Results may arrive independently across ticks.
class ICppLanguageSession
{
public:
    virtual ~ICppLanguageSession() = default;
    virtual void Tick() = 0;
    virtual bool IsRunning() const = 0;
    virtual bool IsReady() const = 0;
    virtual void Request(const FString& AbsolutePath, const FString& Text, int32 Line, int32 Character,
        bool bComplete, bool bSignature) = 0;
    virtual uint64 ResultVersion() const = 0;
    virtual const TArray<FCppLanguageCompletion>& Completions() const = 0;
    virtual const FCppLanguageSignature& Signature() const = 0;
};

class ICppLanguageServiceProvider : public IModularFeature
{
public:
    static FName FeatureName() { return TEXT("UECppEditor.LanguageService.v1"); }
    virtual bool IsAvailable() const = 0;
    // Null if no backend is configured. Release sessions on feature unregistration.
    virtual TUniquePtr<ICppLanguageSession> CreateSession(const FString& Workspace) = 0;
};
