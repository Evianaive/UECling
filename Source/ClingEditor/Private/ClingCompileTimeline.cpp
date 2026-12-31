#include "ClingCompileTimeline.h"
#include "ClingCompileTrace.h"
#include "ClingScriptBlueprint.h"
#include "Async/Async.h"
#include "Dom/JsonObject.h"
#include "Framework/Docking/TabManager.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Internationalization/Culture.h"
#include "Internationalization/Internationalization.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Rendering/DrawElements.h"
#include "Serialization/Archive.h"
#include "Serialization/JsonSerializer.h"
#include "Styling/AppStyle.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/Input/SCheckBox.h"
#include "Widgets/Input/SComboBox.h"
#include "Widgets/Layout/SBorder.h"
#include "Widgets/Layout/SBox.h"
#include "Widgets/Layout/SScrollBox.h"
#include "Widgets/SLeafWidget.h"
#include "Widgets/Text/STextBlock.h"
#include <atomic>
#include <cstring>

#define LOCTEXT_NAMESPACE "UEClingCompileTimeline"

namespace ClingCompileTimeline
{
static const FName TabId(TEXT("UEClingCompileTimeline"));
const FName AssetTabId(TEXT("ClingScriptBlueprint_CompileTimeline"));

static bool Chinese()
{
	return FInternationalization::Get().GetCurrentLanguage()->GetTwoLetterISOLanguageName() == TEXT("zh");
}

FText Title()
{
	return Chinese() ? INVTEXT("编译时间线") : LOCTEXT("Title", "Compile Timeline");
}

FText AssetTooltip()
{
	return Chinese() ? INVTEXT("查看当前脚本的编译进度、各阶段耗时和历史记录。取消勾选“仅当前脚本”可查看整个项目。")
		: LOCTEXT("AssetTimeline", "View compile times and history for this Script Blueprint. Clear This script only to see the whole project.");
}

bool FRecord::Read(const FString& Directory)
{
	*this = {};
	FString Data;
	if (!FFileHelper::LoadFileToString(Data, *(Directory / TEXT("events.jsonl")),
		FFileHelper::EHashOptions::None, FILEREAD_AllowWrite | FILEREAD_Silent))
		return false;
	return Parse(Directory, MoveTemp(Data));
}

bool FRecord::Parse(const FString& Directory, FString Data)
{
	*this = {};
	// Never parse a partial write. A previous session cannot still be running.
	int32 Complete;
	if (!Data.FindLastChar('\n', Complete)) return false;
	Data.LeftInline(Complete);
	TArray<FString> Lines;
	Data.ParseIntoArrayLines(Lines);
	for (const auto& Line : Lines)
	{
		TSharedPtr<FJsonObject> Row;
		FString Event, Label;
		double Ms = 0;
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Line), Row) || !Row ||
			!Row->TryGetStringField(TEXT("event"), Event) || !Row->TryGetNumberField(TEXT("ms"), Ms) ||
			!FMath::IsFinite(Ms) || Ms < 0) return false;
		if (Id.IsEmpty())
		{
			FString Session;
			int32 Version;
			if (Event != TEXT("begin") || !Row->TryGetNumberField(TEXT("version"), Version) || Version != 1 ||
				!Row->TryGetStringField(TEXT("job"), Id) || Id.IsEmpty() || !Directory.EndsWith(TEXT("_") + Id) ||
				!Row->TryGetStringField(TEXT("kind"), Kind) || !Row->TryGetStringField(TEXT("target"), Target) ||
				!Row->TryGetNumberField(TEXT("clock"), StartSeconds) || !Row->TryGetStringField(TEXT("session"), Session)) return false;
			Row->TryGetStringField(TEXT("plan"), Plan);
			State = Session == FClingCompileTrace::Session() ? TEXT("running") : TEXT("interrupted");
		}
		else if (Event == TEXT("step") || Event == TEXT("service"))
		{
			auto& Lane = Event == TEXT("step") ? Editor : Service;
			if (!Row->TryGetStringField(TEXT("label"), Label) || (!Lane.IsEmpty() && Ms < Lane.Last().Ms)) return false;
			// The next editor marker closes exactly one Link, including a
			// failed optional PCM attempt followed by a textual retry.
			const TSharedPtr<FJsonObject>* Detail;
			if (Event == TEXT("step") && !Lane.IsEmpty() && Lane.Last().Label == TEXT("Link") &&
				Row->TryGetObjectField(TEXT("previous_link"), Detail) && Detail->IsValid())
				Lane.Last().Link = *Detail;
			// A live PCM count update is part of the same build interval.
			if (Label != TEXT("pcm") || Lane.IsEmpty() || Lane.Last().Label != Label)
				Lane.Add({MoveTemp(Label), Ms});
		}
		else if (Event == TEXT("service_end"))
		{
			const TArray<TSharedPtr<FJsonValue>>* Markers;
			if (Row->TryGetArrayField(TEXT("markers"), Markers) && !Markers->IsEmpty())
			{
				Service.Reset();
				for (const auto& Item : *Markers)
				{
					const TSharedPtr<FJsonObject>* Marker;
					double Offset;
					if (!Item || !Item->TryGetObject(Marker) || !Marker->IsValid() ||
						!(*Marker)->TryGetStringField(TEXT("label"), Label) || !(*Marker)->TryGetNumberField(TEXT("ms"), Offset) ||
						!FMath::IsFinite(Offset) || Offset < 0 || Offset > Ms ||
						(!Service.IsEmpty() && Offset < Service.Last().Ms)) return false;
					if (Label != TEXT("pcm") || Service.IsEmpty() || Service.Last().Label != Label)
						Service.Add({MoveTemp(Label), Offset});
				}
			}
			ServiceMs = Ms;
			Row->TryGetNumberField(TEXT("created"), Created);
			Row->TryGetNumberField(TEXT("cached"), Cached);
			Row->TryGetNumberField(TEXT("actions"), Actions);
		}
		else if (Event == TEXT("end"))
		{
			if (!Row->TryGetStringField(TEXT("state"), State)) return false;
			EndMs = Ms;
			break;
		}
	}
	return !Id.IsEmpty();
}

