// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "Asset/ClingScriptBaseSource.h"
#include "Widgets/SCompoundWidget.h"

class SCppMultiLineEditableTextBox;
class SScrollBox;
class SSearchBox;
class UClingScriptBlueprint;

class SClingScriptBasePage final : public SCompoundWidget
{
public:
	DECLARE_DELEGATE_OneParam(FAddOverride, FClingMethodSignature);
	SLATE_BEGIN_ARGS(SClingScriptBasePage) {}
		SLATE_EVENT(FAddOverride, OnOverride)
		SLATE_ATTRIBUTE(bool, CanOverride)
	SLATE_END_ARGS()

	void Construct(const FArguments& Args, UClingScriptBlueprint* InAsset);
	virtual FReply OnPreviewKeyDown(const FGeometry&, const FKeyEvent& Key) override;
private:
	friend class FClingScriptBasePageTest;
	friend class FClingInlineActorTest;
	void Select(UClass* Class);
	void FilterMethods(const FText& Text);
	void Reveal(int32 MethodIndex = INDEX_NONE);
	FReply OpenSource();
	bool CanAddOverride() const;
	FReply Override();
	void Refresh();

	TWeakObjectPtr<UClingScriptBlueprint> Asset;
	TWeakObjectPtr<UClass> Selected;
	TSharedPtr<SScrollBox> Chain, Methods;
	TSharedPtr<SSearchBox> Filter, Search;
	TSharedPtr<SCppMultiLineEditableTextBox> Code;
	FClingScriptBaseSource Source;
	FText Selection;
	int32 SelectedMethod = INDEX_NONE;
	bool bDeclared = false;
	int32 AnchorLine = INDEX_NONE;
	int32 ScrollPass = 0;
	virtual void Tick(const FGeometry& Geometry, double CurrentTime, float DeltaTime) override;
	TSet<FName> Taken;
	bool bValidDraft = false;
	TAttribute<bool> CanOverride;
	FAddOverride OnOverride;
};
