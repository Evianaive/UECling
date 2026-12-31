// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0
#include "Asset/SClingScriptBasePage.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "ClingScriptBlueprint.h"
#include "CppHighLight/SyntaxTextStyle.h"
#include "Editor.h"
#include "Framework/Text/PlainTextLayoutMarshaller.h"
#include "Framework/Text/SlateTextRun.h"
#include "Framework/Text/TextLayout.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "SlateWidgets/CppMultiLineEditableTextBox.h"
#include "Styling/AppStyle.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SSearchBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Layout/SSplitter.h"
#include "Widgets/Text/SMultiLineEditableText.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "ClingScriptBase"

namespace
{
// A read-only 5,000-line engine header does not need the editable C++ token
// stream or any language service. Keep the complete text searchable and use
// one Slate run per line, with the user's existing code font and colours.
class FClingBaseText final : public FPlainTextLayoutMarshaller
{
public:
	virtual void SetText(const FString& Text, FTextLayout& Layout) override
	{
		const auto& Style = FSyntaxTextStyle::GetSyntaxTextStyle();
		TArray<FTextRange> Ranges;
		FTextRange::CalculateLineRangesFromString(Text, Ranges);
		TArray<FTextLayout::FNewLineData> Lines;
		Lines.Reserve(Ranges.Num());
		bool bBlock = false;
		for (const FTextRange& Range : Ranges)
		{
			auto Line = MakeShared<FString>(Text.Mid(Range.BeginIndex, Range.Len()));
			const FStringView Trimmed = FStringView(*Line).TrimStart();
			const auto* Color = &Style.NormalTextStyle;
			if (bBlock || Trimmed.StartsWith(TEXT("/*")))
			{
				Color = &Style.CommentTextStyle;
				bBlock = !Line->Contains(TEXT("*/"));
			}
			else if (Trimmed.StartsWith(TEXT("//"))) Color = &Style.CommentTextStyle;
			else if (Trimmed.StartsWith(TEXT("#"))) Color = &Style.PreProcessorKeywordTextStyle;
			else if (Trimmed.StartsWith(TEXT("class ")) || Trimmed.StartsWith(TEXT("struct "))) Color = &Style.ClassTextStyle;
			else if (Line->Contains(TEXT("virtual "), ESearchCase::CaseSensitive) ||
				Line->Contains(TEXT(" override"), ESearchCase::CaseSensitive)) Color = &Style.FunctionTextStyle;
			TArray<TSharedRef<IRun>> Runs;
			Runs.Add(FSlateTextRun::Create(FRunInfo(), Line, *Color));
			Lines.Emplace(MoveTemp(Line), MoveTemp(Runs));
		}
		Layout.AddLines(Lines);
	}
};
}

