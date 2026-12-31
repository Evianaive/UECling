#include "Asset/SClingScriptViews.h"
#include "Asset/ClingCompletionPopup.h"

#include "Asset/SClingMethodForm.h"
#include "ClingScriptBlueprint.h"
#include "Containers/Ticker.h"
#include "Framework/Application/SlateApplication.h"
#include "ScopedTransaction.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Styling/AppStyle.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SSearchBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SConstraintCanvas.h"
#include "Widgets/SOverlay.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "ClingScriptAssistance"

namespace ClingAssistance
{
static int32 CaretOffset(const FString& Text, const FTextLocation& Caret)
{
	int32 Row = 0, Start = 0;
	while (Start < Text.Len() && Row < Caret.GetLineIndex())
		if (Text[Start++] == '\n') ++Row;
	return FMath::Min(Text.Len(), Start + Caret.GetOffset());
}

static bool Follows(const FString& Line, int32 Offset, TCHAR Char)
{
	while (Offset < Line.Len() && FChar::IsWhitespace(Line[Offset])) ++Offset;
	return Offset < Line.Len() && Line[Offset] == Char;
}
}

FString SClingScriptViews::WithAssistedIncludes(FString Text) const
{
	if (AssistedIncludes.IsEmpty()) return Text;
	const auto Block = ClingTypedScriptAssets::ReadIncludes(Text);
	if (Block.bSafe) Text.InsertAt(Block.Insert, AssistedIncludes);
	return Text;
}

void SClingScriptViews::DiscoverIncludes(const FString& Previous, const FString& Input)
{
	AssistNotice.Reset();
	if (!bAutoInclude || !Asset.IsValid()) return;
	Catalog.Refresh(*Asset);
	const FString Updated = WithAssistedIncludes(Input);
	auto Edit = Catalog.Includes(Previous, Updated);
	if (!ChosenHeaders.IsEmpty())
	{
		const auto Block = ClingTypedScriptAssets::ReadIncludes(Updated);
		if (Block.bSafe)
		{
			for (const auto& Path : ChosenHeaders)
			{
				const FString Directive = TEXT("#include \"") + Path + TEXT("\"\n");
				if (!Block.Paths.Contains(Path) && !Edit.Insert.Contains(Directive)) Edit.Insert += Directive;
			}
		}
	}
	if (!Edit.Insert.IsEmpty())
	{
		AssistedIncludes += Edit.Insert;
		if (View == EView::Members)
		{
			// The body widget cannot show or edit includes. Let the same document
			// change carry the new prefix to the language service before it handles completion.
			if (const auto Editor = ActiveEditor(); Editor && Editor->GetHosted())
			{
				FString Before, After;
				BuildContext(Before, After);
				if (Before.Contains(Edit.Insert)) Editor->UpdateFragmentPrefix(MoveTemp(Before));
			}
		}
		AssistNotice = (MethodForm ? TEXT("Pending until Apply: ") : TEXT("Added to draft: ")) + Edit.Insert.TrimEnd();
	}
	if (!Edit.Ambiguous.IsEmpty())
		AssistNotice += TEXT(" Multiple headers define ") + Edit.Ambiguous + TEXT(". Choose the include in C++ Source.");
}

void SClingScriptViews::SyncEditorIncludes()
{
	// Never replace a Slate document inside its OnTextChanged callback. The asset
	// already contains the full draft. Apply the matching line edit before paint.
	if (View != EView::Text || Level != ELevel::Source || !Code || AssistedIncludes.IsEmpty() || !Asset.IsValid()) return;
	const auto Widget = Code->GetTextWidget();
	const FString Original = Code->GetText().ToString();
	const auto Block = ClingTypedScriptAssets::ReadIncludes(Original);
	if (!Block.bSafe || !WithAssistedIncludes(Original).Replace(TEXT("\r\n"), TEXT("\n")).Equals(
		FClingScriptDocument::Read(*Asset).Replace(TEXT("\r\n"), TEXT("\n")), ESearchCase::CaseSensitive)) return;
	int32 First = 0, Added = 0;
	for (int32 I = 0; I < Block.Insert; ++I) if (Original[I] == '\n') ++First;
	for (const TCHAR C : AssistedIncludes) if (C == '\n') ++Added;
	const auto Old = Code->GetCursorLocation();
	TGuardValue<bool> Guard(bUpdating, true);
	const auto Insert = [&]
	{
		Widget->GoTo(FTextLocation(First, 0));
		Widget->InsertTextAtCursor(AssistedIncludes);
		AssistedIncludes.Reset();
		// Move the editor-owned ')' along with the text of the call.
		if (auto Info = Widget->GetMetaData<FCppCompletionLayoutV1>(); Info && Info->CallLine >= First)
			Info->CallLine += Added;
		const FTextLocation New(Old.GetLineIndex() + (Old.GetLineIndex() >= First ? Added : 0), Old.GetOffset());
		Widget->GoTo(New);
		Widget->ScrollTo(New);
	};
	const auto PrefixEdit = Widget->GetMetaData<FCppCompletionPrefixEditV1>();
	if (!PrefixEdit || !PrefixEdit->Apply.ExecuteIfBound(Insert)) Insert();
}

