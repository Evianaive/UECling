#include "Asset/ClingTypedScriptEditor.h"

#include "ClingFileScriptWorkspace.h"
#include "InputCoreTypes.h"
#include "String/LexFromString.h"
#include "Widgets/Text/SMultiLineEditableText.h"
#include "Asset/ClingCppEditorHost.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SEditableTextBox.h"
#include "Widgets/SBoxPanel.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "ClingTypedScriptEditor"

TSharedRef<SWidget> FClingTypedScriptEditor::CreateSearchBar()
{
	return SNew(SHorizontalBox)
		.Visibility_Lambda([this] { return bShowFind ? EVisibility::Visible : EVisibility::Collapsed; })
		+ SHorizontalBox::Slot().FillWidth(1.f).Padding(6.f, 3.f)
		[
			SAssignNew(SearchBox, SEditableTextBox)
			.HintText_Lambda([this] { return bGoToLine ? LOCTEXT("Line", "Line number") : LOCTEXT("Find", "Find in current file"); })
			.SelectAllTextWhenFocused(true)
			.ClearKeyboardFocusOnCommit(false)
			.OnTextChanged(this, &FClingTypedScriptEditor::SearchChanged)
			.OnKeyDownHandler(this, &FClingTypedScriptEditor::OnEditorKey)
		]
		+ SHorizontalBox::Slot().FillWidth(1.f).Padding(0.f, 3.f, 6.f, 3.f)
		[
			SAssignNew(ReplaceBox, SEditableTextBox)
			.Visibility_Lambda([this] { return bShowReplace ? EVisibility::Visible : EVisibility::Collapsed; })
			.HintText(LOCTEXT("Replacement", "Replace with"))
			.ClearKeyboardFocusOnCommit(false)
			.OnKeyDownHandler(this, &FClingTypedScriptEditor::OnEditorKey)
		]
		+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(5.f, 0.f)
		[
			SNew(STextBlock).Text_Lambda([this]
			{
				return bGoToLine || LastQuery.IsEmpty() ? FText::GetEmpty() :
					FText::Format(LOCTEXT("MatchCount", "{0} matches"), MatchCount);
			})
		]
		+ SHorizontalBox::Slot().AutoWidth().Padding(2.f)
		[
			SNew(SButton).Text(LOCTEXT("Previous", "Previous"))
			.Visibility_Lambda([this] { return bGoToLine ? EVisibility::Collapsed : EVisibility::Visible; })
			.OnClicked(this, &FClingTypedScriptEditor::FindNext, true)
		]
		+ SHorizontalBox::Slot().AutoWidth().Padding(2.f)
		[
			SNew(SButton).Text_Lambda([this] { return bGoToLine ? LOCTEXT("Go", "Go") : LOCTEXT("Next", "Next"); })
			.OnClicked(this, &FClingTypedScriptEditor::FindNext, false)
		]
		+ SHorizontalBox::Slot().AutoWidth().Padding(2.f)
		[
			SNew(SButton).Text(LOCTEXT("Replace", "Replace"))
			.Visibility_Lambda([this] { return bShowReplace ? EVisibility::Visible : EVisibility::Collapsed; })
			.OnClicked(this, &FClingTypedScriptEditor::ReplaceNext)
		]
		+ SHorizontalBox::Slot().AutoWidth().Padding(2.f)
		[
			SNew(SButton).Text(LOCTEXT("CloseSearch", "Close")).OnClicked(this, &FClingTypedScriptEditor::HideFind)
		];
}

void FClingTypedScriptEditor::Navigate(FTextLocation Location)
{
	if (!Sources.IsValidIndex(SelectedSource) || !SourceEditor)
	{
		return;
	}
	TArray<FString> Lines;
	Sources[SelectedSource].Text.ParseIntoArrayLines(Lines, false);
	const int32 Line = FMath::Clamp(Location.GetLineIndex(), 0, FMath::Max(0, Lines.Num() - 1));
	const int32 Length = Lines.IsValidIndex(Line) ? Lines[Line].Len() : 0;
	if (Line < HiddenLines) ExpandIncludes();
	const FTextLocation Target(Line - HiddenLines, FMath::Clamp(Location.GetOffset(), 0, Length));
	SourceEditor->GoTo(Target);
	SourceEditor->ScrollTo(Target);
}