void SClingScriptBasePage::Construct(const FArguments& Args, UClingScriptBlueprint* InAsset)
{
	Asset = InAsset;
	OnOverride = Args._OnOverride;
	CanOverride = Args._CanOverride;
	ChildSlot
	[
		SNew(SSplitter)
		+ SSplitter::Slot().Value(0.31f).MinSize(200)
		[
			SNew(SBorder).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder")).Padding(6)
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot().AutoHeight().Padding(5, 3, 5, 6)
				[SNew(STextBlock).Text(LOCTEXT("Chain", "Inheritance")).TextStyle(FAppStyle::Get(), "NormalText.Important")]
				+ SVerticalBox::Slot().AutoHeight()
				[SNew(SBox).MaxDesiredHeight(164)[SAssignNew(Chain, SScrollBox)]]
				+ SVerticalBox::Slot().AutoHeight().Padding(5, 14, 5, 5)
				[
					SNew(STextBlock).TextStyle(FAppStyle::Get(), "NormalText.Important")
					.Text_Lambda([this] { return FText::Format(LOCTEXT("Virtuals", "C++ virtuals   ({0})"), Source.Methods.Num()); })
					.ToolTipText(LOCTEXT("Scope", "Candidates declared on the selected class. Clang verifies the signature and active preprocessor conditions at compile time."))
				]
				+ SVerticalBox::Slot().AutoHeight().Padding(2, 2, 2, 6)
				[SAssignNew(Filter, SSearchBox).HintText(LOCTEXT("Filter", "Filter methods"))
					.OnTextChanged(this, &SClingScriptBasePage::FilterMethods)]
				+ SVerticalBox::Slot().FillHeight(1)[SAssignNew(Methods, SScrollBox)]
			]
		]
		+ SSplitter::Slot().Value(0.69f)
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight().Padding(8, 5)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
				[
					SNew(STextBlock).TextStyle(FAppStyle::Get(), "NormalText.Important")
					.OverflowPolicy(ETextOverflowPolicy::Ellipsis)
					.Text_Lambda([this] { return FText::FromString(Source.Name); })
				]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(5, 0)
				[SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton").Text(LOCTEXT("Refresh", "Refresh"))
					.OnClicked_Lambda([this] { Refresh(); return FReply::Handled(); })]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
				[SNew(SButton).IsEnabled_Lambda([this] { return Selected.IsValid() && (Source.bScript || Source.bHasSource); })
					.Text_Lambda([this] { return Source.bScript ? LOCTEXT("Asset", "Open asset") : LOCTEXT("IDE", "Open in IDE"); })
					.OnClicked(this, &SClingScriptBasePage::OpenSource)]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(8, 0, 8, 6)
			[
				SNew(STextBlock).ColorAndOpacity(FSlateColor::UseSubduedForeground())
				.OverflowPolicy(ETextOverflowPolicy::Ellipsis)
					.Text_Lambda([this]
					{
						if (Source.bScript) return FText::FromString(Source.Path);
						const int32 Root = Source.Path.Find(TEXT("/Source/"), ESearchCase::IgnoreCase, ESearchDir::FromEnd);
						return FText::FromString(Root == INDEX_NONE ? Source.Path : Source.Path.Mid(Root + 8));
					})
				.ToolTipText_Lambda([this] { return FText::FromString(Source.Path); })
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(8, 0, 8, 6)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center).Padding(0, 0, 6, 0)
				[
					SNew(STextBlock).AutoWrapText(true)
					.Text_Lambda([this]
					{
						if (!Source.bHasSource) return LOCTEXT("Missing", "Source unavailable. Showing reflected members only.");
						return Source.bScript ? LOCTEXT("Published", "Published source  ·  Read only") : LOCTEXT("Header", "Native header  ·  Read only");
					})
				]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
				[
					SNew(SBox).WidthOverride(196)
					[SAssignNew(Search, SSearchBox).HintText(LOCTEXT("Find", "Find   Ctrl+F"))
						.OnTextChanged_Lambda([this](const FText& Query)
						{
							ScrollPass = 0;
							SelectedMethod = INDEX_NONE;
							Selection = FText::GetEmpty();
							if (Code) Code->GetTextWidget()->BeginSearch(Query);
						})
						.OnSearch_Lambda([this](SSearchBox::SearchDirection Direction)
						{ Code->GetTextWidget()->AdvanceSearch(Direction == SSearchBox::Previous); })]
				]
			]
			+ SVerticalBox::Slot().AutoHeight()
			[
				SNew(SBorder).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder")).Padding(9, 6)
				.Visibility_Lambda([this] { return Selection.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible; })
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
					[SNew(STextBlock).Text_Lambda([this] { return Selection; }).AutoWrapText(true)
						.WrappingPolicy(ETextWrappingPolicy::AllowPerCharacterWrapping)
						.TextStyle(&FSyntaxTextStyle::GetSyntaxTextStyle().FunctionTextStyle)]
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(6, 0, 0, 0)
					[
						SNew(SButton).ButtonStyle(FAppStyle::Get(), "PrimaryButton")
						.Text_Lambda([this] { return bDeclared ? LOCTEXT("Taken", "Declared") : LOCTEXT("Add", "Override"); })
						.IsEnabled(this, &SClingScriptBasePage::CanAddOverride)
						.ToolTipText_Lambda([this]
						{
							if (!bValidDraft) return LOCTEXT("Invalid", "Fix the current draft before adding an override.");
							if (bDeclared) return LOCTEXT("Exists", "The current script already declares this name.");
							return LOCTEXT("Draft", "Add this override to the current draft with a call to Super.");
						})
						.OnClicked(this, &SClingScriptBasePage::Override)
					]
				]
			]
			+ SVerticalBox::Slot().FillHeight(1)
			[
				SAssignNew(Code, SCppMultiLineEditableTextBox)
				.IsReadOnly(true).AutoWrapText(false).Margin(FMargin(52, 0, 0, 0))
				.ClearTextSelectionOnFocusLoss(false)
				.Marshaller(MakeShared<FClingBaseText>())
			]
		]
	];
	Refresh();
}

