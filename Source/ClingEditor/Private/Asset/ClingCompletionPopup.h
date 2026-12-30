// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "Brushes/SlateNoResource.h"
#include "Brushes/SlateRoundedBoxBrush.h"
#include "Framework/Text/SlateTextLayout.h"
#include "Styling/CoreStyle.h"
#include "Types/ISlateMetaData.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/SMultiLineEditableText.h"
#include "Widgets/Text/STextBlock.h"

// Shared, header-only presentation. Either plugin can be built on its own.
// Optional Slate metadata makes layout available while a hosted service is
// offline, without changing the Hosted.v1 or Fragment.v1 vtables.
struct FCppCompletionLayoutV1 final : ISlateMetaData
{
    SLATE_METADATA_TYPE(FCppCompletionLayoutV1, ISlateMetaData)
    TWeakPtr<FSlateTextLayout> Layout;
    // Only a call inserted by this editor owns a closing parenthesis.
    int32 CallLine = INDEX_NONE;
    FString BeforeArguments, AfterArguments;
};

// Optional, immutable names known to the host before their headers are in
// the document. The active editor owns the only popup and the host owns
// include insertion. Keep this separate from both v1 editor interfaces.
struct FCppCompletionHintsV1 final : ISlateMetaData
{
    SLATE_METADATA_TYPE(FCppCompletionHintsV1, ISlateMetaData)
    struct FEntry { FString Name, Parameters, Header; };
    TArray<FEntry> Entries;
};

// Adding lines above the caret invalidates LSP ranges but leaves the
// partially typed identifier intact. Let the active editor requery it.
struct FCppCompletionPrefixEditV1 final : ISlateMetaData
{
    SLATE_METADATA_TYPE(FCppCompletionPrefixEditV1, ISlateMetaData)
    DECLARE_DELEGATE_OneParam(FApply, TFunctionRef<void()>);
    FApply Apply;
};

