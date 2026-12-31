// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include "Asset/ClingScriptDiagnostics.h"
#include "Asset/ClingScriptReferences.h"
#include "Widgets/SCompoundWidget.h"
#include "Widgets/Views/SListView.h"

class SClingScriptViews;
class SSearchBox;
struct FStreamableHandle;

namespace ClingScriptResults
{
extern const FName Compiler;
extern const FName References;
FText Title(FName Tab);
FText Label(const TCHAR* English, const TCHAR* Chinese);
}

class SClingScriptResults final : public SCompoundWidget
{
public:
	SLATE_BEGIN_ARGS(SClingScriptResults) {}
	SLATE_END_ARGS()
	void Construct(const FArguments&, TWeakPtr<SClingScriptViews> Owner, FName Tab);
	void Publish(const FString& Source, const FString& Output, const TArray<ClingScriptDiagnostics::FEntry>& Messages, bool bSuccess);
	void Pending();
	void Superseded();
	void Find(const FString& Name, bool bGlobal);
	FReply Move(int32 Step);

private:
	friend class FClingScriptResultsTest;
	friend class FClingScriptReferencesTest;
	struct FItem
	{
		FString Location, Message, Detail, Severity;
		ClingScriptReferences::FMatch Hit;
	};
	using FRow = TSharedPtr<FItem>;
	TSharedRef<ITableRow> MakeRow(FRow Item, const TSharedRef<STableViewBase>& Owner);
	FReply Open(FRow Item);
	void OnRowClicked(FRow Item) { Open(Item); }
	FReply Copy();
	FReply LoadMissing();
	void ApplyFilter();
	void UpdateReferences();
	void BeginPolling();
	void PollSearch();
	FText Summary() const;
	TWeakPtr<SClingScriptViews> SourceView;
	TSharedPtr<SListView<FRow>> List;
	TArray<FRow> All, Visible;
	FString Raw;
	bool bSearch = false, bPending = false, bFailed = false, bPublished = false;
	int32 Current = INDEX_NONE;
	int32 Errors = 0, Warnings = 0, Notes = 0;
	bool bErrors = true, bWarnings = true, bNotes = true;
	bool bPossible = true, bPolling = false, bIncludeBlueprints = true;
	TSharedPtr<SSearchBox> QueryBox;
	ClingScriptReferences::FQuery Request;
	ClingScriptReferences::FResults Results;
	TUniquePtr<ClingScriptReferences::FSearch> Search;
	TSharedPtr<FStreamableHandle> Loading;
	FText Notice;
};
