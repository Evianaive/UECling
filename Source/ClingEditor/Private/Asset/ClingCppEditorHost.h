// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "Features/IModularFeature.h"
#include "Input/Events.h"
#include "Input/Reply.h"
#include "Types/ISlateMetaData.h"
#include "Widgets/SWidget.h"

class SMultiLineEditableText;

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

// Declarative input only. The editor owns matching, ranking and insertion.
// TypeArgument is a zero-based argument index. Display text is never parsed.
struct FCppCompletionEntry
{
    enum class EKind : uint8 { Identifier, Type, Function, Macro };

    FString Name;
    EKind Kind = EKind::Identifier;
    FString Parameters;
    FString Header;
    int32 TypeArgument = INDEX_NONE;
};

// Optional capability on the stable editor widget, not the replaceable input.
// Keep the Hosted.v1 and Fragment.v1 virtual interfaces and host layout intact.
struct FCppCompletionVocabularyV1 final : ISlateMetaData
{
    SLATE_METADATA_TYPE(FCppCompletionVocabularyV1, ISlateMetaData)
    TDelegate<void(TConstArrayView<FCppCompletionEntry>)> Replace;
};

class IHostedCppEditor
{
public:
    // Slate thread. Copies this editor's vocabulary until replaced or cleared
    // with an empty view. False means an older provider lacks the capability.
    bool SetCompletionVocabulary(TConstArrayView<FCppCompletionEntry> Entries)
    {
        const auto Vocabulary = GetWidget()->GetMetaData<FCppCompletionVocabularyV1>();
        return Vocabulary && Vocabulary->Replace.ExecuteIfBound(Entries);
    }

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

// Additional contract, independent of Hosted.v1. An older plugin can still host
// normal files. A fragment only owns the text between the two hidden ranges.
struct FCppEditorFragment
{
    TDelegate<bool()> IsReadOnly;
    // Requested lazily on focus, explicit queries or an active document reload.
    // The editor inserts line breaks at the visible buffer boundaries.
    TDelegate<void(FString&, FString&)> BuildContext;
    // Forward a definition outside the visible fragment to its owner.
    // The location is relative to the complete analysis document.
    TDelegate<bool(int32, int32)> OnContextLocation;
    bool bCompact = false;
};

class IHostedCppFragmentProvider : public IModularFeature
{
public:
    static FName FeatureName() { return TEXT("UECppEditor.Fragment.v1"); }
    virtual TSharedRef<IHostedCppEditor> CreateFragment(const FString& Workspace, const FString& LanguageServer,
        TSharedRef<FCppEditorHost> Host, TSharedRef<FCppEditorFragment> Fragment) = 0;
};