double FRecord::Elapsed() const
{
	if (EndMs >= 0) return EndMs;
	if (!IsRunning()) return Editor.IsEmpty() ? 0 : Editor.Last().Ms;
	return FMath::Max(0., (FPlatformTime::Seconds() - StartSeconds) * 1000.);
}

void FHistory::Update(const TArray<TSharedPtr<FString>>& Keys)
{
	if (bFollow) Selected = Keys.IsEmpty() ? FString() : *Keys[0];
}

void FHistory::Pin(const FString& Key)
{
	Selected = Key;
	bFollow = false;
}

static FString Duration(double Ms)
{
	if (Ms < 0) return TEXT("—");
	return Ms >= 1000 ? FString::Printf(TEXT("%.3f s"), Ms * .001) : FString::Printf(TEXT("%.2f ms"), Ms);
}

FString FMarker::LinkSummary() const
{
	if (!Link) return {};
	auto Read = [this](const TCHAR* Key)
	{
		double Value;
		return Link->TryGetNumberField(Key, Value) && FMath::IsFinite(Value) && Value >= 0. ? Value : -1.;
	};
	const double Total = Read(TEXT("link_roundtrip_ms"));
	if (Total < 0.) return {};
	const double Dispatch = Read(TEXT("dispatch_ms")), Wait = Read(TEXT("lock_ms")), Lld = Read(TEXT("link_ms"));
	bool bLaunch = false;
	Link->TryGetBoolField(TEXT("launched"), bLaunch);
	const double Launch = bLaunch ? Read(TEXT("launch_ms")) : 0.;
	FString Summary = TEXT("LLD ") + Duration(Lld);
	const bool bChinese = Chinese();
	const double Marker = Read(TEXT("marker_ms"));
	if (Marker >= 1.)
		Summary += (bChinese ? TEXT("   ·   写入时间线 ") : TEXT("   ·   Trace write ")) + Duration(Marker);
	Summary += (bChinese ? TEXT("   ·   调度 ") : TEXT("   ·   Dispatch ")) + Duration(Dispatch);
	Summary += (bChinese ? TEXT("   ·   等锁 ") : TEXT("   ·   Lock wait ")) + Duration(Wait);
	if (bLaunch)
		Summary += (bChinese ? TEXT("   ·   创建进程 ") : TEXT("   ·   Launch ")) + Duration(Launch);
	// IPC, argument preparation, process initialization after CreateProc
	// and scheduling on return are not distinguishable from the outside.
	if (Lld >= 0. && Dispatch >= 0. && Wait >= 0. && Launch >= 0.)
		Summary += (bChinese ? TEXT("   ·   其他 ") : TEXT("   ·   Other ")) +
			Duration(FMath::Max(0., Total - Dispatch - Wait - Launch - Lld));
	int32 Libraries;
	if (Link->TryGetNumberField(TEXT("library_count"), Libraries) && Libraries >= 0)
		Summary += bChinese ? FString::Printf(TEXT("   ·   %d 个库"), Libraries)
			: FString::Printf(TEXT("   ·   %d libraries"), Libraries);
	return Summary;
}