FReply SClingScriptViews::FixIncludes()
{
	if (!CanEdit() || HasSignatureForm()) return FReply::Handled();
	Catalog.Refresh(*Asset, true);
	const FString Current = FClingScriptDocument::Read(*Asset);
	const auto Edit = Catalog.Includes(FString(), Current);
	if (!Edit.Count)
	{
		SetStatus(Edit.Ambiguous.IsEmpty() ? LOCTEXT("None", "No unambiguous missing headers found.")
			: FText::FromString(TEXT("Choose the header for ") + Edit.Ambiguous + TEXT(" in C++ Source.")));
		return FReply::Handled();
	}
	FScopedTransaction Transaction(LOCTEXT("Fix", "Add missing Script Blueprint includes"));
	FString Updated = Current;
	Updated.InsertAt(Edit.Offset, Edit.Insert);
	FClingScriptDocument::SetDraft(*Asset, Updated);
	AssistedIncludes += Edit.Insert;
	SyncEditorIncludes();
	SetStatus(FText::FromString(TEXT("Added to draft: ") + Edit.Insert.TrimEnd()));
	RefreshSuggestions();
	return FReply::Handled();
}

bool SClingScriptViews::HasLanguageCompletion() const
{
	const auto Editor = ActiveEditor();
	return Editor && Editor->HasLanguageCompletion();
}

bool SClingScriptViews::ShowAssistPanel() const
{
	if (bBrowser) return true;
	return !Suggestions.IsEmpty() && !HasLanguageCompletion();
}

void SClingScriptViews::Tick(const FGeometry& Geometry, double CurrentTime, float DeltaTime)
{
	SCompoundWidget::Tick(Geometry, CurrentTime, DeltaTime);
	if (bComponentsDirty) RefreshComponentDeclarations();
	if (Level != ELevel::Source) return;
	// The service can connect or fail while the caret is stationary. Watch the
	// current fragment, never a process-wide "plugin installed" flag.
	const auto Editor = ActiveEditor();
	const bool bReady = Editor && Editor->HasLanguageCompletion();
	const bool bLost = bHadLanguageService && !bReady;
	bHadLanguageService = bReady;
	if (bBrowser)
	{
		if (Editor && Editor->GetTextWidget()->HasKeyboardFocus()) DismissSuggestions();
		return;
	}
	if (!Suggestions.IsEmpty() || bManualPick)
	{
		const auto Field = Editor ? Editor->GetTextWidget() : nullptr;
		if (bReady || !Field || Editor != SuggestedEditor.Pin() || !Field->HasKeyboardFocus() ||
			(!bAssistQueued && (Editor->GetCursorLocation() != AssistLocation || !Field->GetSelectedText().IsEmpty())))
			DismissSuggestions();
	}
	if (bLost && Editor && Editor->GetTextWidget()->HasKeyboardFocus()) QueueAssistance();
}

