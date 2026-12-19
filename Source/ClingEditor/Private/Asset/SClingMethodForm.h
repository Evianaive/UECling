#pragma once

#include "ClingMethodSignature.h"
#include "Widgets/SCompoundWidget.h"

class SEditableTextBox;
class SVerticalBox;

/** Working copy only. Apply validates the resulting source as one edit. */
class SClingMethodForm : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SClingMethodForm) {}
		SLATE_ARGUMENT(const FClingMethodSignature*, Method)
		SLATE_ARGUMENT(bool, LockName)
		SLATE_ARGUMENT(FName, OwnerPackage)
		SLATE_EVENT(FOnClicked, OnApply)
		SLATE_EVENT(FOnClicked, OnCancel)
	SLATE_END_ARGS()

	void Construct(const FArguments& Args);
	FClingMethodSignature Read() const;
	TSharedPtr<SEditableTextBox> NameBox;
	void AddParameter(const FClingMethodParameter& Parameter);
	void SetReturn(const FString& Type);
	void MoveParameter(int32 Index, int32 Step);
	void RemoveParameter(int32 Index);

	enum class ETypeUse { Parameter, Return, Field };
	using FRow = TSharedPtr<FClingMethodParameter>;
	static TSharedRef<SWidget> TypePicker(FRow Row, ETypeUse Use, FName OwnerPackage = NAME_None);

private:
	FName ScriptPackage;
	TSharedRef<SWidget> DirectionPicker(FRow Row);
	void RebuildParameters();

	TSharedPtr<SVerticalBox> Rows;
	TSharedPtr<SEditableTextBox> Category;
	TArray<FRow> Parameters;
	FRow Result;
	bool bConst = false;
	bool bPure = false;
};
