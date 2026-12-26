// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "CoreMinimal.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/Text/SMultiLineEditableText.h"

struct FCppEditorHost;
class IHostedCppEditor;
class SCppMultiLineEditableTextBox;

namespace ClingCodeWorkspace
{
	bool Prepare(const FString& Workspace, bool bConsole);
}

// All C++ input surfaces choose their Slate implementation here. File hosts own
// real paths and save actions. Asset editors only supply their editable text.
class SClingCodeEditor : public SCompoundWidget
{
public:
	DECLARE_DELEGATE_TwoParams(FBuildContext, FString&, FString&);
	DECLARE_DELEGATE_RetVal(TSharedPtr<ITextLayoutMarshaller>, FCreateBasicMarshaller);
	DECLARE_DELEGATE_RetVal_TwoParams(bool, FContextLocation, int32, int32);

	SLATE_BEGIN_ARGS(SClingCodeEditor)
		: _Text(FText::GetEmpty()), _HintText(FText::GetEmpty()), _IsReadOnly(false), _Compact(false) {}
		SLATE_ATTRIBUTE(FText, Text)
		SLATE_ATTRIBUTE(FText, HintText)
		SLATE_ATTRIBUTE(bool, IsReadOnly)
		SLATE_ARGUMENT(bool, Compact)
		SLATE_ARGUMENT(FString, DocumentKey)
		SLATE_ARGUMENT(TSharedPtr<FCppEditorHost>, FileHost)
		SLATE_EVENT(FCreateBasicMarshaller, CreateBasicMarshaller)
		SLATE_EVENT(FOnTextChanged, OnTextChanged)
		SLATE_EVENT(FOnKeyDown, OnKeyDownHandler)
		SLATE_EVENT(FBuildContext, BuildContext)
		SLATE_EVENT(FContextLocation, OnContextLocation)
	SLATE_END_ARGS()

	void Construct(const FArguments& Args);
	virtual void Tick(const FGeometry& Geometry, double CurrentTime, float DeltaTime) override;
	static bool OpenExternalSource(const FString& Path, int32 Line, int32 Column);
	TSharedPtr<IHostedCppEditor> GetHosted() const { return Hosted; }
	// A Slate host may be installed while its language service is still starting,
	// disconnected or serving another fragment.
	bool HasLanguageCompletion() const;
	// During OnTextChanged only. Supply a revised hidden header without moving
	// focus, replacing the buffer or resetting the user's selection and undo.
	void UpdateFragmentPrefix(FString Prefix);
	FText GetProviderLabel() const;
	FText GetProviderDetail() const;
	TSharedPtr<SMultiLineEditableText> GetTextWidget() const;
	FText GetText() const { return GetTextWidget()->GetText(); }
	FText GetSelectedText() const { return GetTextWidget()->GetSelectedText(); }
	FTextLocation GetCursorLocation() const { return GetTextWidget()->GetCursorLocation(); }
	void SetText(const FText& Text) { GetTextWidget()->SetText(Text); }
	void GoTo(const FTextLocation& Location) { GetTextWidget()->GoTo(Location); }
	void ScrollTo(const FTextLocation& Location) { GetTextWidget()->ScrollTo(Location); }

private:
	TSharedPtr<IHostedCppEditor> Hosted;
	TWeakPtr<FCppEditorHost> FragmentHost;
	FText ProviderDetail;
	TSharedPtr<SCppMultiLineEditableTextBox> Basic;
	TAttribute<FText> BoundText;
	FText LastBoundValue;
	FString DocumentPath;
};
