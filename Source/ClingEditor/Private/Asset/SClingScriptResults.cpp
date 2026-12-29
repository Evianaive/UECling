// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#include "Asset/SClingScriptResults.h"

#include "Asset/SClingScriptViews.h"
#include "ClingScriptBlueprint.h"
#include "Containers/Ticker.h"
#include "Engine/AssetManager.h"
#include "Engine/StreamableManager.h"
#include "FindInBlueprintManager.h"
#include "FindInBlueprints.h"
#include "HAL/PlatformApplicationMisc.h"
#include "Internationalization/Culture.h"
#include "Internationalization/Internationalization.h"
#include "Misc/Crc.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Styling/AppStyle.h"
#include "Widgets/Images/SImage.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SSearchBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Text/STextBlock.h"

namespace ClingScriptResults
{
const FName Compiler(TEXT("ClingScriptBlueprint_CompilerResults"));
const FName References(TEXT("ClingScriptBlueprint_References"));

FText Label(const TCHAR* English, const TCHAR* Chinese)
{
	return FText::FromString(FInternationalization::Get().GetCurrentLanguage()->GetTwoLetterISOLanguageName() == TEXT("zh")
		? Chinese : English);
}

FText Title(FName Tab)
{
	return Tab == Compiler ? Label(TEXT("Compiler Results"), TEXT("编译结果"))
		: Label(TEXT("Find References"), TEXT("查找引用"));
}

static FSlateColor Tint(const FString& Kind)
{
	if (Kind == TEXT("error")) return FLinearColor(1.f, .27f, .22f);
	if (Kind == TEXT("warning") || Kind == TEXT("candidate")) return FLinearColor(1.f, .66f, .12f);
	return FLinearColor(.33f, .69f, 1.f);
}
}