// Keep trace keys stable across editor languages and in tooltips and logs.
static FString DisplayLabel(const FString& Label)
{
	if (!Chinese()) return Label;
	static const TMap<FString, FString> Labels = {
		{TEXT("running"), TEXT("编译中")}, {TEXT("complete"), TEXT("编译完成")},
		{TEXT("failed"), TEXT("编译失败")}, {TEXT("cancelled"), TEXT("已取消")},
		{TEXT("superseded"), TEXT("已被新任务取代")}, {TEXT("interrupted"), TEXT("已中断")},
		{TEXT("active"), TEXT("已生效")},
		{TEXT("Parse and validate"), TEXT("解析并校验源码")},
		{TEXT("Generate Worker source"), TEXT("生成 Worker 源码")},
		{TEXT("Queue Worker"), TEXT("提交到 Worker 队列")},
		{TEXT("Prepare interpreter and Worker"), TEXT("准备解释器和 Worker")},
		{TEXT("Prepare native Editor PCM"), TEXT("准备编辑器原生 PCM")},
		{TEXT("Build Editor PCM"), TEXT("构建编辑器 PCM")},
		{TEXT("Validate shared PCM files"), TEXT("检查共享 PCM 文件")},
		{TEXT("Open Worker session"), TEXT("打开 Worker 会话")},
		{TEXT("Compile (Worker round trip)"), TEXT("编译（含 Worker 通信）")},
		{TEXT("Link"), TEXT("链接")},
		{TEXT("Handle link failure"), TEXT("处理链接失败")},
		{TEXT("Retry optional headers as text"), TEXT("按文本头重试")},
		{TEXT("Commit artifact"), TEXT("保存编译产物")},
		{TEXT("Dispatch to editor"), TEXT("返回编辑器")},
		{TEXT("Load artifact"), TEXT("加载编译产物")},
		{TEXT("Run entry point"), TEXT("执行入口函数")},
		{TEXT("Revalidate inputs"), TEXT("复核编译输入")},
		{TEXT("Check layouts and exports"), TEXT("检查布局和导出符号")},
		{TEXT("Apply class and fields"), TEXT("应用类和字段")},
		{TEXT("K2 graphs"), TEXT("编译 K2 图")},
		{TEXT("Publish and refresh"), TEXT("发布并刷新")},
		{TEXT("Parse  >  Generate  >  Worker if needed  >  K2  >  Publish"), TEXT("解析 → 生成代码 → 按需调用 Worker → K2 → 发布")}
	};
	if (const auto* Localized = Labels.Find(Label)) return *Localized;
	return Label;
}

static FString ShortName(const FString& Key)
{
	FString Ticks, Id;
	if (!Key.Split(TEXT("_"), &Ticks, &Id)) return Key;
	const auto Stamp = FDateTime(FCString::Atoi64(*Ticks));
	return Stamp.ToString(TEXT("%m-%d %H:%M:%S")) + TEXT(" UTC   ·   ") + Id.Left(8);
}

static TArray<FString> FindJobs(const FString& Root)
{
	TArray<FString> Names;
	IFileManager::Get().FindFiles(Names, *(Root / TEXT("*")), false, true);
	Names.RemoveAll([](const FString& Name)
	{
		FString Ticks, Id;
		FGuid Guid;
		int64 Value = 0;
		return !Name.Split(TEXT("_"), &Ticks, &Id) || !FGuid::ParseExact(Id, EGuidFormats::Digits, Guid) ||
			!LexTryParseString(Value, *Ticks) || Value < 0 || Value > FDateTime::MaxValue().GetTicks();
	});
	Names.Sort(TGreater<FString>());
	return Names;
}

static std::atomic_bool StopIndex{false};

// The folder only identifies the job. Resolve its immutable 'begin' row once
// outside Slate, sharing the result across every open asset editor. No asset
// loads, UObject access or secondary on-disk cache on the background thread.
struct FAssetIndex
{
	using FSnapshot = TSharedPtr<const FAssetIndex, ESPMode::ThreadSafe>;
	uint64 Catalog = 0;
	TArray<FString> Jobs;
	TMap<FString, FString> Targets; // Empty for builds outside Script Blueprint.