void SClingScriptBasePage::Refresh()
{
	Chain->ClearChildren();
	Taken.Reset();
	FClingScriptDocument Draft;
	FString Why;
	bValidDraft = Asset.IsValid() && FClingScriptDocument::Parse(*Asset, FClingScriptDocument::Read(*Asset), Draft, Why);
	if (bValidDraft)
		for (const auto& Member : Draft.Members) Taken.Add(FName(*Member.Name));
	TSet<const UClass*> Seen;
	UClass* Parent = Asset.IsValid() ? Asset->ParentClass.Get() : nullptr;
	for (UClass* Type = Parent; Type && !Seen.Contains(Type); Type = Type->GetSuperClass())
	{
		Seen.Add(Type);
		const TWeakObjectPtr<UClass> Weak(Type);
		Chain->AddSlot().Padding(0, 1)
		[
			SNew(SButton).HAlign(HAlign_Fill).ContentPadding(FMargin(6, 4))
			.ButtonColorAndOpacity_Lambda([this, Weak] { return Selected == Weak ? FSlateColor(FStyleColors::Primary) : FSlateColor(FStyleColors::Panel); })
			.ToolTipText(FText::FromString(Type->GetPathName()))
			.OnClicked_Lambda([this, Weak] { if (Weak.IsValid()) Select(Weak.Get()); else Refresh(); return FReply::Handled(); })
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(1)
				[SNew(STextBlock).Text(FText::FromString(FClingScriptDocument::BaseName(Type))).OverflowPolicy(ETextOverflowPolicy::Ellipsis)]
				+ SHorizontalBox::Slot().AutoWidth().Padding(4, 0)
				[SNew(STextBlock).Text(UClingScriptBlueprintFactory::InlineParent(Type) ? INVTEXT("SBP") : INVTEXT("C++"))]
			]
		];
	}
	Select(Seen.Contains(Selected.Get()) ? Selected.Get() : Parent);
}

void SClingScriptBasePage::Select(UClass* Class)
{
	const double Start = FPlatformTime::Seconds();
	Selected = Class;
	Source = {};
	if (Class) Source.Read(*Class);
	const double Loaded = FPlatformTime::Seconds();
	Search->SetText(FText::GetEmpty());
	Code->SetText(FText::FromString(Source.Text));
	Reveal();
	const double Shown = FPlatformTime::Seconds();
	FilterMethods(Filter->GetText());
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
		UE_LOG(LogTemp, Display, TEXT("Base page %s source=%.2f display=%.2f list=%.2f ms"), *Source.Name,
			(Loaded - Start)*1000, (Shown - Loaded)*1000, (FPlatformTime::Seconds() - Shown)*1000);
}

void SClingScriptBasePage::Reveal(int32 MethodIndex)
{
	const auto Text = Code->GetTextWidget();
	const SMultiLineEditableText& Visible = *Text;
	Selection = FText::GetEmpty();
	SelectedMethod = INDEX_NONE;
	const int32 Line = Source.Methods.IsValidIndex(MethodIndex) ? Source.Methods[MethodIndex].Line : Source.ClassLine;
	if (Line < 0 || Line >= Visible.GetTextLineCount()) return;
	if (Source.Methods.IsValidIndex(MethodIndex))
	{
		SelectedMethod = MethodIndex;
		const auto& Signature = Source.Methods[SelectedMethod].Signature;
		bDeclared = Taken.Contains(FName(*Signature.Name, FNAME_Find));
		Selection = FText::FromString(FString::Printf(TEXT("%d    %s"), Line + 1, *Signature.CppSignature));
	}
	FString Declaration;
	Visible.GetTextLine(Line, Declaration);
	Text->SelectText(FTextLocation(Line, Declaration.Len()), FTextLocation(Line, 0));
	AnchorLine = Line;
	ScrollPass = 2;
	SetCanTick(true);
}

