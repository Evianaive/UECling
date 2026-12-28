#include "ClingCompileTimeline.h"
#include "ClingCompileTrace.h"
#include "Dom/JsonObject.h"
#include "Framework/Docking/TabManager.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Rendering/DrawElements.h"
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

#define LOCTEXT_NAMESPACE "UEClingCompileTimeline"

namespace ClingCompileTimeline
{
static const FName TabId(TEXT("UEClingCompileTimeline"));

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
		double Ms;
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

static FString ShortName(const FString& Key)
{
	FString Ticks, Id;
	if (!Key.Split(TEXT("_"), &Ticks, &Id)) return Key;
	const auto Stamp = FDateTime(FCString::Atoi64(*Ticks));
	return Stamp.ToString(TEXT("%m-%d %H:%M:%S")) + TEXT(" UTC   ·   ") + Id.Left(8);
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
	SLATE_END_ARGS()

	void Construct(const FArguments&)
	{
		ChildSlot
		[
			SNew(SBorder).Padding(10).BorderImage(FAppStyle::GetBrush("ToolPanel.GroupBorder"))
			[
				SNew(SVerticalBox)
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
								Title += TEXT("   ·   ") + Entry.Kind + TEXT("   ·   ") + Entry.State;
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
								return History.Selected.IsEmpty() ? LOCTEXT("History", "Compile history") : FText::FromString(ShortName(History.Selected));
							})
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
						[SNew(STextBlock).Text(LOCTEXT("Follow", "Follow latest"))]
					]
					+ SHorizontalBox::Slot().AutoWidth()
					[
						SNew(SButton).ButtonStyle(FAppStyle::Get(), "SimpleButton").Text(LOCTEXT("Folder", "Folder"))
						.ToolTipText(LOCTEXT("OpenFolder", "Open this build's timeline directory"))
						.IsEnabled_Lambda([this]() { return !History.Selected.IsEmpty(); })
						.OnClicked_Lambda([this]()
						{
							FPlatformProcess::ExploreFolder(*(FClingCompileTrace::Root() / History.Selected));
							return FReply::Handled();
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
		Refresh();
		RegisterActiveTimer(.2f, FWidgetActiveTimerDelegate::CreateSP(this, &SCompileTimeline::Poll));
	}

private:
	FHistory History;
	TArray<FKey> Keys;
	TSharedPtr<SComboBox<FKey>> Picker;
	TSharedPtr<SVerticalBox> Rows;
	FRecord Record;
	uint64 Revision = 0, Catalog = 0;

	EActiveTimerReturnType Poll(double, float)
	{
		if (Catalog != FClingCompileTrace::CatalogRevision()) Refresh();
		else if (Revision != FClingCompileTrace::Revision())
		{
			Revision = FClingCompileTrace::Revision();
			if (Record.IsRunning() || Record.Id.IsEmpty()) Load();
		}
		if (Record.IsRunning()) Invalidate(EInvalidateWidgetReason::Paint);
		return EActiveTimerReturnType::Continue;
	}

	void Refresh()
	{
		Catalog = FClingCompileTrace::CatalogRevision();
		Revision = FClingCompileTrace::Revision();
		TArray<FString> Names;
		IFileManager::Get().FindFiles(Names, *(FClingCompileTrace::Root() / TEXT("*")), false, true);
		Names.RemoveAll([](const FString& Name)
		{
			FString Ticks, Id;
			FGuid Guid;
			int64 Value = 0;
			return !Name.Split(TEXT("_"), &Ticks, &Id) || !FGuid::ParseExact(Id, EGuidFormats::Digits, Guid) ||
				!LexTryParseString(Value, *Ticks) || Value < 0 || Value > FDateTime::MaxValue().GetTicks();
		});
		Names.Sort(TGreater<FString>());
		if (Names.Num() != Keys.Num() || (!Names.IsEmpty() && Names[0] != *Keys[0]))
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
		if (History.Selected.IsEmpty() || !Record.Read(FClingCompileTrace::Root() / History.Selected))
		{
			Record = {};
			Rows->AddSlot().AutoHeight()[SNew(STextBlock).AutoWrapText(true).Text(History.Selected.IsEmpty()
				? LOCTEXT("Empty", "Compile a script to start its timeline.")
				: LOCTEXT("Unavailable", "This compile record is unavailable."))];
			return;
		}
		Rows->AddSlot().AutoHeight().Padding(0,4)
		[SNew(STextBlock).Font(FAppStyle::GetFontStyle("BoldFont")).AutoWrapText(true)
			.Text(FText::FromString(Record.Kind + TEXT("   ·   ") + Record.Target))];
		Rows->AddSlot().AutoHeight().Padding(0,2)
		[SNew(STextBlock).AutoWrapText(true).Text(FText::FromString(TEXT("Plan    ") + Record.Plan))];
		Rows->AddSlot().AutoHeight().Padding(0,4)
		[SNew(STextBlock).Text_Lambda([this]()
		{
			return FText::FromString(Record.State + TEXT("    ") + Duration(Record.Elapsed()));
		}).ToolTipText(FText::FromString(Record.Id))];
		AddLane(false);
		if (!Record.Service.IsEmpty())
		{
			AddLane(true);
			if (Record.Created >= 0 && Record.Cached >= 0)
			{
				FString Detail = FString::Printf(TEXT("PCM    %d created    %d reused"), Record.Created, Record.Cached);
				if (Record.Actions >= 0) Detail += FString::Printf(TEXT("    ·    %d actions built"), Record.Actions);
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
			.Text(bService ? LOCTEXT("Service", "Build service   ·   separate clock, inside editor time") : LOCTEXT("Editor", "Editor"))];
		for (int32 Index = 0; Index < Lane.Num(); ++Index)
		{
			const auto& Marker = Lane[Index];
			const double Start = Marker.Ms;
			const double End = Lane.IsValidIndex(Index+1) ? Lane[Index+1].Ms : (bService ? Record.ServiceMs : Record.EndMs);
			const auto Color = Marker.Label == TEXT("pcm") ? FLinearColor(.95f,.48f,.08f) :
				(End < 0 && Record.IsRunning() ? FLinearColor(.09f,.78f,.54f) : FLinearColor(.10f,.43f,.88f));
			const auto Tip = FText::FromString(Marker.Label + TEXT("    +") + Duration(Start));
			Rows->AddSlot().AutoHeight().Padding(0,3)
			[
				SNew(SHorizontalBox)
				+ SHorizontalBox::Slot().FillWidth(.37f).VAlign(VAlign_Center)
				[SNew(STextBlock).Text(FText::FromString(Marker.Label)).ToolTipText(Tip).OverflowPolicy(ETextOverflowPolicy::Ellipsis)]
				+ SHorizontalBox::Slot().FillWidth(.63f).VAlign(VAlign_Center).Padding(6,0)
				[SNew(SStageBar).Start(Start).End(End).Total_Lambda(Total).Color(Color).ToolTipText(Tip)]
				+ SHorizontalBox::Slot().AutoWidth().VAlign(VAlign_Center)
				[SNew(SBox).WidthOverride(88)[SNew(STextBlock).Justification(ETextJustify::Right)
					.Text_Lambda([this, Start, End, bService]()
					{
						if (End >= 0) return FText::FromString(Duration(End - Start));
						if (!Record.IsRunning()) return LOCTEXT("Unknown", "—");
						return bService ? LOCTEXT("Pending", "running") : FText::FromString(Duration(Record.Elapsed() - Start));
					})]]
			];
		}
	}
};

void Open()
{
	FGlobalTabmanager::Get()->TryInvokeTab(TabId);
}

void Startup()
{
	FGlobalTabmanager::Get()->RegisterNomadTabSpawner(TabId, FOnSpawnTab::CreateLambda([](const FSpawnTabArgs&)
	{
		return SNew(SDockTab).TabRole(ETabRole::NomadTab)[SNew(SCompileTimeline)];
	})).SetDisplayName(LOCTEXT("Title", "Compile Timeline")).SetMenuType(ETabSpawnerMenuType::Hidden);
}

void Shutdown()
{
	if (auto Tab = FGlobalTabmanager::Get()->FindExistingLiveTab(TabId)) Tab->RequestCloseTab();
	FGlobalTabmanager::Get()->UnregisterNomadTabSpawner(TabId);
}
}
#undef LOCTEXT_NAMESPACE