namespace CppCompletionPopup
{
inline constexpr int32 VisibleRows = 7;
inline constexpr float RowHeight = 26.f;
inline constexpr float FooterHeight = 23.f;
inline constexpr float SignatureHeight = 34.f;
inline constexpr float Width = 490.f;

inline void RememberCall(const SMultiLineEditableText& Input)
{
    const auto Info = Input.GetMetaData<FCppCompletionLayoutV1>();
    if (!Info) return;
    const auto At = Input.GetCursorLocation();
    FString Line;
    Input.GetCurrentTextLine(Line);
    const int32 Col = At.GetOffset();
    if (Col <= 0 || Col >= Line.Len() || Line[Col-1] != '(' || Line[Col] != ')') return;
    Info->CallLine = At.GetLineIndex();
    Info->BeforeArguments = Line.Left(Col);
    Info->AfterArguments = Line.Mid(Col);
}

inline bool AdvanceClosing(SMultiLineEditableText& Input, const FCharacterEvent& Event)
{
    if (Event.GetCharacter() != ')' || Event.IsControlDown() || Event.IsAltDown() || Input.IsTextReadOnly()) return false;
    const auto Info = Input.GetMetaData<FCppCompletionLayoutV1>();
    if (!Info || Info->CallLine == INDEX_NONE || !Input.GetSelectedText().IsEmpty()) return false;
    const auto At = Input.GetCursorLocation();
    FString Line;
    Input.GetCurrentTextLine(Line);
    if (Info->CallLine != At.GetLineIndex() || !Line.StartsWith(Info->BeforeArguments, ESearchCase::CaseSensitive) ||
        !Line.EndsWith(Info->AfterArguments, ESearchCase::CaseSensitive))
    {
        Info->CallLine = INDEX_NONE;
        return false;
    }
    if (At.GetOffset() != Line.Len() - Info->AfterArguments.Len() || At.GetOffset() < Info->BeforeArguments.Len()) return false;
    // In Credit((7|) the first ')' belongs to the inner expression. Leave
    // incomplete literals and comments alone as well.
    int32 Depth = 0;
    TCHAR Quote = 0;
    for (int32 I = Info->BeforeArguments.Len(); I < At.GetOffset(); ++I)
    {
        const TCHAR C = Line[I];
        if (Quote)
        {
            if (C == '\\') ++I;
            else if (C == Quote) Quote = 0;
        }
        else if (C == '"' || C == '\'') Quote = C;
        else if (C == '/' && (Line[I+1] == '/' || Line[I+1] == '*')) return false;
        else if (C == '(') ++Depth;
        else if (C == ')' && --Depth < 0) return false;
    }
    if (Depth || Quote) return false;
    Info->CallLine = INDEX_NONE;
    Input.GoTo(FTextLocation(At.GetLineIndex(), At.GetOffset() + 1));
    return true;
}

inline float Height(int32 Count)
{
    return Count > 0 ? FMath::Min(VisibleRows, Count) * RowHeight + FooterHeight + 8.f : SignatureHeight;
}

inline FMargin Place(const FGeometry& Overlay, const SMultiLineEditableText& Input,
    const FTextLocation& Caret, int32 Prefix, int32 Count, double HintWidth = 0.)
{
    const auto Info = Input.GetMetaData<FCppCompletionLayoutV1>();
    const auto Layout = Info ? Info->Layout.Pin() : nullptr;
    const auto& Geo = Input.GetCachedGeometry();
    const FVector2D Size = Geo.GetLocalSize();
    const FVector2D Min = Overlay.AbsoluteToLocal(Geo.LocalToAbsolute(FVector2D::ZeroVector));
    const FVector2D Max = Overlay.AbsoluteToLocal(Geo.LocalToAbsolute(Size));
    const double Left = FMath::Max(0., Min.X), Top = FMath::Max(0., Min.Y);
    const double Right = FMath::Min(Overlay.GetLocalSize().X, Max.X);
    const double Bottom = FMath::Min(Overlay.GetLocalSize().Y, Max.Y);
    const double DesiredWidth = Count || HintWidth < 1. ? Width : FMath::Clamp(HintWidth + 3., 200., 660.);
    const double BoxWidth = FMath::Min(DesiredWidth, Right - Left);
    if (BoxWidth < 1. || Bottom <= Top) return {};
    const double Desired = Height(Count);
    if (!Layout)
    {
        // Older hosts expose just the widget. Keep their fallback inside the
        // text area without changing the document's layout or guessing a font.
        const double H = FMath::Min(Desired, Bottom - Top);
        return FMargin(Left, Bottom - H, BoxWidth, H);
    }
    const float Scale = Layout->GetScale();
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
    const int32 Index = Layout->GetLineViewIndexForTextLocation(Layout->GetLineViews(), Caret, true);
#else
    const int32 Index = Layout->GetLineViewIndexForTextLocation(Caret, true);
#endif
    if (Scale <= 0.f || !Layout->GetLineViews().IsValidIndex(Index)) return {};
    const auto& Line = Layout->GetLineViews()[Index];
#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION < 9
    // 5.8 applies the scaled margin and scroll to each line view in place.
    const double Y = Line.Offset.Y / Scale;
    const double StartX = Line.Offset.X / Scale;
#else
    const double Y = (Line.OffsetY + Layout->GetVerticalDisplayOffset()) / Scale;
    const double StartX = Layout->GetMargin().Left - Layout->GetScaledScrollOffset().X / Scale;
#endif
    const double Base = Y + Line.Size.Y / Scale;
    auto Column = [&](int32 Offset) -> double
    {
        return Offset > 0 ? FVector2D(Layout->GetLocationAt(FTextLocation(Caret.GetLineIndex(), Offset), true)).X / Scale
            : StartX;
    };
    const double X = Column(Caret.GetOffset());
    if (X < -1. || X > Size.X + 1. || Base <= 0. || Y >= Size.Y) return {};
    // Anchor to the start of the typed word so filtering never chases the caret.
    const double Origin = Column(FMath::Max(0, Caret.GetOffset() - Prefix));
    const FVector2D Above = Overlay.AbsoluteToLocal(Geo.LocalToAbsolute(FVector2D(Origin, Y)));
    const FVector2D Below = Overlay.AbsoluteToLocal(Geo.LocalToAbsolute(FVector2D(Origin, Base)));
    const double Gap = 3.;
    const double Up = Above.Y - Gap - Top, Down = Bottom - Below.Y - Gap;
    const bool bAbove = Count == 0 ? Up >= Desired || Up > Down : Down < Desired && Up > Down;
    const double Available = bAbove ? Up : Down;
    if (Available < Height(Count ? 1 : 0)) return {};
    const double H = FMath::Min(Available, Desired);
    return FMargin(FMath::Clamp(Above.X, Left, Right - BoxWidth),
        bAbove ? Above.Y - Gap - H : Below.Y + Gap, BoxWidth, H);
}

inline const FSlateBrush* Frame()
{
    static const FSlateRoundedBoxBrush Brush(FLinearColor(.019f,.024f,.033f), 5.f,
        FLinearColor(.110f,.144f,.195f), 1.f);
    return &Brush;
}

inline const FTableRowStyle* RowStyle()
{
    static const FTableRowStyle Style = []
    {
        auto Result = FCoreStyle::Get().GetWidgetStyle<FTableRowStyle>("TableView.Row");
        const FSlateRoundedBoxBrush Selected(FLinearColor(.036f,.124f,.233f), 3.f);
        const FSlateRoundedBoxBrush Hovered(FLinearColor(.045f,.064f,.093f), 3.f);
        const FSlateNoResource Empty;
        Result.SetActiveBrush(Selected).SetInactiveBrush(Selected)
            .SetActiveHoveredBrush(Selected).SetInactiveHoveredBrush(Selected)
            .SetEvenRowBackgroundBrush(Empty).SetOddRowBackgroundBrush(Empty)
            .SetEvenRowBackgroundHoveredBrush(Hovered).SetOddRowBackgroundHoveredBrush(Hovered)
            .SetSelectorFocusedBrush(Empty);
        return Result;
    }();
    return &Style;
}

inline TSharedRef<SWidget> Row(const FString& Name, const FString& Args, const FString& Description,
    const FString& Kind, FLinearColor Accent)
{
    const auto Mono = FCoreStyle::GetDefaultFontStyle("Mono", 10);
    return SNew(SBox).HeightOverride(RowHeight).Clipping(EWidgetClipping::ClipToBounds)
    [
        SNew(SHorizontalBox)
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(8,0,5,0)
        [SNew(SBox).MinDesiredWidth(34)
            [SNew(STextBlock).Text(FText::AsCultureInvariant(Kind)).Font(FCoreStyle::GetDefaultFontStyle("Bold", 8))
                .ColorAndOpacity(Accent)]]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
        [SNew(SBox).MaxDesiredWidth(285)
            [SNew(STextBlock).Text(FText::AsCultureInvariant(Name)).Font(Mono)
                .ColorAndOpacity(FLinearColor(.92f,.95f,1.f)).OverflowPolicy(ETextOverflowPolicy::Ellipsis)]]
        + SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center).Padding(0,0,10,0)
        [SNew(STextBlock).Text(FText::AsCultureInvariant(Args)).Font(Mono)
            .ColorAndOpacity(FLinearColor(.62f,.74f,.89f)).OverflowPolicy(ETextOverflowPolicy::Ellipsis)]
        + SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0,0,10,0)
        [SNew(SBox).MaxDesiredWidth(150)
            [SNew(STextBlock).Text(FText::AsCultureInvariant(Description)).Font(FCoreStyle::GetDefaultFontStyle("Regular", 9))
                .ColorAndOpacity(FLinearColor(.51f,.66f,.78f)).OverflowPolicy(ETextOverflowPolicy::Ellipsis)]]
    ];
}