void SClingScriptBasePage::Tick(const FGeometry& Geometry, double CurrentTime, float DeltaTime)
{
	SCompoundWidget::Tick(Geometry, CurrentTime, DeltaTime);
	// Selection and lazy text layout both request a scroll during their first
	// tick. Leave context on each side once Slate has measured the new view.
	if (ScrollPass > 0)
	{
		const auto Text = Code->GetTextWidget();
		const SMultiLineEditableText& Visible = *Text;
		const int32 Offset = ScrollPass == 2 ? -5 : 6;
		if (Visible.GetTextLineCount() > 0)
			Text->ScrollTo(FTextLocation(FMath::Clamp(AnchorLine + Offset, 0, Visible.GetTextLineCount() - 1), 0));
		--ScrollPass;
	}
	if (!ScrollPass) SetCanTick(false);
}

void SClingScriptBasePage::FilterMethods(const FText& Text)
{
	Methods->ClearChildren();
	const FString Query = Text.ToString().TrimStartAndEnd();
	if (Source.Methods.IsValidIndex(SelectedMethod) && !Query.IsEmpty() &&
		!Source.Methods[SelectedMethod].Signature.CppSignature.Contains(Query))
	{
		SelectedMethod = INDEX_NONE;
		Selection = FText::GetEmpty();
	}
	int32 Matches = 0;
	for (int32 Index = 0; Index < Source.Methods.Num(); ++Index)
	{
		const auto& Row = Source.Methods[Index];
		if (!Query.IsEmpty() && !Row.Signature.CppSignature.Contains(Query)) continue;
		++Matches;
		Methods->AddSlot().Padding(0, 1)
		[
			SNew(SButton).HAlign(HAlign_Fill).ContentPadding(FMargin(6, 4))
			.ButtonColorAndOpacity_Lambda([this, Index] { return SelectedMethod == Index ? FSlateColor(FStyleColors::Primary) : FSlateColor(FStyleColors::Panel); })
			.OnClicked_Lambda([this, Index] { Reveal(Index); return FReply::Handled(); })
			.ToolTipText(FText::FromString(Row.Signature.CppSignature))
			[SNew(STextBlock).Text(FText::FromString(Row.Signature.Name)).HighlightText(Text)
				.OverflowPolicy(ETextOverflowPolicy::Ellipsis)]
		];
	}
	if (!Matches)
		Methods->AddSlot().Padding(5)[SNew(STextBlock).AutoWrapText(true).ColorAndOpacity(FSlateColor::UseSubduedForeground())
			.Text(Query.IsEmpty() ? LOCTEXT("Empty", "No supported C++ virtuals declared here. Select another base or browse its source.") :
				LOCTEXT("None", "No matching methods in this class."))];
	Methods->ScrollToStart();
}

bool SClingScriptBasePage::CanAddOverride() const
{
	return bValidDraft && !bDeclared && Source.Methods.IsValidIndex(SelectedMethod) &&
		Asset.IsValid() && Selected.IsValid() && Asset->ParentClass && Asset->ParentClass->IsChildOf(Selected.Get()) &&
		CanOverride.Get(false);
}

FReply SClingScriptBasePage::Override()
{
	if (CanAddOverride()) OnOverride.ExecuteIfBound(Source.Methods[SelectedMethod].Signature);
	return FReply::Handled();
}

FReply SClingScriptBasePage::OpenSource()
{
	if (auto* Script = UClingScriptBlueprintFactory::InlineParent(Selected.Get()))
	{
		if (GEditor) GEditor->GetEditorSubsystem<UAssetEditorSubsystem>()->OpenEditorForAsset(Script);
	}
	else if (Source.bHasSource && !Source.bScript)
		SClingCodeEditor::OpenExternalSource(Source.Path, Code->GetTextWidget()->GetCursorLocation().GetLineIndex(), 0);
	return FReply::Handled();
}

FReply SClingScriptBasePage::OnPreviewKeyDown(const FGeometry&, const FKeyEvent& Key)
{
	if (Key.IsControlDown() && Key.GetKey() == EKeys::F)
		return FReply::Handled().SetUserFocus(Search.ToSharedRef(), EFocusCause::SetDirectly);
	return FReply::Unhandled();
}

#undef LOCTEXT_NAMESPACE
