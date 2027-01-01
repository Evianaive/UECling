// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#include "Asset/SClingScriptViews.h"
#include "Framework/MultiBox/MultiBoxBuilder.h"
#include "InputCoreTypes.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Styling/AppStyle.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SComboButton.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/Text/STextBlock.h"

#define LOCTEXT_NAMESPACE "ClingMethodTabs"

int32 SClingScriptViews::TabIndex(const FString& Name) const
{
	return MethodTabs.IndexOfByPredicate([&](const auto& Tab) { return Tab.Name == Name; });
}

bool SClingScriptViews::IsActiveBody(uint64 EditorId) const
{
	if (View != EView::Members || !Code || MethodForm || BasePage) return false;
	const int32 Index = TabIndex(Selected);
	return Index != INDEX_NONE && MethodTabs[Index].EditorId == EditorId && MethodTabs[Index].Editor == Code;
}

void SClingScriptViews::OpenBody(const FClingScriptDocument::FMember& Member)
{
	int32 Index = TabIndex(Member.Name);
	if (Index == INDEX_NONE)
	{
		Index = MethodTabs.AddDefaulted();
		MethodTabs[Index].Name = Member.Name;
	}
	auto& Tab = MethodTabs[Index];
	const FString Body = Doc.Content(Member);
	if (Tab.Editor && Tab.Editor->GetText().ToString().Equals(Body, ESearchCase::CaseSensitive))
	{
		Code = Tab.Editor;
		return;
	}

	// After a source edit, external edit or undo the old buffer and its undo
	// stack are stale. Never copy them into the new draft. A late callback
	// from a discarded widget must not be applied to a different function.
	const auto Cursor = Tab.Editor ? Tab.Editor->GetCursorLocation() : FTextLocation(0, 0);
	const bool bRestoring = Tab.Editor.IsValid();
	const uint64 Id = Tab.EditorId = ++NextEditorId;
	SAssignNew(Code, SClingCodeEditor)
		.DocumentKey(Asset->GetPathName())
		.BuildContext(SClingCodeEditor::FBuildContext::CreateSPLambda(this, [this, Id](FString& Before, FString& After)
		{
			if (IsActiveBody(Id)) BuildContext(Before, After);
		}))
		.OnContextLocation(SClingCodeEditor::FContextLocation::CreateSPLambda(this, [this, Id](int32 Line, int32 Column)
		{
			return IsActiveBody(Id) && OnContextLocation(Line, Column);
		}))
		.Text(FText::FromString(Body))
		.OnTextChanged(FOnTextChanged::CreateSPLambda(this, [this, Id](const FText& Text)
		{
			if (IsActiveBody(Id)) OnCodeChanged(Text);
		}));
	Tab.Editor = Code;
	if (bRestoring)
	{
		const SMultiLineEditableText& Text = *Code->GetTextWidget();
		JumpTo(FMath::Min(Cursor.GetLineIndex(), Text.GetTextLineCount() - 1), Cursor.GetOffset());
	}
}

bool SClingScriptViews::ReadForNavigation()
{
	if (ReadDraft()) return true;
	if (!Asset.IsValid() || View != EView::Members || MethodForm) return false;
	const FString Draft = FClingScriptDocument::Read(*Asset);
	if (Draft.Equals(Doc.Text, ESearchCase::CaseSensitive)) return true;

	// An unfinished brace or comment in one body must not trap the user
	// there. Only trust ranges we wrote ourselves, and only for navigation.
	// Apply, compile, structural edits and full-source changes still parse.
	const auto* Edited = Doc.Find(Selected);
	if (!Edited || (Edited->bMethod ? !Code : !PropertyView)) return false;
	const FString Value = Edited->bMethod ? Code->GetText().ToString() : DefaultLiteral;
	return ProjectMemberEdit(Draft, *Edited, Value);
}

