// Copyright Epic Games, Inc. All Rights Reserved.
#pragma once

#include "CodeEditorStyle.h"
#include "SyntaxTextStyle.h"
#include "Framework/Text/SyntaxHighlighterTextLayoutMarshaller.h"
#include "Framework/Text/SlateHyperlinkRun.h"
#include "Templates/Function.h"

class FTextLayout;

struct CLINGEDITOR_API FClingHighlightTokenSnapshot
{
	FString TokenText;
	FString RunTypeName;
	int32 Line{1};
	int32 Column{1};
	int32 Length{0};
	bool bIsWhitespace{false};
};

/**
 * Get/set the raw text to/from a text layout, and also inject syntax highlighting for our rich-text markup
 */
class CLINGEDITOR_API FCppRichTextSyntaxHighlightMarshaller : public FSyntaxHighlighterTextLayoutMarshaller
{
public:

	static TSharedRef< FCppRichTextSyntaxHighlightMarshaller > Create(
		const FSyntaxTextStyle& InSyntaxTextStyle,
		const struct FClingSemanticInfoProvider& InProvider,
		TFunction<const TArray<struct FClingSemanticToken>*()> InDraftSemanticTokensGetter = TFunction<const TArray<struct FClingSemanticToken>*()>(),
		TFunction<bool()> InAllowPreciseSemanticTokensGetter = TFunction<bool()>(),
		const TArray<struct FClingSemanticToken>* InDraftSemanticTokens = nullptr,
		bool bInAllowPreciseSemanticTokens = true);

	static void BuildHighlightSnapshot(
		const FString& SourceString,
		const FSyntaxTextStyle& InSyntaxTextStyle,
		const struct FClingSemanticInfoProvider& InProvider,
		TArray<FClingHighlightTokenSnapshot>& OutTokens,
		const TArray<struct FClingSemanticToken>* InDraftSemanticTokens = nullptr,
		bool bInAllowPreciseSemanticTokens = true);

	static FString SerializeHighlightSnapshot(const TArray<FClingHighlightTokenSnapshot>& InTokens);

	static bool ExportHighlightSnapshotToFile(
		const TArray<FClingHighlightTokenSnapshot>& InTokens,
		const FString& OutputPath);

	virtual ~FCppRichTextSyntaxHighlightMarshaller();

	/** 尝试分析并修复缺失的 include */
	FString TryFixIncludes(const FString& InCode);

protected:

	virtual void ParseTokens(const FString& SourceString, FTextLayout& TargetTextLayout, TArray<ISyntaxTokenizer::FTokenizedLine> TokenizedLines) override;

	FCppRichTextSyntaxHighlightMarshaller(
		TSharedPtr< ISyntaxTokenizer > InTokenizer, 
		const FSyntaxTextStyle& InSyntaxTextStyle,
		const FClingSemanticInfoProvider& InProvider,
		TFunction<const TArray<struct FClingSemanticToken>*()> InDraftSemanticTokensGetter,
		TFunction<bool()> InAllowPreciseSemanticTokensGetter,
		const TArray<struct FClingSemanticToken>* InDraftSemanticTokens,
		bool bInAllowPreciseSemanticTokens);

	/** Styles used to display the text */
	const FSyntaxTextStyle& SyntaxTextStyle;

	const FClingSemanticInfoProvider& SemanticInfoProvider;
	TFunction<const TArray<struct FClingSemanticToken>*()> DraftSemanticTokensGetter;
	TFunction<bool()> AllowPreciseSemanticTokensGetter;
	const TArray<struct FClingSemanticToken>* DraftSemanticTokens = nullptr;
	bool bAllowPreciseSemanticTokens{true};

private:
	/** Callback when include hyperlink is clicked */
	static void OnIncludeClicked(const FSlateHyperlinkRun::FMetadata& Metadata, FString FullPath);
	
	/** Get tooltip text for include hyperlink */
	static FText GetIncludeTooltip(const FSlateHyperlinkRun::FMetadata& Metadata, FString FullPath);
};