	static bool ReadHeader(const FString& Path, FString& Data)
	{
		TUniquePtr<FArchive> File(IFileManager::Get().CreateFileReader(*Path, FILEREAD_AllowWrite | FILEREAD_Silent));
		if (!File || File->TotalSize() <= 0) return false;
		uint8 Bytes[1024];
		const int32 Count = int32(FMath::Min<int64>(sizeof(Bytes), File->TotalSize()));
		File->Serialize(Bytes, Count);
		if (File->IsError()) return false;
		if (const auto* End = static_cast<const uint8*>(std::memchr(Bytes, '\n', Count)))
		{
			FFileHelper::BufferToString(Data, Bytes, int32(End - Bytes + 1));
			return true;
		}
		// Unusually long asset paths or plans can extend past the first block.
		File->Seek(0);
		int32 End;
		if (!FFileHelper::LoadFileToString(Data, *File) || !Data.FindChar('\n', End)) return false;
		Data.LeftInline(End + 1);
		return true;
	}

	static FSnapshot Build(const FString& Root, uint64 Version, FSnapshot Previous)
	{
		auto Index = MakeShared<FAssetIndex, ESPMode::ThreadSafe>();
		Index->Catalog = Version;
		Index->Jobs = FindJobs(Root);
		Index->Targets.Reserve(Index->Jobs.Num());
		for (const auto& Job : Index->Jobs)
		{
			if (StopIndex.load()) return nullptr;
			if (const FString* Found = Previous ? Previous->Targets.Find(Job) : nullptr)
			{
				Index->Targets.Add(Job, *Found);
				continue;
			}
			FString Data;
			if (!ReadHeader(Root / Job / TEXT("events.jsonl"), Data)) continue;
			FRecord Header;
			if (Header.Parse(Job, MoveTemp(Data)))
				Index->Targets.Add(Job, Header.Kind == TEXT("Script Blueprint") ? MoveTemp(Header.Target) : FString());
		}
		return Index;
	}
};

static FAssetIndex::FSnapshot IndexSnapshot;
static TFuture<FAssetIndex::FSnapshot> IndexScan;

// On the game thread the editor already knows the exact job for this asset.
// Don't wait for thousands of historical files to show the first live step.
static TMap<FString, FString> LatestScripts;
void ScriptStarted(const FString& Target, const FString& Directory)
{
	if (IsInGameThread() && !Directory.IsEmpty())
		LatestScripts.Add(Target, FPaths::GetCleanFilename(Directory));
}

static const FAssetIndex* PollIndex()
{
	if (StopIndex.load()) return nullptr;
	if (IndexScan.IsValid() && IndexScan.IsReady())
	{
		IndexSnapshot = IndexScan.Consume();
		if (IndexSnapshot && IndexSnapshot->Catalog == FClingCompileTrace::CatalogRevision()) LatestScripts.Reset();
	}
	const uint64 Version = FClingCompileTrace::CatalogRevision();
	if (!IndexScan.IsValid() && (!IndexSnapshot || IndexSnapshot->Catalog != Version))
	{
		IndexScan = Async(EAsyncExecution::ThreadPool,
			[Root = FClingCompileTrace::Root(), Version, Previous = IndexSnapshot]
			{
				return FAssetIndex::Build(Root, Version, Previous);
			});
	}
	return IndexSnapshot.Get();
}

class SStageBar final : public SLeafWidget
{
public:
	SLATE_BEGIN_ARGS(SStageBar) {}
		SLATE_ARGUMENT(double, Start)
		SLATE_ARGUMENT(double, End)
		SLATE_ATTRIBUTE(double, Total)
		SLATE_ARGUMENT(FLinearColor, Color)
	SLATE_END_ARGS()

	void Construct(const FArguments& Args)
	{
		Start = Args._Start;
		End = Args._End;
		Total = Args._Total;
		Color = Args._Color;
	}

	virtual FVector2D ComputeDesiredSize(float) const override { return FVector2D(72, 12); }