void SClingScriptResults::Construct(const FArguments&, TWeakPtr<SClingScriptViews> Owner, FName Tab)
{
	using ClingScriptResults::Label;
	SourceView = Owner;
	bSearch = Tab == ClingScriptResults::References;
	const auto Tools = SNew(SHorizontalBox);
	auto Toggle = [this, &Tools](const FText& Caption, bool* Flag, const int32* Count, FSlateColor Color)
	{
		Tools->AddSlot().AutoWidth().VAlign(VAlign_Center).Padding(4, 0)
		[
			SNew(SCheckBox)
			.IsChecked_Lambda([Flag] { return *Flag ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
			.OnCheckStateChanged_Lambda([this, Flag](ECheckBoxState State) { *Flag = State == ECheckBoxState::Checked; ApplyFilter(); })
			[
				SNew(STextBlock).ColorAndOpacity(Color)
				.Text_Lambda([Count, Caption]
				{
					return Count ? FText::Format(INVTEXT("{0} {1}"), Caption, FText::AsNumber(*Count)) : Caption;
				})
			]
		];
	};
	if (bSearch)
	{
		Tools->AddSlot().FillWidth(1.f).VAlign(VAlign_Center).Padding(3, 0)
		[
			SAssignNew(QueryBox, SSearchBox)
			.HintText(Label(TEXT("Member or symbol"), TEXT("成员或标识符")))
			.OnTextCommitted_Lambda([this](const FText& Value, ETextCommit::Type How)
			{
				if (How == ETextCommit::OnEnter) Find(Value.ToString(), Request.bGlobal);
			})
		];
		for (const bool bGlobal : {false, true})
		{
			Tools->AddSlot().AutoWidth().VAlign(VAlign_Center).Padding(2, 0)
			[
				SNew(SButton)
				.Text(bGlobal ? Label(TEXT("Project"), TEXT("全局")) : Label(TEXT("This Class"), TEXT("类内")))
				.ToolTipText(bGlobal ? Label(TEXT("Search project scripts and Blueprint nodes (Shift+F12)"), TEXT("在项目脚本和蓝图节点中查找 (Shift+F12)"))
					: Label(TEXT("Search this class (Alt+Shift+F)"), TEXT("在当前类中查找 (Alt+Shift+F)")))
				.OnClicked_Lambda([this, bGlobal] { Find(QueryBox->GetText().ToString(), bGlobal); return FReply::Handled(); })
			];
		}
		Tools->AddSlot().AutoWidth().VAlign(VAlign_Center).Padding(4, 0)
		[
			SNew(SCheckBox)
			.ToolTipText(Label(TEXT("Include Blueprint graph nodes in project searches. The first search may need to index Blueprints."),
				TEXT("全局查询时包含普通蓝图节点。首次搜索可能需要为蓝图建立索引。")))
			.IsChecked_Lambda([this] { return bIncludeBlueprints ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
			.OnCheckStateChanged_Lambda([this](ECheckBoxState State)
			{
				bIncludeBlueprints = State == ECheckBoxState::Checked;
				if (!Loading && Request.bGlobal && !Request.Name.IsEmpty()) Find(QueryBox->GetText().ToString(), true);
			})
			[SNew(STextBlock).Text(Label(TEXT("Blueprints"), TEXT("含蓝图")))]
		];
		Toggle(Label(TEXT("Candidates"), TEXT("含候选")), &bPossible, nullptr, ClingScriptResults::Tint(TEXT("candidate")));
		Tools->AddSlot().AutoWidth().VAlign(VAlign_Center).Padding(3, 0)
		[
			SNew(SButton).Text(Label(TEXT("Load unindexed scripts"), TEXT("载入未索引脚本")))
			.Visibility_Lambda([this] { return !bPending && !Results.Missing.IsEmpty() ? EVisibility::Visible : EVisibility::Collapsed; })
			.ToolTipText(Label(TEXT("Load only the unindexed Script Blueprints for this search. No assets will be saved."),
				TEXT("仅载入缺少索引的脚本蓝图后重新查询，不保存资产。")))
			.OnClicked(this, &SClingScriptResults::LoadMissing)
		];
	}
	else
	{
		Toggle(Label(TEXT("Errors"), TEXT("错误")), &bErrors, &Errors, ClingScriptResults::Tint(TEXT("error")));
		Toggle(Label(TEXT("Warnings"), TEXT("警告")), &bWarnings, &Warnings, ClingScriptResults::Tint(TEXT("warning")));
		Toggle(Label(TEXT("Notes"), TEXT("提示")), &bNotes, &Notes, ClingScriptResults::Tint(TEXT("note")));
		Tools->AddSlot().FillWidth(1.f)[SNew(SBox)];
		for (const int32 Step : {-1, 1})
		{
			Tools->AddSlot().AutoWidth().VAlign(VAlign_Center).Padding(2, 0)
			[
				SNew(SButton)
				.Text(Step < 0 ? Label(TEXT("Previous"), TEXT("上一个")) : Label(TEXT("Next"), TEXT("下一个")))
				.ToolTipText(Step < 0 ? Label(TEXT("Previous error (Shift+F8)"), TEXT("上一个错误 (Shift+F8)"))
					: Label(TEXT("Next error (F8)"), TEXT("下一个错误 (F8)")))
				.IsEnabled_Lambda([this] { return !bPending && bErrors && Errors > 0; })
				.OnClicked(this, &SClingScriptResults::Move, Step)
			];
		}
	}
	Tools->AddSlot().AutoWidth().VAlign(VAlign_Center).Padding(3, 0)
	[
		SNew(SButton).Text(Label(TEXT("Copy"), TEXT("复制")))
		.ToolTipText(bSearch ? Label(TEXT("Copy visible references"), TEXT("复制当前显示的引用"))
			: Label(TEXT("Copy complete compiler output"), TEXT("复制完整编译输出")))
		.IsEnabled_Lambda([this] { return bSearch ? !Visible.IsEmpty() : !Raw.IsEmpty(); })
		.OnClicked(this, &SClingScriptResults::Copy)
	];
	ChildSlot
	[
		SNew(SVerticalBox)
		+ SVerticalBox::Slot().AutoHeight().Padding(4, 5)[Tools]
		+ SVerticalBox::Slot().AutoHeight().Padding(8, 1, 8, 4)
		[
			SNew(STextBlock).Text(this, &SClingScriptResults::Summary)
			.ToolTipText(this, &SClingScriptResults::Summary).AutoWrapText(true)
			.ColorAndOpacity_Lambda([this] { return bFailed ? ClingScriptResults::Tint(TEXT("error")) : FSlateColor::UseSubduedForeground(); })
		]
		+ SVerticalBox::Slot().FillHeight(1)
		[
			SAssignNew(List, SListView<FRow>).ListItemsSource(&Visible)
			.SelectionMode(ESelectionMode::Single).OnGenerateRow(this, &SClingScriptResults::MakeRow)
			.OnMouseButtonClick(this, &SClingScriptResults::OnRowClicked)
		]
	];
}

TSharedRef<ITableRow> SClingScriptResults::MakeRow(FRow Item, const TSharedRef<STableViewBase>& Owner)
{
	const auto Color = ClingScriptResults::Tint(Item->Severity);
	const TCHAR* Icon = Item->Severity == TEXT("error") ? TEXT("Icons.ErrorWithColor")
		: Item->Severity == TEXT("warning") ? TEXT("Icons.WarningWithColor")
		: bSearch ? TEXT("Icons.Search") : TEXT("Icons.InfoWithColor");
	return SNew(STableRow<FRow>, Owner).Padding(FMargin(6, 3)).ToolTipText(FText::FromString(Item->Detail))
	[
		SNew(SHorizontalBox)
		+ SHorizontalBox::Slot().AutoWidth().Padding(1, 1, 6, 1).VAlign(VAlign_Center)
		[
			SNew(SBox).WidthOverride(14).HeightOverride(14)[SNew(SImage).Image(FAppStyle::GetBrush(Icon))]
		]
		+ SHorizontalBox::Slot().AutoWidth().Padding(1, 1, 9, 1).VAlign(VAlign_Top)
		[
			SNew(SBox).MaxDesiredWidth(270)
			[
				SNew(STextBlock).ColorAndOpacity(Color).OverflowPolicy(ETextOverflowPolicy::Ellipsis)
				.Text(FText::FromString(Item->Location))
			]
		]
		+ SHorizontalBox::Slot().FillWidth(1.f).VAlign(VAlign_Center)
		[
			SNew(STextBlock).AutoWrapText(true).Text(FText::FromString(Item->Message))
		]
	];
}

void SClingScriptResults::ApplyFilter()
{
	Current = INDEX_NONE;
	List->ClearSelection();
	Visible.Reset();
	for (const auto& Item : All)
	{
		const bool bInclude = bSearch ? (bPossible || !Item->Hit->bPossible)
			: Item->Severity == TEXT("error") ? bErrors : Item->Severity == TEXT("warning") ? bWarnings : bNotes;
		if (bInclude) Visible.Add(Item);
	}
	List->RequestListRefresh();
	List->ScrollToTop();
}

void SClingScriptResults::Pending()
{
	bPending = true;
	bPublished = bFailed = false;
	Notice = FText::GetEmpty();
	Raw.Reset();
	Errors = Warnings = Notes = 0;
	All.Reset();
	ApplyFilter();
}

void SClingScriptResults::Superseded()
{
	Pending();
	bPending = false;
	Notice = ClingScriptResults::Label(TEXT("The draft changed. Compile again for current results."), TEXT("草稿已更改，请重新编译。"));
}

void SClingScriptResults::Publish(const FString& Source, const FString& Output,
	const TArray<ClingScriptDiagnostics::FEntry>& Messages, bool bSuccess)
{
	auto View = SourceView.Pin();
	if (!View || !View->Asset.IsValid()) return;
	bPending = false;
	bPublished = true;
	bFailed = !bSuccess;
	Notice = FText::GetEmpty();
	All.Reset();
	Errors = Warnings = Notes = 0;
	Raw = Output;
	const uint32 Revision = FCrc::StrCrc32(*Source);
	for (const auto& Message : Messages)
	{
		auto Row = MakeShared<FItem>();
		if (Message->IsError()) { ++Errors; Row->Severity = TEXT("error"); }
		else if (Message->Severity == TEXT("warning")) { ++Warnings; Row->Severity = TEXT("warning"); }
		else { ++Notes; Row->Severity = TEXT("note"); }
		Row->Location = Message->bInScript ? Message->Method : FPaths::GetCleanFilename(Message->File);
		if (Row->Location.IsEmpty()) Row->Location = Message->Line ? View->Asset->GetName() : Message->Severity;
		if (Message->Line > 0) Row->Location += FString::Printf(TEXT("  %d:%d"), Message->Line, Message->Column);
		Row->Message = Message->Message;
		Row->Detail = Message->File + TEXT("  ") + Row->Location + TEXT("\n") + Row->Message;
		if (Message->bInScript || (!Message->File.IsEmpty() && !FPaths::IsRelative(Message->File) && Message->Line > 0))
		{
			Row->Hit = MakeShared<ClingScriptReferences::FHit>();
			Row->Hit->Target = Message->bInScript ? View->Asset->GetPathName() : Message->File;
			Row->Hit->bFile = !Message->bInScript;
			Row->Hit->Member = Message->Method;
			Row->Hit->Line = Message->Line;
			Row->Hit->Column = Message->Column;
			Row->Hit->Revision = Revision;
		}
		All.Add(MoveTemp(Row));
	}
	if (bFailed) bErrors = true;
	ApplyFilter();
}

FReply SClingScriptResults::Move(int32 Step)
{
	for (int32 Count = 0; Count < Visible.Num(); ++Count)
	{
		Current = Current == INDEX_NONE ? (Step < 0 ? Visible.Num() - 1 : 0)
			: (Current + Visible.Num() + Step) % Visible.Num();
		const auto Item = Visible[Current];
		if (Item->Severity == TEXT("error") && Item->Hit)
		{
			List->SetSelection(Item);
			List->RequestScrollIntoView(Item);
			return Open(Item);
		}
	}
	return FReply::Handled();
}

FReply SClingScriptResults::Open(FRow Item)
{
	if (!Item || !Item->Hit) return FReply::Handled();
	Current = Visible.IndexOfByKey(Item);
	Notice = FText::GetEmpty();
	const auto Hit = Item->Hit;
	if (Hit->Node)
	{
		Hit->Node->FinalizeSearchData();
		return Hit->Node->OnClick();
	}
	if (Hit->bFile)
	{
		FString Text;
		if ((!bSearch || (FFileHelper::LoadFileToString(Text, *Hit->Target) && Hit->Revision == FCrc::StrCrc32(*Text)))
			&& SClingCodeEditor::OpenExternalSource(Hit->Target, Hit->Line - 1, Hit->Column - 1)) return FReply::Handled();
	}
	else if (auto View = SourceView.Pin(); View && View->RevealResult(*Hit)) return FReply::Handled();

	using ClingScriptResults::Label;
	Notice = bSearch ? Label(TEXT("Source changed or unavailable. Search again."), TEXT("源文件已变化或无法定位，请重新查找。"))
		: Label(TEXT("Source changed or unavailable. Compile again."), TEXT("源文件已变化或无法定位，请重新编译。"));
	return FReply::Handled();
}

FReply SClingScriptResults::Copy()
{
	FString Text = Raw;
	if (bSearch)
		for (const auto& Row : Visible) Text += Row->Detail + LINE_TERMINATOR;
	FPlatformApplicationMisc::ClipboardCopy(*Text);
	return FReply::Handled();
}

void SClingScriptResults::Find(const FString& Name, bool bGlobal)
{
	auto View = SourceView.Pin();
	if (!View || !View->Asset.IsValid()) return;
	const FString Symbol = Name.TrimStartAndEnd();
	QueryBox->SetText(FText::FromString(Symbol));
	Search.Reset();
	Loading.Reset();
	Results = {};
	All.Reset();
	ApplyFilter();
	Notice = FText::GetEmpty();
	bPending = bPublished = false;
	if (!ClingScriptReferences::IsSymbol(Symbol))
	{
		Notice = ClingScriptResults::Label(TEXT("Choose a member or enter one C++ identifier."), TEXT("请选择成员或输入一个 C++ 标识符。"));
		return;
	}

	auto& Asset = *View->Asset.Get();
	const FString Source = FClingScriptDocument::Read(Asset);
	const auto* Member = View->Doc.Find(Symbol);
	const bool bMember = Source.Equals(View->Doc.Text, ESearchCase::CaseSensitive)
		? Member && Member->Name.Equals(Symbol, ESearchCase::CaseSensitive)
		: ClingScriptReferences::DeclaresMember(Source, Symbol);
	Request = ClingScriptReferences::Query(Asset, Symbol, bMember, bGlobal);
	if (!bIncludeBlueprints) Request.BlueprintTerm.Reset();
	if (!bGlobal)
	{
		ClingScriptReferences::FindInSource(Request, Request.Target, Source, false, Results);
		UpdateReferences();
		return;
	}
	Search = MakeUnique<ClingScriptReferences::FSearch>(Request, Asset);
	BeginPolling();
}

FReply SClingScriptResults::LoadMissing()
{
	if (!bPending && !Results.Missing.IsEmpty())
	{
		Loading = UAssetManager::GetStreamableManager().RequestAsyncLoad(Results.Missing);
		if (Loading) BeginPolling();
		else Notice = ClingScriptResults::Label(TEXT("Could not load unindexed scripts."), TEXT("无法载入缺少索引的脚本。"));
	}
	return FReply::Handled();
}

void SClingScriptResults::BeginPolling()
{
	bPending = true;
	if (bPolling) return;
	bPolling = true;
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateSPLambda(this, [this](float)
	{
		if (bPending) PollSearch();
		bPolling = bPending;
		return bPolling;
	}), .04f);
}

void SClingScriptResults::PollSearch()
{
	if (Loading)
	{
		if (!Loading->HasLoadCompleted() && !Loading->WasCanceled()) return;
		auto View = SourceView.Pin();
		// Snapshot before releasing the strong references to the requested assets.
		if (View && View->Asset.IsValid())
		{
			All.Reset();
			Results = {};
			ApplyFilter();
			Search = MakeUnique<ClingScriptReferences::FSearch>(Request, *View->Asset.Get());
		}
		Loading.Reset();
	}
	bPending = Search && !Search->Poll(Results);
	if (!bPending) Search.Reset();
	if (!bPending || Results.Matches.Num() > All.Num()) UpdateReferences();
}

void SClingScriptResults::UpdateReferences()
{
	bPublished = true;
	// Append late graph results without losing the user's scroll or selection.
	for (int32 Index = All.Num(); Index < Results.Matches.Num(); ++Index)
	{
		const auto& Hit = Results.Matches[Index];
		auto Row = MakeShared<FItem>();
		Row->Hit = Hit;
		Row->Location = Hit->bFile ? FPaths::GetCleanFilename(Hit->Target) : FPaths::GetBaseFilename(Hit->Target);
		if (!Hit->Member.IsEmpty()) Row->Location += TEXT("  ›  ") + Hit->Member;
		if (Hit->Line) Row->Location += FString::Printf(TEXT("  %d:%d"), Hit->Line, Hit->Column);
		Row->Severity = Hit->bPossible ? TEXT("candidate") : TEXT("reference");
		Row->Message = Hit->Text.IsEmpty() ? Request.Name : Hit->Text;
		if (Hit->bPossible) Row->Message = ClingScriptResults::Label(TEXT("[Candidate] "), TEXT("[候选] ")).ToString() + Row->Message;
		Row->Detail = Hit->Target + TEXT("  ") + Row->Location + TEXT("\n") + Row->Message;
		if (bPossible || !Hit->bPossible) Visible.Add(Row);
		All.Add(MoveTemp(Row));
	}
	List->RequestListRefresh();
}

FText SClingScriptResults::Summary() const
{
	using ClingScriptResults::Label;
	if (!Notice.IsEmpty()) return Notice;
	if (!bSearch)
	{
		if (bPending) return Label(TEXT("Compiling…"), TEXT("正在编译…"));
		if (!bPublished) return Label(TEXT("Compile C++ to see messages."), TEXT("编译 C++ 后在这里查看结果。"));
		if (!bFailed) return Label(TEXT("Compilation succeeded."), TEXT("编译成功。"));
		return Label(TEXT("Compilation failed. Select a location to open the source."), TEXT("编译失败。点击带行号的记录定位源码。"));
	}
	if (Loading) return Label(TEXT("Loading unindexed scripts…"), TEXT("正在载入缺少索引的脚本…"));
	if (bPending && Results.BlueprintProgress != INDEX_NONE)
		return FText::Format(Label(TEXT("{0} · {1} results so far · Searching Blueprints {2}%"), TEXT("{0} · 已显示 {1} 条 · 正在查询蓝图 {2}%")),
			FText::FromString(Request.Name), FText::AsNumber(Visible.Num()), FText::AsNumber(Results.BlueprintProgress));
	if (bPending) return Label(TEXT("Searching project scripts…"), TEXT("正在查询项目脚本…"));
	if (!bPublished) return Label(TEXT("Right-click a member, or enter a symbol to find its uses."), TEXT("右击成员或输入标识符查找引用。"));
	const auto Scope = Request.bGlobal ? Label(TEXT("Project"), TEXT("全局")) : Label(TEXT("This class"), TEXT("类内"));
	FString Text = FText::Format(Label(TEXT("{0} · {1} · Showing {2} of {3}"), TEXT("{0} · {1} · 显示 {2} / {3} 条")),
		Scope, FText::FromString(Request.Name), FText::AsNumber(Visible.Num()), FText::AsNumber(Results.Total)).ToString();
	auto Missing = [&Text](int32 Number, const FText& Kind)
	{
		if (Number) Text += TEXT("   ·   ") + Kind.ToString() + FString::Printf(TEXT(" %d"), Number);
	};
	Missing(Results.Missing.Num(), Label(TEXT("Unindexed scripts"), TEXT("未索引脚本")));
	Missing(Results.UnindexedGraphs, Label(TEXT("Incomplete Blueprint indexes"), TEXT("蓝图索引未就绪")));
	Missing(Results.Unreadable, Label(TEXT("Unreadable files"), TEXT("无法读取的文件")));
	return FText::FromString(Text);
}
