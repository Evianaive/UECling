#pragma once

#include "ClingMethodSignature.h"
#include "Widgets/SCompoundWidget.h"

class SEditableTextBox;
class SVerticalBox;
class FClingSignatureGraph;
struct FUserPinInfo;

/** A transient Kismet signature editor. Only Apply can update the document. */
class SClingMethodForm : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SClingMethodForm) {}
		SLATE_ARGUMENT(const FClingMethodSignature*, Method)
		SLATE_ARGUMENT(bool, LockName)
		SLATE_EVENT(FOnClicked, OnApply)
		SLATE_EVENT(FOnClicked, OnCancel)
	SLATE_END_ARGS()

	void Construct(const FArguments& Args);
	bool TryRead(FClingMethodSignature& Method, FString& Error) const;
	TSharedPtr<SEditableTextBox> NameBox;
	static TSharedRef<SWidget> FieldPicker(TSharedPtr<FClingMethodParameter> Row);

#if WITH_DEV_AUTOMATION_TESTS
	FClingMethodSignature Read() const;
	void AddParameter(const FClingMethodParameter& Parameter);
	void SetReturn(const FString& Type);
	void MoveParameter(int32 Index, int32 Step);
	void RemoveParameter(int32 Index);
#endif

private:
	friend class FClingMethodKindsViewTest;
	TSharedPtr<FClingSignatureGraph> Model;
	TSharedPtr<SVerticalBox> Rows;
	TSharedPtr<SVerticalBox> ParameterRows;
	TArray<TSharedPtr<FClingFunctionMeta>> Custom;
	FString InitError;
	FString PendingError;
	bool bCosmetic = false;
	bool bAuthorityOnly = false;
	int32 Page = 0;
	void RebuildMetadata();
	void RebuildParameters();
	void AddParameterMetadata(TSharedPtr<FUserPinInfo> Pin, FClingFunctionMeta Item);
	TSharedRef<SWidget> MetadataRow(TSharedPtr<FClingFunctionMeta> Item, TSharedPtr<FUserPinInfo> Pin = nullptr);
	TSharedRef<SWidget> PrecisionPicker(TSharedPtr<FUserPinInfo> Pin, bool bMapValue);
	void AddMetadata(FClingFunctionMeta Item);
	FText Preview() const;
	TSharedRef<SWidget> MetadataPanel();
};
