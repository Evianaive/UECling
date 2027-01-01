// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"

// UHT does not index Slate's construction macros or ordinary widget classes.
// Keep the same public spellings for completion and automatic includes. Only
// the C++ language service resolves FArguments members and their overloads.
namespace ClingSlate
{
struct FSymbol
{
	const TCHAR* Name;
	const TCHAR* Header;
	const TCHAR* Parameters = TEXT("");
	int32 TypeArgument = INDEX_NONE; // Zero-based, shared by completion and include discovery.
};

inline constexpr FSymbol Macros[] = {
	{TEXT("SNew"), TEXT("Widgets/DeclarativeSyntaxSupport.h"), TEXT("(WidgetType, ...)"), 0},
	{TEXT("SAssignNew"), TEXT("Widgets/DeclarativeSyntaxSupport.h"), TEXT("(ExposeAs, WidgetType, ...)"), 1},
};

inline constexpr FSymbol Widgets[] = {
	{TEXT("SBorder"), TEXT("Widgets/Layout/SBorder.h")},
	{TEXT("SBox"), TEXT("Widgets/Layout/SBox.h")},
	{TEXT("SButton"), TEXT("Widgets/Input/SButton.h")},
	{TEXT("SCanvas"), TEXT("Widgets/SCanvas.h")},
	{TEXT("SCheckBox"), TEXT("Widgets/Input/SCheckBox.h")},
	{TEXT("SColorBlock"), TEXT("Widgets/Colors/SColorBlock.h")},
	{TEXT("SComboBox"), TEXT("Widgets/Input/SComboBox.h")},
	{TEXT("SComboButton"), TEXT("Widgets/Input/SComboButton.h")},
	{TEXT("SConstraintCanvas"), TEXT("Widgets/Layout/SConstraintCanvas.h")},
	{TEXT("SEditableText"), TEXT("Widgets/Input/SEditableText.h")},
	{TEXT("SEditableTextBox"), TEXT("Widgets/Input/SEditableTextBox.h")},
	{TEXT("SExpandableArea"), TEXT("Widgets/Layout/SExpandableArea.h")},
	{TEXT("SGridPanel"), TEXT("Widgets/Layout/SGridPanel.h")},
	{TEXT("SHeaderRow"), TEXT("Widgets/Views/SHeaderRow.h")},
	{TEXT("SHorizontalBox"), TEXT("Widgets/SBoxPanel.h")},
	{TEXT("SImage"), TEXT("Widgets/Images/SImage.h")},
	{TEXT("SListView"), TEXT("Widgets/Views/SListView.h")},
	{TEXT("SMultiLineEditableText"), TEXT("Widgets/Text/SMultiLineEditableText.h")},
	{TEXT("SMultiLineEditableTextBox"), TEXT("Widgets/Input/SMultiLineEditableTextBox.h")},
	{TEXT("SNumericEntryBox"), TEXT("Widgets/Input/SNumericEntryBox.h")},
	{TEXT("SOverlay"), TEXT("Widgets/SOverlay.h")},
	{TEXT("SProgressBar"), TEXT("Widgets/Notifications/SProgressBar.h")},
	{TEXT("SRichTextBlock"), TEXT("Widgets/Text/SRichTextBlock.h")},
	{TEXT("SScaleBox"), TEXT("Widgets/Layout/SScaleBox.h")},
	{TEXT("SScrollBox"), TEXT("Widgets/Layout/SScrollBox.h")},
	{TEXT("SSearchBox"), TEXT("Widgets/Input/SSearchBox.h")},
	{TEXT("SSeparator"), TEXT("Widgets/Layout/SSeparator.h")},
	{TEXT("SSlider"), TEXT("Widgets/Input/SSlider.h")},
	{TEXT("SSpacer"), TEXT("Widgets/Layout/SSpacer.h")},
	{TEXT("SSpinBox"), TEXT("Widgets/Input/SSpinBox.h")},
	{TEXT("SSplitter"), TEXT("Widgets/Layout/SSplitter.h")},
	{TEXT("STableRow"), TEXT("Widgets/Views/STableRow.h")},
	{TEXT("STextBlock"), TEXT("Widgets/Text/STextBlock.h")},
	{TEXT("STextComboBox"), TEXT("Widgets/Input/STextComboBox.h")},
	{TEXT("STreeView"), TEXT("Widgets/Views/STreeView.h")},
	{TEXT("SUniformGridPanel"), TEXT("Widgets/Layout/SUniformGridPanel.h")},
	{TEXT("SVerticalBox"), TEXT("Widgets/SBoxPanel.h")},
	{TEXT("SWidgetSwitcher"), TEXT("Widgets/Layout/SWidgetSwitcher.h")},
	{TEXT("SWindow"), TEXT("Widgets/SWindow.h")},
	{TEXT("SWrapBox"), TEXT("Widgets/Layout/SWrapBox.h")},
};
}
