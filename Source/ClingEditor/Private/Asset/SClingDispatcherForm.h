#pragma once

#include "Asset/ClingDispatcherEdit.h"
#include "Widgets/SCompoundWidget.h"

class SEditableTextBox;
class SVerticalBox;

/** The same K2 type selector used by Blueprint inputs, with C++ value/const-ref spelling. */
class SClingDispatcherForm : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SClingDispatcherForm) {}
		SLATE_EVENT(FOnClicked, OnApply)
		SLATE_EVENT(FOnClicked, OnCancel)
	SLATE_END_ARGS()

	void Construct(const FArguments& Args, const FClingScriptDocument& Doc, FClingDispatcherEdit Initial);
	TSharedPtr<SEditableTextBox> NameBox;
	const FClingDispatcherEdit& GetEdit() const { return Edit; }

private:
	friend class FClingDispatcherViewTest;
	FClingDispatcherEdit Edit;
	TSharedPtr<const FClingScriptDocument> Source;
	TSharedPtr<SVerticalBox> Rows;
	TSharedRef<SWidget> Flag(uint64 Mask, FText Label, FText Tip);
	TSharedRef<SWidget> SignatureMenu();
	void UseDeclaration(FString Type);
	void Rebuild();
	FReply AddInput();
	FReply MoveInput(int32 Index, int32 Step);
	void ChangeType(const FEdGraphPinType& Pin, int32 Index);
	FText Preview() const;
};