void SClingScriptViews::QueueAssistance()
{
	// A new edit invalidates a previous arrow-key selection. Still sync the
	// draft's includes if the user dismisses before the next tick.
	bManualPick = false;
	bDismissQueuedPopup = false;
	if (bAssistQueued) return;
	bAssistQueued = true;
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateSPLambda(this, [this](float)
	{
		bAssistQueued = false;
		SyncEditorIncludes();
		const auto Editor = ActiveEditor();
		if (bBrowser || (!bDismissQueuedPopup && Editor && Editor->GetTextWidget()->HasKeyboardFocus() &&
			Editor->GetTextWidget()->GetSelectedText().IsEmpty() && !Editor->HasLanguageCompletion())) RefreshSuggestions();
		else DismissSuggestions();
		return false;
	}));
}

void SClingScriptViews::DismissSuggestions()
{
	bManualPick = bBrowser = false;
	SuggestedEditor.Reset();
	Suggestions.Reset();
	if (SuggestionList) SuggestionList->RequestListRefresh();
	if (BrowserList) BrowserList->RequestListRefresh();
}

void SClingScriptViews::ResetAssistance()
{
	DismissSuggestions();
	bHadLanguageService = false;
	AssistedIncludes.Reset();
	PreviousFormBody.Reset();
	AssistNotice.Reset();
}

FReply SClingScriptViews::ToggleBrowser()
{
	if (!Asset.IsValid()) return FReply::Handled();
	if (bBrowser)
	{
		DismissSuggestions();
		const auto Editor = ActiveEditor();
		return Editor ? FReply::Handled().SetUserFocus(Editor->GetTextWidget().ToSharedRef(), EFocusCause::SetDirectly) : FReply::Handled();
	}
	Catalog.Refresh(*Asset, true);
	SymbolSearch->SetText(FText::GetEmpty());
	bBrowser = true;
	RefreshSuggestions();
	return FReply::Handled().SetUserFocus(SymbolSearch.ToSharedRef(), EFocusCause::SetDirectly);
}

void SClingScriptViews::RefreshSuggestions()
{
	if (Level != ELevel::Source) return;
	if (!Asset.IsValid() || !SuggestionList) return;
	const auto Editor = ActiveEditor();
	// Manual project search can see persisted assets that a C++ document has
	// never included. It owns the search field, not completion in the document.
	if (!bBrowser && Editor && Editor->HasLanguageCompletion()) { DismissSuggestions(); return; }
	const bool bSource = Editor && (!MethodForm || MethodForm->IsEditingBody());
	if (!bSource && !bBrowser) { DismissSuggestions(); return; }
	Catalog.Refresh(*Asset);
	SuggestedEditor = bSource ? Editor : nullptr;
	FString Before;
	if (bSource)
	{
		AssistLocation = Editor->GetCursorLocation();
		if (MethodForm)
		{
			FClingMethodSignature Method;
			FString Error;
			if (MethodForm->TryRead(Method, Error)) Before = Method.Declaration(true, false) + TEXT("\n{\n");
		}
		else if (View == EView::Members)
		{
			if (const auto* Member = Doc.Find(Selected)) Before = Doc.Text.Left(Member->Begin);
		}
		const FString Text = Editor->GetText().ToString();
		Before += Text.Left(ClingAssistance::CaretOffset(Text, AssistLocation));
	}
	const FString Source = MethodForm ? WithAssistedIncludes(Doc.Text) : FClingScriptDocument::Read(*Asset);
	Suggestions = Catalog.Suggest(Before, Source, Doc, bBrowser, bBrowser ? SymbolSearch->GetText().ToString() : FString());
	if (!bSource)
	{
		for (const auto& Item : Suggestions)
		{
			Item->Insert.Reset();
			Item->Hint = TEXT("Open a method body or C++ Source to insert code.");
		}
	}
	const auto& List = bBrowser ? BrowserList : SuggestionList;
	List->ClearSelection();
	List->RequestListRefresh();
	if (!Suggestions.IsEmpty())
	{
		List->SetSelection(Suggestions[0], ESelectInfo::Direct);
		List->RequestScrollIntoView(Suggestions[0]);
		if (Suggestions[0]->bInsideCall)
		{
			const auto& First = *Suggestions[0];
			CallHint->SetContent(CppCompletionPopup::Signature(First.Symbol.Declaration, First.ArgStart, First.ArgEnd));
			bManualPick = false;
		}
	}
	else bManualPick = false;
}

