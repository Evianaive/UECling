// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "Features/IModularFeature.h"
#include "Input/Events.h"
#include "Input/Reply.h"

class SMultiLineEditableText;
class SWidget;

// Shared contract only. Each plugin can be built without the other.
// Change the feature name on ABI changes, never reinterpret an older version.
struct FCppEditorHost
{
    TDelegate<void(const FText&)> OnTextChanged;
    TDelegate<bool()> HasUnsavedChanges;
    TDelegate<bool()> OnSave;
    TDelegate<FReply(const FGeometry&, const FKeyEvent&)> OnKeyDown;
    TDelegate<bool(const FString&, int32, int32)> OnNavigate;
    TDelegate<FString()> HiddenPrefix;
    TDelegate<void()> ExpandIncludes;
};

class IHostedCppEditor
{
public:
    virtual ~IHostedCppEditor() = default;
    virtual TSharedRef<SWidget> GetWidget() = 0;
    virtual TSharedPtr<SMultiLineEditableText> GetTextWidget() const = 0;
    virtual void ShowHostBuffer(const FString& File, const FString& Text, const FString& Saved) = 0;
    virtual void NotifyHostSaved(const FString& File) = 0;
    virtual void ForgetHostBuffer(const FString& File) = 0;
    virtual bool SaveDocument() = 0;
    virtual bool HasUnsavedChanges() const = 0;
    virtual bool IsLanguageServerReady() const = 0;
    virtual FText GetServerStatus() const = 0;
    virtual void GoToDefinition() = 0;
    virtual void TickLanguageServerForAutomation() = 0;
};

class IHostedCppEditorProvider : public IModularFeature
{
public:
    static FName FeatureName() { return TEXT("UECppEditor.Hosted.v1"); }
    virtual TSharedRef<IHostedCppEditor> CreateEditor(const FString& Workspace, const FString& LanguageServer,
                                                    TSharedRef<FCppEditorHost> Host) = 0;
};
