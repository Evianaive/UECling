#pragma once

#include "Asset/ClingNativeProperties.h"
#include "Widgets/SCompoundWidget.h"

class FClingScriptSourcePane;
class SEditableTextBox;
class SVerticalBox;

class SClingNativePropertyPanel final : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SClingNativePropertyPanel) {}
	SLATE_END_ARGS()
	void Construct(const FArguments&, TSharedRef<FClingScriptSourcePane> InPane, FSimpleDelegate InShowSource);
	void Tick(const FGeometry& Geometry, double Now, float Delta) override;

private:
	friend class FClingScriptSourcePane;
#if WITH_DEV_AUTOMATION_TESTS
	friend class FClingFileReparentTest;
	friend class FClingNativePropertyTest;
#endif
	enum class EChoice { Type, Edit, Blueprint };
	const FString& Choice(EChoice Which) const;
	TSharedRef<SWidget> MakeChoices(EChoice Which);
	TSharedRef<SWidget> ChoiceWidget(EChoice Which);
	void Choose(EChoice Which, FString Value);
	bool Refresh(bool bForce = false);
	void RebuildList();
	void Select(int32 Index);
	void Jump();
	bool CanUndo() const;
	FReply Undo();
	FReply Apply();
	bool ReplaceBuffer(const FString& Text);
	bool Editable() const;
	bool HasHeader() const;
	TWeakPtr<FClingScriptSourcePane> Pane;
	FSimpleDelegate ShowSource;
	ClingNativeProperties::FDocument Doc;
	ClingNativeProperties::FDeclaration Draft;
	TSharedPtr<SVerticalBox> List;
	TSharedPtr<SEditableTextBox> NameBox, CategoryBox, InitialBox;
	int32 Selected = INDEX_NONE;
	FString SelectedName;
	FString ClassName;
	FString Message;
	FString Before, After;
	bool bOutOfDate = false;
	bool bFormChanged = false;
	bool bUpdating = false;
	bool bError = false;
	double NextRead = 0;
};