void SClingScriptViews::UseSuggestion(FSuggestion Item)
{
	// A click can arrive after the language service connected but before Tick.
	if (!bBrowser && HasLanguageCompletion()) { DismissSuggestions(); return; }
	const auto Editor = ActiveEditor();
	if (!Item || !CanEdit() || !Editor || Item->Insert.IsEmpty() || Editor != SuggestedEditor.Pin() ||
		(MethodForm && !MethodForm->IsEditingBody()) || !Suggestions.Contains(Item)) return;
	const auto Text = Editor->GetTextWidget();
	const auto At = Text->GetCursorLocation();
	if (At != AssistLocation || !Text->GetSelectedText().IsEmpty()) { DismissSuggestions(); return; }
	FString Line;
	Text->GetCurrentTextLine(Line);
	const int32 First = At.GetOffset() - Item->Replace.Len();
	if (First < 0 || !Line.Mid(First, Item->Replace.Len()).Equals(Item->Replace, ESearchCase::CaseSensitive)) return;
	int32 Last = At.GetOffset();
	while (Last < Line.Len() && (FChar::IsAlnum(Line[Last]) || Line[Last] == '_')) ++Last;
	FString Value = Item->Insert;
	const bool bParens = Item->Symbol.IsCall() && Value.EndsWith(TEXT("()"));
	const bool bExisting = bParens && ClingAssistance::Follows(Line, Last, '(');
	if (bExisting) Value.LeftChopInline(2);
	ChosenHeaders = Item->Symbol.Dependencies;
	if (!Item->Symbol.Header.IsEmpty()) ChosenHeaders.AddUnique(Item->Symbol.Header);
	DismissSuggestions();
	Text->SelectText(FTextLocation(At.GetLineIndex(), First), FTextLocation(At.GetLineIndex(), Last));
	Text->InsertTextAtCursor(Value);
	ChosenHeaders.Reset();
	if (bParens && !bExisting && Item->Symbol.bArguments)
	{
		Text->GoTo(FTextLocation(At.GetLineIndex(), First + Value.Len() - 1));
		CppCompletionPopup::RememberCall(*Text);
	}
	FSlateApplication::Get().SetKeyboardFocus(Text, EFocusCause::SetDirectly);
}

FReply SClingScriptViews::HandleAssistKey(const FKeyEvent& Event)
{
	const auto Key = Event.GetKey();
	const auto Editor = ActiveEditor();
	const bool bFocus = Editor && Editor->GetTextWidget()->HasKeyboardFocus();
	const bool bComplete = Key == EKeys::SpaceBar && Event.IsControlDown() && !Event.IsAltDown();
	if (bComplete && Event.IsShiftDown()) return ToggleBrowser();
	if (bBrowser && bFocus) DismissSuggestions();
	// Never submit a second request, even when the language service has no candidates.
	if (!bBrowser && Editor && Editor->HasLanguageCompletion())
	{
		if (!Suggestions.IsEmpty() || bManualPick) DismissSuggestions();
		return FReply::Unhandled();
	}
	if (bComplete)
	{
		if (!bFocus) return FReply::Unhandled();
		bDismissQueuedPopup = false;
		RefreshSuggestions();
		bManualPick = !Suggestions.IsEmpty() && !Suggestions[0]->bInsideCall;
		return FReply::Handled();
	}
	if (Key == EKeys::Escape && bFocus && bAssistQueued && !bBrowser)
	{
		bDismissQueuedPopup = true;
		DismissSuggestions();
		return FReply::Handled();
	}
	if (!bBrowser && Suggestions.IsEmpty()) return FReply::Unhandled();
	if (Key == EKeys::Escape)
	{
		if (bBrowser) return ToggleBrowser();
		DismissSuggestions();
		return FReply::Handled();
	}
	if (Suggestions.IsEmpty() || (!bBrowser && (!bFocus || Suggestions[0]->bInsideCall))) return FReply::Unhandled();
	if (Event.IsControlDown() || Event.IsAltDown() || Event.IsShiftDown()) return FReply::Unhandled();
	if (!bBrowser && (Editor->GetCursorLocation() != AssistLocation || !Editor->GetTextWidget()->GetSelectedText().IsEmpty()))
	{
		DismissSuggestions();
		return FReply::Unhandled();
	}
	const auto& List = bBrowser ? BrowserList : SuggestionList;
	const auto SelectedItems = List->GetSelectedItems();
	const int32 Index = SelectedItems.IsEmpty() ? 0 : Suggestions.IndexOfByKey(SelectedItems[0]);
	if (Key == EKeys::Up || Key == EKeys::Down || Key == EKeys::PageUp || Key == EKeys::PageDown)
	{
		const int32 Step = Key == EKeys::PageUp || Key == EKeys::PageDown ? CppCompletionPopup::VisibleRows : 1;
		const int32 Next = FMath::Clamp(Index + (Key == EKeys::Up || Key == EKeys::PageUp ? -Step : Step), 0, Suggestions.Num() - 1);
		List->SetSelection(Suggestions[Next], ESelectInfo::Direct);
		List->RequestScrollIntoView(Suggestions[Next]);
		bManualPick = true;
		return FReply::Handled();
	}
	if ((Key == EKeys::Tab || (Key == EKeys::Enter && (bManualPick || bBrowser))) && Suggestions.IsValidIndex(Index) &&
		!Suggestions[Index]->Insert.IsEmpty())
	{
		UseSuggestion(Suggestions[Index]);
		return FReply::Handled();
	}
	return FReply::Unhandled();
}