	virtual int32 OnPaint(const FPaintArgs&, const FGeometry& Geometry, const FSlateRect&, FSlateWindowElementList& Elements,
		int32 Layer, const FWidgetStyle&, bool) const override
	{
		const auto* Brush = FAppStyle::GetBrush("WhiteBrush");
		const FVector2f Size = Geometry.GetLocalSize();
		FSlateDrawElement::MakeBox(Elements, Layer, Geometry.ToPaintGeometry(), Brush, ESlateDrawEffect::None, FLinearColor(1,1,1,.055f));
		const double Length = Total.Get();
		if (Length <= 0 || Size.X < 1) return Layer;
		const float X = FMath::Clamp(float(Start / Length) * Size.X, 0.f, Size.X - 1.f);
		const float W = FMath::Clamp(float(((End < 0 ? Length : End) - Start) / Length) * Size.X, 1.f, Size.X - X);
		FSlateDrawElement::MakeBox(Elements, Layer + 1,
			Geometry.ToPaintGeometry(FVector2f(W, Size.Y), FSlateLayoutTransform(FVector2f(X, 0))),
			Brush, ESlateDrawEffect::None, Color);
		return Layer + 1;
	}

private:
	double Start = 0, End = 0;
	TAttribute<double> Total;
	FLinearColor Color;
};

class SCompileTimeline final : public SCompoundWidget
{
	using FKey = TSharedPtr<FString>;
public:
	SLATE_BEGIN_ARGS(SCompileTimeline) {}
		SLATE_ARGUMENT(TWeakObjectPtr<UClingScriptBlueprint>, Asset)
	SLATE_END_ARGS()

	void Construct(const FArguments& Args)
	{
		Asset = Args._Asset;
		bLocal = bAssetOnly = Asset.IsValid();
		FSlateFontInfo TotalFont = FAppStyle::GetFontStyle("BoldFont");
		TotalFont.Size = 12;
		ChildSlot
		[
			SNew(SBorder).Padding(10).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder"))
			[
				SNew(SVerticalBox)
				+ SVerticalBox::Slot().AutoHeight()
				[
					SNew(SHorizontalBox).Visibility(bLocal ? EVisibility::Visible : EVisibility::Collapsed)
					+ SHorizontalBox::Slot().AutoWidth().Padding(0, 0, 10, 8)
					[
						SNew(SCheckBox).Tag(TEXT("UECling.ThisScriptOnly"))
						.ToolTipText(AssetTooltip())
						.IsChecked_Lambda([this] { return bAssetOnly ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
						.OnCheckStateChanged_Lambda([this](ECheckBoxState State)
						{
							bAssetOnly = State == ECheckBoxState::Checked;
							ResetScope();
							Poll();
						})
						[SNew(STextBlock).Text(Chinese() ? INVTEXT("仅当前脚本") : LOCTEXT("OnlyAsset", "This script only"))]
					]
					+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center).Padding(0, 0, 0, 8)
					[
						SNew(STextBlock).ColorAndOpacity(FSlateColor::UseSubduedForeground())
						.OverflowPolicy(ETextOverflowPolicy::Ellipsis)
						.Text_Lambda([this] { return bAssetOnly ? FText::FromString(GetNameSafe(Asset.Get())) :
							(Chinese() ? INVTEXT("整个项目") : LOCTEXT("All", "All project builds")); })
						.ToolTipText_Lambda([this] { return FText::FromString(Scope); })
					]
				]
				+ SVerticalBox::Slot().AutoHeight().Padding(0,0,0,8)
				[
					SNew(SHorizontalBox)
					+ SHorizontalBox::Slot().FillWidth(1)
					[
						SAssignNew(Picker, SComboBox<FKey>).OptionsSource(&Keys)
						.OnGenerateWidget_Lambda([](FKey Item)
						{
							FRecord Entry;
							FString Title = ShortName(*Item);
							if (Entry.Read(FClingCompileTrace::Root() / *Item))
							{
								Title += TEXT("   ·   ") + Entry.Kind + TEXT("   ·   ") + DisplayLabel(Entry.State);
								if (Entry.EndMs >= 0) Title += TEXT("   ·   ") + Duration(Entry.EndMs);
							}
							return SNew(STextBlock).Text(FText::FromString(Title)).ToolTipText(FText::FromString(Entry.Target));
						})
						.OnSelectionChanged_Lambda([this](FKey Item, ESelectInfo::Type How)
						{
							if (!Item || How == ESelectInfo::Direct) return;
							History.Pin(*Item);
							Load();
						})
						[
							SNew(STextBlock).Text_Lambda([this]()
							{
								return History.Selected.IsEmpty() ? (Chinese() ? INVTEXT("编译历史") : LOCTEXT("History", "Compile history")) : FText::FromString(ShortName(History.Selected));
							})
							.OverflowPolicy(ETextOverflowPolicy::Ellipsis)
							.ToolTipText_Lambda([this] { return FText::FromString(History.Selected); })
						]
					]
					+ SHorizontalBox::Slot().AutoWidth().Padding(8,0)
					[
						SNew(SCheckBox)
						.IsChecked_Lambda([this]() { return History.bFollow ? ECheckBoxState::Checked : ECheckBoxState::Unchecked; })
						.OnCheckStateChanged_Lambda([this](ECheckBoxState Check)
						{
							History.bFollow = Check == ECheckBoxState::Checked;
							if (History.bFollow) Picker->ClearSelection();
							History.Update(Keys);
							Load();
						})
						[SNew(STextBlock).Text(Chinese() ? INVTEXT("跟随最新") : LOCTEXT("Follow", "Follow latest"))]
					]
					+ SHorizontalBox::Slot().AutoWidth()
					[
						SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton").Text(Chinese() ? INVTEXT("文件夹") : LOCTEXT("Folder", "Folder"))
						.ToolTipText(Chinese() ? INVTEXT("打开本次编译记录所在的目录") : LOCTEXT("OpenFolder", "Open this build's timeline directory"))
						.IsEnabled_Lambda([this]() { return !History.Selected.IsEmpty(); })
						.OnClicked_Lambda([this]()
						{
							FPlatformProcess::ExploreFolder(*(FClingCompileTrace::Root() / History.Selected));
							return FReply::Handled();
						})
					]
				]
				+ SVerticalBox::Slot().AutoHeight()
				[
					SNew(SHorizontalBox).Visibility_Lambda([this] { return Record.Id.IsEmpty() ? EVisibility::Collapsed : EVisibility::Visible; })
					+ SHorizontalBox::Slot().FillWidth(1).VAlign(VAlign_Center).Padding(0,3,8,6)
					[
						SNew(STextBlock).Font(FAppStyle::GetFontStyle("BoldFont")).OverflowPolicy(ETextOverflowPolicy::Ellipsis)
						.Text_Lambda([this] { return FText::FromString(DisplayLabel(Record.State)); })
						.ToolTipText_Lambda([this] { return FText::FromString(Record.Id); })
					]
					+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center).Padding(0,3,0,6)
					[
						SNew(STextBlock).Font(TotalFont)
						.Text_Lambda([this]
						{
							if (Record.Id.IsEmpty()) return FText::GetEmpty();
							const TCHAR* Label = Record.EndMs >= 0 ? (Chinese() ? TEXT("总耗时") : TEXT("Total")) :
								(Chinese() ? TEXT("已用时") : TEXT("Elapsed"));
							return FText::FromString(FString(Label) + TEXT("   ") + Duration(Record.Elapsed()));
						})
					]
				]
				+ SVerticalBox::Slot().FillHeight(1)
				[
					SNew(SScrollBox)
					+ SScrollBox::Slot()[SAssignNew(Rows, SVerticalBox)]
				]
			]
		];
		if (bLocal) ResetScope();
		else Poll();
	}