FReply FClingTypedScriptEditor::ShowFind(bool bReplace, bool bLine)
{
	if (!bLine) ExpandIncludes();
	bShowFind = true;
	bShowReplace = bReplace;
	bGoToLine = bLine;
	const FString Selection = SourceEditor->GetSelectedText().ToString();
	const FText Query = FText::FromString(bLine ? FString::FromInt(FileCaret().GetLineIndex() + 1)
		: (Selection.IsEmpty() || Selection.Contains(TEXT("\n")) ? LastQuery : Selection));
	SearchBox->SetText(Query);
	SearchChanged(Query);
	return FReply::Handled().SetUserFocus(SearchBox.ToSharedRef());
}

FReply FClingTypedScriptEditor::HideFind()
{
	bShowFind = bShowReplace = bGoToLine = false;
	SourceEditor->SetSearchText(FText::GetEmpty());
	return FReply::Handled().SetUserFocus(SourceEditor.ToSharedRef());
}

void FClingTypedScriptEditor::SearchChanged(const FText& Text)
{
	if (bGoToLine || !SourceEditor || !Sources.IsValidIndex(SelectedSource))
	{
		return;
	}
	LastQuery = Text.ToString();
	MatchCount = 0;
	const FString Code = Sources[SelectedSource].Text.Mid(HiddenPrefix.Len());
	for (int32 Start = 0; !LastQuery.IsEmpty() && Start < Code.Len();)
	{
		const int32 Match = Code.Find(LastQuery, ESearchCase::IgnoreCase, ESearchDir::FromStart, Start);
		if (Match == INDEX_NONE)
		{
			break;
		}
		++MatchCount;
		Start = Match + LastQuery.Len();
	}
	SourceEditor->BeginSearch(Text);
}

FReply FClingTypedScriptEditor::FindNext(bool bReverse)
{
	if (bGoToLine)
	{
		int32 Line = 0;
		const FString Text = SearchBox->GetText().ToString().TrimStartAndEnd();
		if (LexTryParseString(Line, *Text) && Line > 0)
		{
			Navigate(FTextLocation(Line - 1, 0));
			return HideFind();
		}
		return FReply::Handled();
	}
	if (!bShowFind)
	{
		return ShowFind(false, false);
	}
	if (!LastQuery.IsEmpty())
	{
		SourceEditor->AdvanceSearch(bReverse);
	}
	return FReply::Handled();
}

FReply FClingTypedScriptEditor::ReplaceNext()
{
	if (bShowReplace && !LastQuery.IsEmpty() &&
		SourceEditor->GetSelectedText().ToString().Equals(LastQuery, ESearchCase::IgnoreCase))
	{
		SourceEditor->InsertTextAtCursor(ReplaceBox->GetText());
		SearchChanged(SearchBox->GetText());
		return FReply::Handled();
	}
	return FindNext(false);
}

FReply FClingTypedScriptEditor::SaveAndBuild()
{
	if (HasSourceEdits())
	{
		SaveAsset_Execute();
	}
	else
	{
		ClingFileScripts::RequestBuild();
	}
	return FReply::Handled();
}

FReply FClingTypedScriptEditor::OnEditorKey(const FGeometry&, const FKeyEvent& Event)
{
	const FKey Key = Event.GetKey();
	if (CppEditor && !CppEditor->IsLanguageServerReady() &&
		(Key == EKeys::F12 || (Event.IsControlDown() && Key == EKeys::SpaceBar)))
	{
		const FText Status = CppEditor->GetServerStatus();
		if (Conflicts.IsEmpty())
		{
			Notice = FText::Format(LOCTEXT("CliceSetup", "For completion and navigation, launch the Editor with -Clice=<path to clice.exe>. {0}"), Status);
		}
		return FReply::Handled();
	}
	if (Event.IsControlDown() && !Event.IsAltDown())
	{
		if (Key == EKeys::F || Key == EKeys::H || Key == EKeys::G)
		{
			return ShowFind(Key == EKeys::H, Key == EKeys::G);
		}
		if (Key == EKeys::S && !Event.IsShiftDown())
		{
			SaveAsset_Execute();
			return FReply::Handled();
		}
	}
	if (Key == EKeys::F7)
	{
		return SaveAndBuild();
	}
	if (Key == EKeys::F3)
	{
		return FindNext(Event.IsShiftDown());
	}
	if (bShowFind && Key == EKeys::Escape)
	{
		return HideFind();
	}
	if (bShowFind && Key == EKeys::Enter)
	{
		if (bShowReplace && ReplaceBox->HasKeyboardFocus())
		{
			return ReplaceNext();
		}
		if (SearchBox->HasKeyboardFocus())
		{
			return FindNext(Event.IsShiftDown());
		}
	}
	return FReply::Unhandled();
}

#undef LOCTEXT_NAMESPACE