bool SClingScriptViews::ProjectMemberEdit(const FString& Draft, const FClingScriptDocument::FMember& Edited,
	const FString& Value, bool bRemoveInitializer)
{
	// A toggle is a value edit too. Keep the same exact-splice check when
	// another tab has an unfinished body. Compilation still parses everything.
	const FString Replaced = bRemoveInitializer ? Doc.WithoutInitializer(Edited) : Doc.Replace(Edited, Value);
	if (!WithAssistedIncludes(Replaced).Equals(Draft, ESearchCase::CaseSensitive)) return false;
	auto Lines = [](const FString& S)
	{
		int32 Count = 0;
		for (TCHAR C : S) Count += C == '\n';
		return Count;
	};
	const int32 Header = Draft.Len() - Replaced.Len();
	const int32 HeaderLines = Header ? Lines(AssistedIncludes) : 0;
	const int32 Delta = Replaced.Len() - Doc.Text.Len();
	const int32 DeltaLines = bRemoveInitializer ? Lines(Replaced) - Lines(Doc.Text) : Lines(Value) - Lines(Doc.Content(Edited));
	int32 Shift = Header, RowShift = HeaderLines;
	for (auto& M : Doc.Members)
	{
		M.DeclarationOffset += Shift;
		if (M.SpecifiersEnd) M.SpecifiersEnd += Shift;
		if (M.SignatureBegin) M.SignatureBegin += Shift;
		if (M.SignatureEnd) M.SignatureEnd += Shift;
		M.DeclarationLine += RowShift;
		M.Line += RowShift;
		M.Begin += Shift;
		if (&M == &Edited)
		{
			Shift += Delta;
			RowShift += DeltaLines;
			// The first edit of a default can also insert " = " before
			// the value. Subsequent edits replace only the literal.
			if (!M.bMethod && !Value.IsEmpty())
			{
				M.bHasInitializer = true;
				M.Begin = M.End + Shift - Value.Len();
			}
		}
		M.End += Shift;
		if (&M == &Edited && bRemoveInitializer)
		{
			M.bHasInitializer = false;
			M.Begin = M.End = M.SignatureEnd;
		}
		M.DeclarationEnd += Shift;
	}
	Doc.ParentBegin += Header;
	Doc.ParentEnd += Header;
	Doc.InsertAt += Shift;
	Doc.Text = Draft;
	AssistedIncludes.Reset();
	return true;
}

TSharedRef<SWidget> SClingScriptViews::MakeTabBar()
{
	return SNew(SHorizontalBox)
		.Visibility_Lambda([this] { return MethodTabs.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible; })
		.IsEnabled_Lambda([this] { return !HasOpenMemberForm(); })
		+ SHorizontalBox::Slot().FillWidth(1)
		[
			SAssignNew(TabStrip, SScrollBox).Orientation(Orient_Horizontal)
			.ScrollBarVisibility(EVisibility::Collapsed)
		]
		+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
		[
			SNew(SComboButton).ComboButtonStyle(FAppStyle::Get(), "SimpleComboButton")
			.ToolTipText(LOCTEXT("OpenMethods", "Open functions   ·   Ctrl+Page Up / Ctrl+Page Down"))
			.OnGetMenuContent(this, &SClingScriptViews::MakeTabMenu)
		];
}

void SClingScriptViews::RefreshTabs()
{
	if (!TabStrip) return;
	TabStrip->ClearChildren();
	TSharedPtr<SWidget> Active;
	for (const auto& Tab : MethodTabs)
	{
		const auto* M = Doc.Find(Tab.Name);
		if (!M || !M->bMethod) continue;
		const bool bCurrent = Selected == Tab.Name;
		const auto Button = SNew(SBorder)
			.BorderImage(FAppStyle::GetBrush("WhiteBrush"))
			.BorderBackgroundColor(bCurrent ? FStyleColors::Primary : FStyleColors::Recessed)
			.Padding(0, 2, 0, 0)
			.OnMouseButtonDown_Lambda([this, Name = Tab.Name](const FGeometry&, const FPointerEvent& Event)
			{
				return Event.GetEffectingButton() == EKeys::MiddleMouseButton ? CloseTab(Name) : FReply::Unhandled();
			})
			[
				SNew(SBorder).BorderImage(FAppStyle::GetBrush("WhiteBrush"))
				.BorderBackgroundColor(bCurrent ? FStyleColors::Header : FStyleColors::Recessed).Padding(1)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().AutoWidth()
					[
						SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton").IsFocusable(false)
						.ContentPadding(FMargin(7, 5)).ToolTipText(FText::FromString(M->Signature()))
						.OnClicked(this, &SClingScriptViews::ActivateTab, Tab.Name)
						[
							SNew(SHorizontalBox)
							+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 5, 0)
							[MemberIcon(Tab.Name, FAppStyle::GetBrush("GraphEditor.Function_16x"),
								M->IsCppOnly() ? FStyleColors::AccentGreen : FStyleColors::AccentBlue)]
							+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
							[SNew(SBox).MaxDesiredWidth(166)
								[SNew(STextBlock).Text(FText::FromString(Tab.Name)).OverflowPolicy(ETextOverflowPolicy::Ellipsis)]]
						]
					]
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0, 0, 2, 0)
					[
						SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton").IsFocusable(false)
						.ContentPadding(FMargin(4))
						.ToolTipText(LOCTEXT("Close", "Close tab   ·   Ctrl+F4\nKeep this function and its draft."))
						.OnClicked(this, &SClingScriptViews::CloseTab, Tab.Name)
						[SNew(SBox).WidthOverride(12).HeightOverride(12)[SNew(SImage).Image(FAppStyle::GetBrush("Icons.X"))]]
					]
				]
			];
		TabStrip->AddSlot().Padding(0, 0, 2, 0)[Button];
		if (bCurrent) Active = Button;
	}
	if (Active) TabStrip->ScrollDescendantIntoView(Active, false);
}