inline TSharedRef<SWidget> List(const TSharedRef<SWidget>& Items, TAttribute<FText> Position, TAttribute<FText> Keys)
{
    return SNew(SBorder).BorderImage(Frame()).Padding(4)
    [
        SNew(SVerticalBox)
        + SVerticalBox::Slot().FillHeight(1)[Items]
        + SVerticalBox::Slot().AutoHeight()
        [SNew(SBox).HeightOverride(FooterHeight).Padding(FMargin(8,3,8,0)).VAlign(VAlign_Center)
            [SNew(SHorizontalBox)
                + SHorizontalBox::Slot().FillWidth(1)
                [SNew(STextBlock).Text(Position).Font(FCoreStyle::GetDefaultFontStyle("Regular", 9))
                    .ColorAndOpacity(FLinearColor(.47f,.57f,.71f)).OverflowPolicy(ETextOverflowPolicy::Ellipsis)]
                + SHorizontalBox::Slot().AutoWidth()
                [SNew(STextBlock).Text(Keys).Font(FCoreStyle::GetDefaultFontStyle("Regular", 9))
                    .ColorAndOpacity(FLinearColor(.62f,.70f,.80f))]]]
    ];
}

inline TSharedRef<SWidget> Signature(const FString& Label, int32 Start, int32 End)
{
    const bool bActive = Start >= 0 && Start < End && End <= Label.Len();
    const auto Mono = FCoreStyle::GetDefaultFontStyle("Mono", 10);
    return SNew(SBorder).BorderImage(Frame()).Padding(10,4).VAlign(VAlign_Center)
        .ToolTipText(FText::AsCultureInvariant(Label)).Clipping(EWidgetClipping::ClipToBounds)
    [
        SNew(SHorizontalBox)
        + SHorizontalBox::Slot().AutoWidth()
        [SNew(STextBlock).Font(Mono).Text(FText::AsCultureInvariant(bActive ? Label.Left(Start) : Label))
            .ColorAndOpacity(FLinearColor(.72f,.80f,.94f))]
        + SHorizontalBox::Slot().AutoWidth()
        [SNew(STextBlock).Font(Mono).Text(FText::AsCultureInvariant(bActive ? Label.Mid(Start, End - Start) : FString()))
            .ColorAndOpacity(FLinearColor(.99f,.75f,.31f))]
        + SHorizontalBox::Slot().FillWidth(1)
        [SNew(STextBlock).Font(Mono).Text(FText::AsCultureInvariant(bActive ? Label.Mid(End) : FString()))
            .ColorAndOpacity(FLinearColor(.72f,.80f,.94f)).OverflowPolicy(ETextOverflowPolicy::Ellipsis)]
    ];
}
}