	// A restored, inactive dock tab must not scan history or keep Slate awake.
	void Tick(const FGeometry& Geometry, double Now, float Delta) override
	{
		SCompoundWidget::Tick(Geometry, Now, Delta);
		if (Now >= NextPoll)
		{
			Poll();
			NextPoll = Now + .2;
		}
	}

private:
	TWeakObjectPtr<UClingScriptBlueprint> Asset;
	bool bLocal = false, bAssetOnly = false;
	FString Scope;
	double NextPoll = 0;
	FHistory History;
	TArray<FKey> Keys;
	TSharedPtr<SComboBox<FKey>> Picker;
	TSharedPtr<SVerticalBox> Rows;
	FRecord Record;
	uint64 Revision = 0, Catalog = MAX_uint64;

	void ResetScope()
	{
		Scope = bAssetOnly ? GetPathNameSafe(Asset.Get()) : FString();
		Catalog = MAX_uint64;
		History = {};
		Keys.Reset();
		Picker->ClearSelection();
		Picker->RefreshOptions();
		Load();
	}

	void Poll()
	{
		if (bAssetOnly && !Scope.Equals(GetPathNameSafe(Asset.Get()), ESearchCase::CaseSensitive)) ResetScope();
		if (Catalog != FClingCompileTrace::CatalogRevision())
		{
			if (bAssetOnly)
			{
				const auto* Index = PollIndex();
				if (Index && Catalog != Index->Catalog)
				{
					TArray<FString> Matching;
					for (const auto& Job : Index->Jobs)
					{
						const FString* Target = Index->Targets.Find(Job);
						if (Target && *Target == Scope) Matching.Add(Job);
					}
					Refresh(MoveTemp(Matching), Index->Catalog);
				}
				if (const FString* Latest = LatestScripts.Find(Scope); Latest && (Keys.IsEmpty() || *Keys[0] != *Latest))
				{
					Keys.Insert(MakeShared<FString>(*Latest), 0);
					Picker->RefreshOptions();
					History.Update(Keys);
					Load();
				}
			}
			else
			{
				const uint64 Version = FClingCompileTrace::CatalogRevision();
				if (IndexSnapshot && IndexSnapshot->Catalog == Version) Refresh(IndexSnapshot->Jobs, Version);
				else Refresh(FindJobs(FClingCompileTrace::Root()), Version);
			}
		}
		if (Revision != FClingCompileTrace::Revision())
		{
			Revision = FClingCompileTrace::Revision();
			if (Record.IsRunning() || Record.Id.IsEmpty()) Load();
		}
		if (Record.IsRunning()) Invalidate(EInvalidateWidgetReason::Paint);
	}