TSharedRef<SWidget> SClingScriptViews::MakeTabMenu()
{
	FMenuBuilder Menu(true, nullptr);
	for (const auto& Tab : MethodTabs)
	{
		const auto* Method = Doc.Find(Tab.Name);
		if (!Method || !Method->bMethod) continue;
		Menu.AddMenuEntry(FText::FromString(Tab.Name), FText::FromString(Method->Signature()), FSlateIcon(),
			FUIAction(FExecuteAction::CreateSPLambda(this, [this, Name = Tab.Name] { ActivateTab(Name); }),
				FCanExecuteAction(), FIsActionChecked::CreateSPLambda(this, [this, Name = Tab.Name] { return Selected == Name; })),
			NAME_None, EUserInterfaceActionType::RadioButton);
	}
	Menu.AddMenuSeparator();
	if (MethodTabs.Num() > 1 && TabIndex(Selected) != INDEX_NONE)
		Menu.AddMenuEntry(LOCTEXT("Others", "Close other tabs"), FText::GetEmpty(), FSlateIcon(),
			FUIAction(FExecuteAction::CreateSP(this, &SClingScriptViews::CloseOtherTabs, false)));
	Menu.AddMenuEntry(LOCTEXT("All", "Close all tabs"), FText::GetEmpty(), FSlateIcon(),
		FUIAction(FExecuteAction::CreateSP(this, &SClingScriptViews::CloseOtherTabs, true)));
	return Menu.MakeWidget();
}

FReply SClingScriptViews::ActivateTab(FString Name)
{
	if (View != EView::Members || BasePage || HasOpenMemberForm()) return FReply::Handled();
	if (Name != Selected)
	{
		if (!ReadForNavigation() || TabIndex(Name) == INDEX_NONE) return FReply::Handled();
		Selected = Name;
		SelectInTree();
		ShowSelection();
	}
	return Code ? FReply::Handled().SetUserFocus(Code->GetTextWidget().ToSharedRef(), EFocusCause::SetDirectly) : FReply::Handled();
}

FReply SClingScriptViews::CloseTab(FString Name)
{
	if (View != EView::Members || BasePage || HasOpenMemberForm()) return FReply::Handled();
	if (Name == Selected && !ReadForNavigation()) return FReply::Handled();
	const int32 Index = TabIndex(Name);
	if (Index == INDEX_NONE) return FReply::Handled();
	MethodTabs.RemoveAt(Index);
	if (Selected != Name)
	{
		RefreshTabs();
		return FReply::Handled();
	}
	Selected = MethodTabs.IsEmpty() ? FString() : MethodTabs[FMath::Min(Index, MethodTabs.Num() - 1)].Name;
	SelectInTree();
	ShowSelection();
	return Code ? FReply::Handled().SetUserFocus(Code->GetTextWidget().ToSharedRef(), EFocusCause::SetDirectly) : FReply::Handled();
}

void SClingScriptViews::CloseOtherTabs(bool bAll)
{
	if (View != EView::Members || BasePage || HasOpenMemberForm()) return;
	if (bAll && TabIndex(Selected) != INDEX_NONE)
	{
		if (!ReadForNavigation()) return;
		MethodTabs.Reset();
		Selected.Reset();
		SelectInTree();
		ShowSelection();
		return;
	}
	MethodTabs.RemoveAll([&](const auto& Tab) { return bAll || Tab.Name != Selected; });
	RefreshTabs();
}

FReply SClingScriptViews::HandleTabKey(const FKeyEvent& Key)
{
	if (View != EView::Members || MethodTabs.IsEmpty() ||
		!Key.IsControlDown() || Key.IsAltDown() || Key.IsShiftDown()) return FReply::Unhandled();
	// Do not let Ctrl+F4 close the surrounding asset editor while a signature
	// has pending changes and the tab strip is disabled.
	if (HasOpenMemberForm())
		return Key.GetKey() == EKeys::F4 ? FReply::Handled() : FReply::Unhandled();
	const int32 Index = TabIndex(Selected);
	if (Key.GetKey() == EKeys::F4 && Index != INDEX_NONE)
		return Key.IsRepeat() ? FReply::Handled() : CloseTab(Selected);
	if (Key.GetKey() != EKeys::PageUp && Key.GetKey() != EKeys::PageDown) return FReply::Unhandled();
	const int32 Count = MethodTabs.Num();
	const bool bNext = Key.GetKey() == EKeys::PageDown;
	const int32 Target = Index == INDEX_NONE ? (bNext ? 0 : Count - 1) : (Index + (bNext ? 1 : Count - 1)) % Count;
	return ActivateTab(MethodTabs[Target].Name);
}

#undef LOCTEXT_NAMESPACE
