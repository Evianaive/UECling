#pragma once

#include "Asset/ClingPropertyMetadata.h"
#include "Asset/ClingScriptPropertyEdit.h"
#include "EdGraph/EdGraphPin.h"
#include "IDetailCustomization.h"

class IDetailCategoryBuilder;
class IPropertyUtilities;
class SClingScriptViews;
class SEditableTextBox;

/** Kismet-style variable details backed by the current source draft. */
class FClingScriptVariableDetails final : public IDetailCustomization
{
public:
	explicit FClingScriptVariableDetails(TWeakPtr<SClingScriptViews> InView, FString InField, const FEdGraphPinType& InPin)
		: View(MoveTemp(InView)), FieldName(MoveTemp(InField)), Pin(InPin) {}
	void CustomizeDetails(IDetailLayoutBuilder& Layout) override;

private:
	friend class FClingClassDefaultsTest;
	friend class FClingScriptClassFilterTest;
	friend class FClingScriptViewsTest;
	friend class FClingMethodTabsTest;
	using EGroup = FClingPropertySpecifiers::EGroup;
	using EAction = FClingScriptPropertyEdit::EAction;
	TWeakPtr<SClingScriptViews> View;
	TWeakPtr<IPropertyUtilities> Utilities;
	FString FieldName;
	FString Macro;
	FString Type;
	FEdGraphPinType Pin;
	TMap<FName, FString> Metadata;
	TArray<ClingPropertyMetadata::FOption> Presets;
	TWeakPtr<class IPropertyHandle> ClassValue;
	TSharedPtr<SEditableTextBox> NewKey;
	TSharedPtr<SEditableTextBox> NewValue;
	TArray<FString> NewChoices;
	TMap<FString, FString> ScriptClassPaths, ScriptObjectPaths;
	FString DisplayFilter(const FString& Value) const;
	FText NewHelp;
	bool bCustomKey = false;
	bool bNewFlag = false;
	bool Apply(const FClingScriptPropertyEdit& Change);
	bool SetInitializer(bool bEnabled);
	void AddAccess(IDetailCategoryBuilder& Category, EGroup Group, const FText& Label);
	void AddText(IDetailCategoryBuilder& Category, FName Key, const FText& Label, bool bRemovable);
	void AddMetadata(IDetailCategoryBuilder& Category);
	TSharedRef<SWidget> MetadataMenu();
	TArray<FString> Suggestions(const ClingPropertyMetadata::FOption& Option) const;
	TSharedRef<SWidget> ValueMenu(FString ExistingKey);
	void SelectMetadata(FString Key, bool bFlag, FString Initial);
	FReply AddEntry();
};
