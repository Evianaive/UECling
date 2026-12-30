// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "Fonts/FontMeasure.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Text/ILayoutBlock.h"
#include "Framework/Text/RunUtils.h"
#include "Framework/Text/SlateTextRun.h"
#include "Misc/EngineVersionComparison.h"
#include "Rendering/SlateRenderer.h"

namespace CppSourceText
{
// Whitespace only. A tab still occupies one source character for edits,
// diagnostics and the clipboard. Use the same tab stops for layout, the
// caret and mouse hit tests, including a block split by a selection.
class FIndentRun final : public FSlateTextRun
{
public:
    FIndentRun(const FRunInfo& Info, const TSharedRef<const FString>& Line, const FTextBlockStyle& InStyle, FTextRange InRange)
        : FSlateTextRun(Info, Line, InStyle, InRange)
    {
    }

    FVector2D Measure(int32 First, int32 Last, float Scale, const FRunTextContext& Context) const override
    {
        FVector2D Extent = FSlateTextRun::Measure(First, Last, Scale, Context);
        if (Last > First)
        {
            const auto Metrics = FSlateApplication::Get().GetRenderer()->GetFontMeasureService();
            Extent.X = (Column(Last) - Column(First)) * Metrics->Measure(TEXT(" "), Style.Font, Scale).X;
        }
        return Extent;
    }

    FVector2D GetLocationAt(const TSharedRef<ILayoutBlock>& Block, int32 Offset, float Scale) const override
    {
        FVector2D Location = FSlateTextRun::GetLocationAt(Block, Offset, Scale);
        const auto Span = Block->GetTextRange();
        const auto Part = RunUtils::CalculateOffsetMeasureRange(Offset, Span, Block->GetTextContext().TextDirection);
        const int32 Columns = Column(Span.EndIndex) - Column(Span.BeginIndex);
        if (Columns > 0)
            Location.X = Origin(Block).X + Size(Block).X * (Column(Part.EndIndex) - Column(Part.BeginIndex)) / Columns;
        return Location;
    }

    int32 GetTextIndexAt(const TSharedRef<ILayoutBlock>& Block, const FVector2D& Location, float Scale,
        ETextHitPoint* const Hit) const override
    {
        const FVector2D At = Location - Origin(Block), Extent = Size(Block);
        if (At.X < 0 || At.X >= Extent.X || At.Y < 0 || At.Y >= Extent.Y) return INDEX_NONE;
        const auto Span = Block->GetTextRange();
        const auto Direction = Block->GetTextContext().TextDirection;
        const double Fraction = At.X / Extent.X;
        const int32 Start = Column(Span.BeginIndex);
        const double Target = Start + (Column(Span.EndIndex) - Start) *
            (Direction == TextBiDi::ETextDirection::LeftToRight ? Fraction : 1.0 - Fraction);
        int32 Index = Span.BeginIndex;
        for (int32 Col = Start; Index < Span.EndIndex; ++Index)
        {
            const int32 Next = Advance(Col, (*Text)[Index]);
            if (Target < (Col + Next) * 0.5) break;
            Col = Next;
        }
        if (Hit) *Hit = RunUtils::CalculateTextHitPoint(Index, Span, Direction);
        return Index;
    }

    TSharedRef<IRun> Clone() const override
    {
        return MakeShared<FIndentRun>(RunInfo, Text, Style, Range);
    }

private:
    static int32 Advance(int32 Col, TCHAR Ch) { return Col + (Ch == '\t' ? 4 - Col % 4 : 1); }
    int32 Column(int32 End) const
    {
        int32 Col = 0;
        for (int32 I = 0; I < End; ++I) Col = Advance(Col, (*Text)[I]);
        return Col;
    }
#if UE_VERSION_OLDER_THAN(5, 9, 0)
    static FVector2D Origin(const TSharedRef<ILayoutBlock>& B) { return B->GetLocationOffset(); }
    static FVector2D Size(const TSharedRef<ILayoutBlock>& B) { return B->GetSize(); }
#else
    static FVector2D Origin(const TSharedRef<ILayoutBlock>& B) { return FVector2D(B->GetLocation()); }
    static FVector2D Size(const TSharedRef<ILayoutBlock>& B) { return FVector2D(B->GetBlockSize()); }
#endif
};
}