FMargin SClingScriptViews::GetSuggestionPlacement() const
{
	const auto Editor = SuggestedEditor.Pin();
	if (!Editor || bBrowser || Suggestions.IsEmpty() || Editor->HasLanguageCompletion() || !EditorOverlay) return {};
	const auto Text = Editor->GetTextWidget();
	if (!Text || !Text->HasKeyboardFocus() || AssistLocation != Text->GetCursorLocation()) return {};
	const bool bHint = Suggestions[0]->bInsideCall;
	return CppCompletionPopup::Place(EditorOverlay->GetCachedGeometry(), *Text, AssistLocation,
		bHint ? 0 : Suggestions[0]->Replace.Len(), bHint ? 0 : Suggestions.Num(), bHint ? CallHint->GetDesiredSize().X : 0.);
}

TSharedRef<SWidget> SClingScriptViews::MakeEditorArea()
{
	auto Items = SAssignNew(SuggestionList, SListView<FSuggestion>)
		.SelectionMode(ESelectionMode::Single)
		.ListItemsSource(&Suggestions)
		.IsFocusable(false)
		.OnGenerateRow(this, &SClingScriptViews::MakeCompletionRow);
	auto Popup = CppCompletionPopup::List(Items, TAttribute<FText>::CreateLambda([this]
	{
		const auto Selection = SuggestionList->GetSelectedItems();
		if (Selection.IsEmpty()) return FText::GetEmpty();
		const auto& Item = Selection[0];
		const int32 Index = Suggestions.IndexOfByKey(Item);
		if (Index == INDEX_NONE) return FText::GetEmpty();
		return FText::FromString(FString::Printf(TEXT("%d / %d     %s"), Index + 1, Suggestions.Num(), *Item->Symbol.Owner));
	}), TAttribute<FText>::CreateLambda([this]
	{
		return bManualPick ? LOCTEXT("AcceptPicked", "Enter or Tab   Insert       Esc   Close")
			: LOCTEXT("AcceptAuto", "Tab   Insert       Esc   Close");
	}));
	return SAssignNew(EditorOverlay, SOverlay)
		+ SOverlay::Slot()[SAssignNew(Content, SBox)]
		+ SOverlay::Slot()
		[
			SNew(SConstraintCanvas).Visibility(EVisibility::SelfHitTestInvisible)
			+ SConstraintCanvas::Slot()
			.Alignment(FVector2D::ZeroVector)
			.Offset(TAttribute<FMargin>::CreateSP(this, &SClingScriptViews::GetSuggestionPlacement))
			[
				SNew(SOverlay).Visibility(EVisibility::SelfHitTestInvisible)
				+ SOverlay::Slot()
				[
					SAssignNew(CandidatePopup, SBox)
					.Visibility_Lambda([this] { return !Suggestions.IsEmpty() && !Suggestions[0]->bInsideCall &&
						GetSuggestionPlacement().Bottom > 0 ? EVisibility::Visible : EVisibility::Collapsed; })
					[Popup]
				]
				+ SOverlay::Slot()
				[
					SAssignNew(CallHint, SBox)
					.Visibility_Lambda([this] { return !Suggestions.IsEmpty() && Suggestions[0]->bInsideCall &&
						GetSuggestionPlacement().Bottom > 0 ? EVisibility::HitTestInvisible : EVisibility::Collapsed; })
				]
			]
		];
}