	void Refresh(TArray<FString> Names, uint64 Version)
	{
		Catalog = Version;
		Revision = FClingCompileTrace::Revision();
		bool bChanged = Names.Num() != Keys.Num();
		for (int32 I = 0; !bChanged && I < Names.Num(); ++I) bChanged = Names[I] != *Keys[I];
		if (bChanged)
		{
			Keys.Reset();
			for (auto& Key : Names) Keys.Add(MakeShared<FString>(MoveTemp(Key)));
			Picker->RefreshOptions();
		}
		History.Update(Keys);
		Load();
	}

	void Load()
	{
		Rows->ClearChildren();
		if (bAssetOnly && History.Selected.IsEmpty())
		{
			Record = {};
			Rows->AddSlot().AutoHeight()[SNew(STextBlock).AutoWrapText(true).Text(Catalog == MAX_uint64
				? (Chinese() ? INVTEXT("正在读取编译历史…") : LOCTEXT("Loading", "Reading compile history…"))
				: (Chinese() ? INVTEXT("当前脚本还没有编译记录。在源码页按 F7，或取消勾选“仅当前脚本”查看项目记录。")
					: LOCTEXT("NoAssetJobs", "No builds for this script yet. Press F7 in the source tab or clear This script only to see all builds.")))];
			return;
		}
		if (History.Selected.IsEmpty() || !Record.Read(FClingCompileTrace::Root() / History.Selected))
		{
			Record = {};
			Rows->AddSlot().AutoHeight()[SNew(STextBlock).AutoWrapText(true).Text(History.Selected.IsEmpty()
				? (Chinese() ? INVTEXT("编译脚本后，这里会显示时间线。") : LOCTEXT("Empty", "Compile a script to start its timeline."))
				: (Chinese() ? INVTEXT("无法读取这次编译记录。") : LOCTEXT("Unavailable", "This compile record is unavailable.")))];
			return;
		}
		Rows->AddSlot().AutoHeight().Padding(0,4)
		[SNew(STextBlock).Font(FAppStyle::GetFontStyle("BoldFont")).AutoWrapText(true)
			.Text(FText::FromString(Record.Kind + TEXT("   ·   ") + Record.Target))];
		Rows->AddSlot().AutoHeight().Padding(0,2)
		[SNew(STextBlock).AutoWrapText(true).Text(FText::FromString((Chinese() ? TEXT("计划    ") : TEXT("Plan    ")) + DisplayLabel(Record.Plan)))
			.ToolTipText(FText::FromString(Record.Plan))];
		AddLane(false);
		if (!Record.Service.IsEmpty())
		{
			AddLane(true);
			if (Record.Created >= 0 && Record.Cached >= 0)
			{
				FString Detail = Chinese() ? FString::Printf(TEXT("PCM    新建 %d    复用 %d"), Record.Created, Record.Cached) :
					FString::Printf(TEXT("PCM    %d created    %d reused"), Record.Created, Record.Cached);
				if (Record.Actions >= 0) Detail += Chinese() ? FString::Printf(TEXT("    ·    构建了 %d 项"), Record.Actions) :
					FString::Printf(TEXT("    ·    %d actions built"), Record.Actions);
				Rows->AddSlot().AutoHeight().Padding(0,8)[SNew(STextBlock).AutoWrapText(true).Text(FText::FromString(Detail))];
			}
		}
	}

