#include "ClingCompileTrace.h"
#include "Dom/JsonObject.h"
#include "HAL/FileManager.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonSerializer.h"
#include <atomic>

namespace ClingCompileTrace
{
static std::atomic<uint64> Changes{0};
static std::atomic<uint64> Starts{0};
static TSharedRef<FJsonObject> Event(const TCHAR* Type, double Ms)
{
	auto Row = MakeShared<FJsonObject>();
	Row->SetStringField(TEXT("event"), Type);
	Row->SetNumberField(TEXT("ms"), Ms);
	return Row;
}
}

FString FClingCompileTrace::Root()
{
	return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("UECling/CompileTimeline"));
}

FString FClingCompileTrace::Session()
{
	static const FString Instance = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	return Instance;
}

uint64 FClingCompileTrace::Revision()
{
	return ClingCompileTrace::Changes.load();
}

uint64 FClingCompileTrace::CatalogRevision()
{
	return ClingCompileTrace::Starts.load();
}

FClingCompileTrace::FClingCompileTrace(const FString& Kind, const FString& Target, const FString& Plan, FString InId)
	: Id(MoveTemp(InId)), Start(FPlatformTime::Seconds())
{
	FGuid Guid;
	if (!FGuid::ParseExact(Id, EGuidFormats::Digits, Guid)) Id = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	if (!GIsEditor) return;
	const auto Now = FDateTime::UtcNow();
	Directory = Root() / (LexToString(Now.GetTicks()) + TEXT("_") + Id);
	if (!IFileManager::Get().MakeDirectory(*Directory, true))
	{
		Directory.Reset();
		return;
	}
	auto Row = ClingCompileTrace::Event(TEXT("begin"), 0);
	Row->SetNumberField(TEXT("version"), 1);
	Row->SetStringField(TEXT("job"), Id);
	Row->SetStringField(TEXT("session"), Session());
	Row->SetStringField(TEXT("utc"), Now.ToIso8601());
	Row->SetNumberField(TEXT("clock"), Start);
	Row->SetStringField(TEXT("kind"), Kind);
	Row->SetStringField(TEXT("target"), Target);
	Row->SetStringField(TEXT("plan"), Plan);
	Append(Row);
	++ClingCompileTrace::Starts;
}

FClingCompileTrace::~FClingCompileTrace()
{
	if (!bFinished) Finish(TEXT("failed"));
}

void FClingCompileTrace::Append(const TSharedRef<FJsonObject>& Event)
{
	if (Directory.IsEmpty() || bFinished) return;
	FString Text;
	const auto Writer = TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&Text);
	if (!FJsonSerializer::Serialize(Event, Writer)) return;
	Text += TEXT("\n");
	// A reader may see the last line in flight. It retries on the next revision.
	// Nothing here may change compiler success, even if Saved is unwritable.
	if (FFileHelper::SaveStringToFile(Text, *(Directory / TEXT("events.jsonl")),
		FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM, &IFileManager::Get(),
		FILEWRITE_Append | FILEWRITE_AllowRead | FILEWRITE_Silent))
	{
		++ClingCompileTrace::Changes;
	}
}

void FClingCompileTrace::Step(const FString& Label)
{
	Step(Label, nullptr);
}

void FClingCompileTrace::Step(const FString& Label, const TSharedPtr<FJsonObject>& PreviousLink)
{
	if (Directory.IsEmpty() || bFinished) return;
	auto Row = ClingCompileTrace::Event(TEXT("step"), (FPlatformTime::Seconds() - Start) * 1000.);
	Row->SetStringField(TEXT("label"), Label);
	if (PreviousLink) Row->SetObjectField(TEXT("previous_link"), PreviousLink);
	Append(Row);
}

void FClingCompileTrace::ServiceStep(const FString& Label, double Ms)
{
	if (Directory.IsEmpty() || bFinished || !FMath::IsFinite(Ms) || Ms < 0) return;
	auto Row = ClingCompileTrace::Event(TEXT("service"), Ms);
	Row->SetStringField(TEXT("label"), Label);
	Append(Row);
}

void FClingCompileTrace::ServiceResult(const TSharedRef<FJsonObject>& Result)
{
	FString Job;
	double Ms = 0;
	if (!Result->TryGetStringField(TEXT("job"), Job) || Job != Id ||
		!Result->TryGetNumberField(TEXT("elapsed_ms"), Ms) || !FMath::IsFinite(Ms) || Ms < 0) return;
	auto Row = ClingCompileTrace::Event(TEXT("service_end"), Ms);
	const TSharedPtr<FJsonObject>* Cache;
	const TArray<TSharedPtr<FJsonValue>>* Items;
	// The service keeps a full sequence even if a stage file could not be
	// published or the editor did not poll quickly enough to drain the queue.
	if (Result->TryGetArrayField(TEXT("progress"), Items))
	{
		TArray<TSharedPtr<FJsonValue>> Markers;
		double Previous = 0;
		for (const auto& Item : *Items)
		{
			const TSharedPtr<FJsonObject>* Source;
			FString Label;
			double Offset;
			if (!Item || !Item->TryGetObject(Source) || !Source->IsValid() ||
				!(*Source)->TryGetStringField(TEXT("stage"), Label) || !(*Source)->TryGetNumberField(TEXT("ms"), Offset) ||
				!FMath::IsFinite(Offset) || Offset < Previous || Offset > Ms) continue;
			auto Marker = MakeShared<FJsonObject>();
			Marker->SetStringField(TEXT("label"), Label);
			Marker->SetNumberField(TEXT("ms"), Offset);
			Markers.Add(MakeShared<FJsonValueObject>(Marker));
			Previous = Offset;
		}
		if (!Markers.IsEmpty()) Row->SetArrayField(TEXT("markers"), MoveTemp(Markers));
	}
	if (Result->TryGetObjectField(TEXT("pcm_cache"), Cache))
	{
		for (const TCHAR* Key : {TEXT("created"), TEXT("cached")})
			if ((*Cache)->TryGetArrayField(Key, Items)) Row->SetNumberField(Key, Items->Num());
	}
	if (Result->TryGetArrayField(TEXT("built_actions"), Items)) Row->SetNumberField(TEXT("actions"), Items->Num());
	Append(Row);
}

void FClingCompileTrace::Finish(const FString& State)
{
	if (bFinished) return;
	if (!Directory.IsEmpty())
	{
		auto Row = ClingCompileTrace::Event(TEXT("end"), (FPlatformTime::Seconds() - Start) * 1000.);
		Row->SetStringField(TEXT("state"), State);
		Append(Row);
	}
	bFinished = true;
}