TSharedRef<ITableRow> SClingScriptViews::MakeCompletionRow(FSuggestion Item, const TSharedRef<STableViewBase>& Owner)
{
	const auto& Symbol = Item->Symbol;
	const bool bType = Symbol.Kind == FClingScriptSymbol::EKind::Type;
	const bool bCall = Symbol.IsCall();
	const int32 Start = Symbol.Declaration.Find(bCall ? Symbol.Name + TEXT("(") : Symbol.Name,
		ESearchCase::CaseSensitive, bCall ? ESearchDir::FromStart : ESearchDir::FromEnd);
	const FString Args = bCall && Start != INDEX_NONE ? Symbol.Declaration.Mid(Start + Symbol.Name.Len()) : FString();
	const FString Detail = bType || Symbol.Kind == FClingScriptSymbol::EKind::Macro ? FPaths::GetCleanFilename(Symbol.Header) :
		(Start > 0 ? Symbol.Declaration.Left(Start).TrimEnd() : Symbol.Owner);
	const FString Kind = Symbol.Kind == FClingScriptSymbol::EKind::Macro ? TEXT("MACRO") :
		bCall ? TEXT("FUNC") : bType ? TEXT("TYPE") : TEXT("VAR");
	const FLinearColor Color = bCall ? FLinearColor(.42f,.77f,1.f) :
		bType ? FLinearColor(.86f,.66f,1.f) : FLinearColor(.43f,.87f,.66f);
	return SNew(STableRow<FSuggestion>, Owner).Style(CppCompletionPopup::RowStyle()).Padding(0)
	[
		SNew(SButton).ButtonStyle(FCoreStyle::Get(), "NoBorder").ContentPadding(0)
		.ClickMethod(EButtonClickMethod::MouseDown)
		.HAlign(HAlign_Fill).IsFocusable(false)
		.ToolTipText(FText::FromString(Symbol.Declaration + TEXT("\n") + Symbol.Header))
		.OnClicked_Lambda([this, Item]
		{
			// Accept on press so a focus change cannot close the list between
			// mouse down and up. Keep the next keystroke in the source field.
			const auto Editor = SuggestedEditor.Pin();
			UseSuggestion(Item);
			return Editor ? FReply::Handled().SetUserFocus(Editor->GetTextWidget().ToSharedRef()) : FReply::Handled();
		})
		[CppCompletionPopup::Row(Symbol.Name, Args, Detail, Kind, Color)]
	];
}

TSharedRef<ITableRow> SClingScriptViews::MakeSuggestionRow(FSuggestion Item, const TSharedRef<STableViewBase>& Owner)
{
	const auto& Symbol = Item->Symbol;
	const FString Detail = Symbol.Declaration + TEXT("\n") + Symbol.Header +
		(Item->Hint == Symbol.Header ? FString() : TEXT("\n") + Item->Hint);
	return SNew(STableRow<FSuggestion>, Owner).Padding(FMargin(8, 4)).ToolTipText(FText::FromString(Detail))
	[
		SNew(SHorizontalBox)
		+ SHorizontalBox::Slot().AutoWidth()
		[
			SNew(SBox).WidthOverride(82)
			[SNew(STextBlock).Text(FText::FromString(Symbol.KindLabel()))
				.ColorAndOpacity(Symbol.IsCall() ? FLinearColor(0.4f, 0.74f, 1.f) : FLinearColor(0.45f, 0.83f, 0.62f))]
		]
		+ SHorizontalBox::Slot().FillWidth(.32f).Padding(0, 0, 10, 0)
		[SNew(STextBlock).Text(FText::FromString(Symbol.Kind == FClingScriptSymbol::EKind::Type ? Symbol.Header : Symbol.Owner))
			.OverflowPolicy(ETextOverflowPolicy::Ellipsis)]
		+ SHorizontalBox::Slot().FillWidth(.68f)
		[SNew(STextBlock).Text(FText::FromString(Symbol.Declaration)).Font(FCoreStyle::GetDefaultFontStyle("Mono", 10))
			.OverflowPolicy(ETextOverflowPolicy::Ellipsis)]
		+ SHorizontalBox::Slot().AutoWidth().Padding(10, 0, 0, 0)
		[SNew(STextBlock).Text(Item->Insert.IsEmpty() ? FText::GetEmpty() : LOCTEXT("Insert", "Insert"))
			.ColorAndOpacity(FSlateColor::UseSubduedForeground())]
	];
}