	void AddLane(bool bService)
	{
		const auto& Lane = bService ? Record.Service : Record.Editor;
		if (!Lane.Num()) return;
		auto Total = [this, bService]()
		{
			if (!bService) return Record.Elapsed();
			return Record.ServiceMs >= 0 ? Record.ServiceMs : (Record.Service.IsEmpty() ? 0. : Record.Service.Last().Ms);
		};
		Rows->AddSlot().AutoHeight().Padding(0,10,0,5)
		[SNew(STextBlock).AutoWrapText(true).Font(FAppStyle::GetFontStyle("BoldFont"))
			.Text(bService ? (Chinese() ? INVTEXT("构建服务   ·   单独计时，已包含在编辑器耗时内") :
				LOCTEXT("Service", "Build service   ·   separate clock, inside editor time")) :
				(Chinese() ? INVTEXT("编辑器") : LOCTEXT("Editor", "Editor")))];
		for (int32 Index = 0; Index < Lane.Num(); ++Index)
		{
			const auto& Marker = Lane[Index];
			const double Start = Marker.Ms;
			const double End = Lane.IsValidIndex(Index+1) ? Lane[Index+1].Ms : (bService ? Record.ServiceMs : Record.EndMs);
			const auto Color = Marker.Label == TEXT("pcm") ? FLinearColor(.95f,.48f,.08f) :
				(End < 0 && Record.IsRunning() ? FLinearColor(.09f,.78f,.54f) : FLinearColor(.10f,.43f,.88f));
			const FString Summary = Marker.LinkSummary();
			FString Tooltip = Marker.Label + TEXT("    +") + Duration(Start);
			if (!Summary.IsEmpty()) Tooltip += TEXT("\n") + Summary;
			const auto Tip = FText::FromString(Tooltip);
			Rows->AddSlot().AutoHeight().Padding(0,3)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(.37f).VAlign(VAlign_Center)
				[SNew(STextBlock).Text(FText::FromString(DisplayLabel(Marker.Label))).ToolTipText(Tip).OverflowPolicy(ETextOverflowPolicy::Ellipsis)]
				+ SHorizontalBox::Slot().FillWidth(.63f).VAlign(VAlign_Center).Padding(6,0)
				[SNew(SStageBar).Start(Start).End(End).Total_Lambda(Total).Color(Color).ToolTipText(Tip)]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
				[SNew(SBox).WidthOverride(88)[SNew(STextBlock).Justification(ETextJustify::Right)
					.Text_Lambda([this, Start, End, bService]()
					{
						if (End >= 0) return FText::FromString(Duration(End - Start));
						if (!Record.IsRunning()) return LOCTEXT("Unknown", "—");
						return bService ? (Chinese() ? INVTEXT("进行中") : LOCTEXT("Pending", "running")) : FText::FromString(Duration(Record.Elapsed() - Start));
					})]]
			];
			if (!Summary.IsEmpty())
			{
				Rows->AddSlot().AutoHeight().Padding(12, 0, 0, 4)
				[SNew(STextBlock).AutoWrapText(true).Text(FText::FromString(Summary)).ToolTipText(Tip)];
			}
		}
	}
};

TSharedRef<SWidget> ForAsset(UClingScriptBlueprint* Asset)
{
	return SNew(SCompileTimeline).Asset(Asset);
}

void Open()
{
	FGlobalTabmanager::Get()->TryInvokeTab(TabId);
}

void Startup()
{
	StopIndex.store(false);
	FGlobalTabmanager::Get()->RegisterNomadTabSpawner(TabId, FOnSpawnTab::CreateLambda([](const FSpawnTabArgs&)
	{
		return SNew(SDockTab).TabRole(ETabRole::NomadTab)[SNew(SCompileTimeline)];
	})).SetDisplayName(Title()).SetIcon(FSlateIcon(FAppStyle::GetAppStyleSetName(), "Profiler.Tab"));
}

void Shutdown()
{
	StopIndex.store(true);
	if (IndexScan.IsValid()) IndexScan.Consume();
	LatestScripts.Empty();
	IndexSnapshot.Reset();
	if (auto Tab = FGlobalTabmanager::Get()->FindExistingLiveTab(TabId)) Tab->RequestCloseTab();
	FGlobalTabmanager::Get()->UnregisterNomadTabSpawner(TabId);
}
}
#undef LOCTEXT_NAMESPACE
