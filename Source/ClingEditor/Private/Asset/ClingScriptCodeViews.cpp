#include "Asset/SClingScriptViews.h"
#include "ClingScriptBlueprint.h"
#include "Framework/Application/SlateApplication.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Widgets/Layout/SBox.h"

namespace ClingScriptPreview
{
static int32 Offset(const FString& Text, FTextLocation Point)
{
	int32 Start = 0;
	for (int32 Line = 0; Line < Point.GetLineIndex(); ++Line)
	{
		const int32 End = Text.Find(TEXT("\n"), ESearchCase::CaseSensitive, ESearchDir::FromStart, Start);
		if (End == INDEX_NONE) return Text.Len();
		Start = End + 1;
	}
	return FMath::Min(Start + Point.GetOffset(), Text.Len());
}

static FTextLocation Location(const FString& Text, int32 Offset)
{
	int32 Row = 0, Start = 0;
	for (int32 I = 0; I < Offset; ++I)
		if (Text[I] == '\n') { ++Row; Start = I + 1; }
	return FTextLocation(Row, Offset - Start);
}

// Only insert around the parsed signature. The body and non-reflected helpers
// remain verbatim, including code that happens to contain the method's name.
static bool Expand(const FClingScriptDocument& Doc, FClingMethodSource& Out, FString& Error)
{
	int32 Copied = 0;
	for (const auto& M : Doc.Members)
	{
		if (!M.bMethod) continue;
		if (!M.IsCppOnly())
		{
			FClingMethodSignature Impl = M;
			Impl.Name += TEXT("_Implementation");
			if (Doc.Find(Impl.Name))
			{
				Error = TEXT("Implementation preview conflicts with an existing member: ") + Impl.Name;
				return false;
			}
			for (auto& Param : Impl.Parameters) Param.Default.Reset();
			int32 Start = M.DeclarationOffset;
			while (Start && (Doc.Text[Start - 1] == ' ' || Doc.Text[Start - 1] == '\t')) --Start;
			const FString Indent = Doc.Text.Mid(Start, M.DeclarationOffset - Start);
			if (M.bOverride)
			{
				Out.Code += Doc.Text.Mid(Copied, M.DeclarationOffset - Copied);
				Out.Code += TEXT("virtual ") + Impl.Declaration(true) + TEXT(" override");
			}
			else
			{
				Out.Code += Doc.Text.Mid(Copied, M.SpecifiersEnd - 1 - Copied);
				Out.Code += TEXT(", BlueprintNativeEvent");
				Out.Code += Doc.Text.Mid(M.SpecifiersEnd - 1, M.SignatureEnd - M.SpecifiersEnd + 1);
				Out.Code += TEXT(";\n") + Indent + TEXT("virtual ") + Impl.Declaration(true);
			}
			Copied = M.SignatureEnd;
		}
		Out.BodyOffsets.Add(M.Name, Out.Code.Len() + M.Begin - Copied);
	}
	Out.Code += Doc.Text.Mid(Copied);
	return true;
}
}

void SClingScriptViews::ResetPreview()
{
	Level = ELevel::Source;
	PreviewText.Reset();
	BodyOffsets.Reset();
	TextArea.Reset();
	SourceEditor.Reset();
}

void SClingScriptViews::SetLevel(ELevel Target)
{
	if (!Asset.IsValid() || View != EView::Text || !TextArea || !Code || Target == Level) return;
	using namespace ClingScriptPreview;
	if (Target == ELevel::Source)
	{
		Level = Target;
		PreviewText.Reset();
		BodyOffsets.Reset();
		Code = MoveTemp(SourceEditor);
		TextArea->SetContent(Code.ToSharedRef());
	}
	else
	{
		if (Level == ELevel::Source) SyncEditorIncludes();
		if (!ReadDraft()) return;
		FClingMethodSource Next;
		FString Error;
		if (!(Target == ELevel::Expanded ? Expand(Doc, Next, Error) : Doc.PreviewWorker(*Asset, Next, Error)))
		{
			SetStatus(FText::FromString(Error), true);
			return;
		}
		const int32 Cursor = Offset(Level == ELevel::Source ? Doc.Text : PreviewText, Code->GetCursorLocation());
		FTextLocation Destination(0, 0);
		for (const auto& M : Doc.Members)
		{
			const int32* Begin = Level == ELevel::Source ? &M.Begin : BodyOffsets.Find(M.Name);
			const int32* To = Next.BodyOffsets.Find(M.Name);
			if (!Begin || !To || Cursor < (Level == ELevel::Source ? M.DeclarationOffset : *Begin) ||
				Cursor > *Begin + M.End - M.Begin) continue;
			Destination = Location(Next.Code, *To + FMath::Max(0, Cursor - *Begin));
			break;
		}
		if (Level == ELevel::Source) SourceEditor = Code;
		Level = Target;
		PreviewText = MoveTemp(Next.Code);
		BodyOffsets = MoveTemp(Next.BodyOffsets);
		// No OnTextChanged or asset save callback on either projection.
		SClingCodeEditor::FBuildContext Context;
		if (Level == ELevel::Expanded) Context.BindSP(this, &SClingScriptViews::BuildContext);
		TextArea->SetContent(
			SAssignNew(Code, SClingCodeEditor)
			.DocumentKey(Asset->GetPathName() + (Level == ELevel::Expanded ? TEXT(".expanded") : TEXT(".worker")))
			.BuildContext(Context)
			.IsReadOnly(true)
			.Text(FText::FromString(PreviewText)));
		JumpTo(Destination.GetLineIndex(), Destination.GetOffset());
	}
	bFinding = false;
	DismissSuggestions();
	if (FSlateApplication::IsInitialized()) FSlateApplication::Get().SetKeyboardFocus(Code->GetTextWidget());
}

FReply SClingScriptViews::RevealSource()
{
	if (Level == ELevel::Source || !Asset.IsValid() || !Code) return FReply::Handled();
	using namespace ClingScriptPreview;
	const int32 Cursor = Offset(PreviewText, Code->GetCursorLocation());
	if (!Doc.Text.Equals(FClingScriptDocument::Read(*Asset), ESearchCase::CaseSensitive))
	{
		OpenDocument();
		return FReply::Handled();
	}
	for (const auto& M : Doc.Members)
	{
		const int32* Begin = BodyOffsets.Find(M.Name);
		if (!Begin || Cursor < *Begin || Cursor > *Begin + M.End - M.Begin) continue;
		const auto To = Location(Doc.Text, M.Begin + Cursor - *Begin);
		SetLevel(ELevel::Source);
		JumpTo(To.GetLineIndex(), To.GetOffset());
		return FReply::Handled();
	}
	SetStatus(INVTEXT("Place the cursor inside a method body to go to its source."));
	return FReply::Handled();
}