TSharedRef<SWidget> SClingScriptViews::MakeAssistPanel()
{
	return SNew(SBorder).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder")).Padding(8, 4)
		.Visibility_Lambda([this] { return bBrowser ? EVisibility::Visible : EVisibility::Collapsed; })
		[
			SNew(SVerticalBox)
			+ SVerticalBox::Slot().AutoHeight()
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(6, 0, 14, 0)
				[SNew(STextBlock).Font(FAppStyle::GetFontStyle("NormalFontBold"))
					.Text_Lambda([this] { return FText::Format(LOCTEXT("Matches", "Script API   {0}"), FText::AsNumber(Suggestions.Num())); })]
				+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center)
				[
					SAssignNew(SymbolSearch, SSearchBox)
						.Visibility_Lambda([this] { return bBrowser ? EVisibility::Visible : EVisibility::Collapsed; })
						.HintText(LOCTEXT("Search", "Search script types, functions, fields or headers"))
						.OnTextChanged_Lambda([this](const FText&) { if (bBrowser) RefreshSuggestions(); })
				]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(6, 0)
				[SNew(SButton).Text(LOCTEXT("Legacy", "Read older assets"))
					.Visibility_Lambda([this] { return bBrowser && Catalog.LegacyCount() ? EVisibility::Visible : EVisibility::Collapsed; })
					.ToolTipText(LOCTEXT("LegacyInfo", "Load older Script Blueprint packages without an API tag. Compile and save each one to make its index permanent."))
					.OnClicked_Lambda([this]
					{
						if (Asset.IsValid()) { Catalog.ReadLegacyAssets(*Asset); RefreshSuggestions(); }
						return FReply::Handled();
					})]
				+ SHorizontalBox::Slot().AutoWidth().Padding(6, 0)
				[SNew(SButton).Text(LOCTEXT("FixIncludes", "Add missing includes"))
					.Visibility_Lambda([this] { return bBrowser && !MethodForm ? EVisibility::Visible : EVisibility::Collapsed; })
					.IsEnabled(this, &SClingScriptViews::CanEdit)
					.OnClicked(this, &SClingScriptViews::FixIncludes)]
				+ SHorizontalBox::Slot().AutoWidth()
				[SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton").Text(LOCTEXT("Close", "Close"))
					.OnClicked_Lambda([this] { if (bBrowser) return ToggleBrowser(); DismissSuggestions(); return FReply::Handled(); })]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(0, 4, 0, 0)
			[
				SNew(SBox).HeightOverride(184.f)
				[
					SAssignNew(BrowserList, SListView<FSuggestion>)
					.SelectionMode(ESelectionMode::Single)
					.ListItemsSource(&Suggestions)
					.OnGenerateRow(this, &SClingScriptViews::MakeSuggestionRow)
					.OnMouseButtonClick(this, &SClingScriptViews::UseSuggestion)
				]
			]
			+ SVerticalBox::Slot().AutoHeight().Padding(6, 3)
			[
				SNew(STextBlock).OverflowPolicy(ETextOverflowPolicy::Ellipsis).ColorAndOpacity(FSlateColor::UseSubduedForeground())
				.Text_Lambda([this]
				{
					if (Suggestions.IsEmpty()) return LOCTEXT("NoMatches", "No matching script symbols. Compile the other asset to publish its interface.");
					const auto Items = BrowserList->GetSelectedItems();
					if (Items.IsEmpty() || !Items[0]) return FText::GetEmpty();
					const auto& Entry = *Items[0];
					return FText::FromString(Entry.Hint.IsEmpty() ? Entry.Symbol.Declaration : Entry.Hint);
				})
			]
		];
}

#undef LOCTEXT_NAMESPACE
