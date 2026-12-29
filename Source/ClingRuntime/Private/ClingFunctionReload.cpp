#include "ClingFunctionReload.h"

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "ClingLog/ClingLog.h"
#include "Dom/JsonObject.h"
#include "Containers/Ticker.h"
#include "HAL/PlatformProcess.h"
#include "Misc/Paths.h"
#include "Misc/ScopeRWLock.h"
#include "Windows/WindowsHWrapper.h"
#include <atomic>
#if WITH_DEV_AUTOMATION_TESTS
#include "Async/Async.h"
#include "HAL/Event.h"
#include "Misc/AutomationTest.h"
#endif

namespace ClingFileScripts::Functions
{
// Win64 layout shared with ScriptReload/FunctionReload.cpp. Never store
// addresses in the receipt. Slots after this header are native body pointers.
struct FTable
{
	uint64 Format;
	uint64 Count;
	void* Domain;
	void* Enter;
	void* Leave;
	void* Resolve;

	void* Body(int32 Index) const { return reinterpret_cast<void* const*>(this + 1)[Index]; }
	bool Matches(int32 Expected) const
	{
		return Format == 0x5545434c464e3001ULL && Count == static_cast<uint64>(Expected);
	}
};
static_assert(sizeof(FTable) == 48 && offsetof(FTable, Resolve) == 40);

struct FRevision
{
	// Only a /NOENTRY, state-free image can ever be unloaded by Collect.
	void* CodeImage = nullptr;
	TArray<void*> Bodies;
};

struct FDomain;
struct FUnit
{
	FString Name;
	TArray<int32> Changes;
	int32 Count = 0;
	int32 Offset = 0;
	FDomain* Owner = nullptr;
	FTable* Original = nullptr;
};

struct FDomain
{
	FString Anchor;
	FRWLock Lock;
	TArray<FUnit> Units;
	TSharedPtr<FRevision, ESPMode::ThreadSafe> Current;
};

struct FTransaction
{
	FDomain* Active = nullptr;
	TUniquePtr<FDomain> Fresh = MakeUnique<FDomain>();
	TSharedPtr<FRevision, ESPMode::ThreadSafe> Next = MakeShared<FRevision, ESPMode::ThreadSafe>();
	int32 Changed = 0;
	FString ColdPatch;
	void* StagedPatch = nullptr;

	~FTransaction()
	{
		// A failed cold registration never hands ownership to a domain.
		if (StagedPatch) FPlatformProcess::FreeDllHandle(StagedPatch);
	}
};

// A native UE class, a vtable, a delegate or a destructor may continue to
// refer to a full image for the rest of the process. Those images and their
// gates are never put on the list of freeable code-only generations.
static FDomain* Canonical = nullptr;
static TArray<TUniquePtr<FDomain>> Owners;
static TArray<TSharedPtr<FRevision, ESPMode::ThreadSafe>> Retired;
static bool bAwaitingReaders = false;

struct FCall
{
	FDomain* Owner;
	TSharedPtr<FRevision, ESPMode::ThreadSafe> Revision;
	int32 Depth;
};

static auto& Calls()
{
	static thread_local TArray<FCall, TInlineAllocator<4>> Stack;
	return Stack;
}

static void* Enter(FUnit* Unit)
{
	auto& Stack = Calls();
	if (Stack.IsEmpty() || Stack.Last().Owner != Unit->Owner)
	{
		// A -> B -> A must also keep the first A revision. Do not hold
		// the reader lock across any native script, even a recursive call.
		auto* Parent = Stack.FindByPredicate([Unit](const FCall& Call) { return Call.Owner == Unit->Owner; });
		FCall Frame{Unit->Owner, Parent ? Parent->Revision : nullptr, 0};
		if (!Parent)
		{
			FReadScopeLock Read(Unit->Owner->Lock);
			Frame.Revision = Unit->Owner->Current;
		}
		Stack.Add(MoveTemp(Frame));
	}
	++Stack.Last().Depth;
	return Stack.Last().Revision->Bodies.GetData() + Unit->Offset;
}

static void* ResolveCall(FUnit* Unit, uint32 Index)
{
	return static_cast<void**>(Enter(Unit))[Index];
}

static void Leave(FUnit* Unit)
{
	auto& Stack = Calls();
	check(!Stack.IsEmpty() && Stack.Last().Owner == Unit->Owner && Stack.Last().Depth > 0);
	if (--Stack.Last().Depth == 0)
	{
		Stack.Pop(EAllowShrinking::No);
	}
}

static bool Hex(const FString& Value, int32 Length)
{
	if (Value.Len() != Length) return false;
	for (TCHAR Ch : Value)
	{
		if (!(Ch >= '0' && Ch <= '9') && !(Ch >= 'a' && Ch <= 'f')) return false;
	}
	return true;
}

bool ReadChangesPath(const FJsonObject& Result, const FString& Dll, FString& Out)
{
	const TSharedPtr<FJsonObject>* Links = nullptr;
	const TSharedPtr<FJsonObject>* Link = nullptr;
	return Result.TryGetObjectField(TEXT("links"), Links) && (*Links)->Values.Num() == 1 &&
		(*Links)->Values.CreateConstIterator().Value()->TryGetObject(Link) &&
		(*Link)->TryGetStringField(TEXT("changes"), Out) && !FPaths::IsRelative(Out) &&
		FPaths::IsSamePath(FPaths::GetPath(Out), FPaths::GetPath(Dll)) &&
		FPaths::GetCleanFilename(Out).StartsWith(TEXT("UEClingChanges-")) &&
		Out.EndsWith(TEXT(".dll")) && !FPaths::IsSamePath(Out, Dll) && FPaths::FileExists(Out);
}

bool FPlan::Read(const FJsonObject& Result, const FString& Dll, bool bCanUpdate, FString& Error)
{
	Image = Dll;
	if (!Result.HasField(TEXT("function_reload"))) return true;
	Error = TEXT("The script function manifest is incomplete or incompatible. The current code remains active.");
	const TSharedPtr<FJsonObject>* Manifest = nullptr;
	const TArray<TSharedPtr<FJsonValue>>* Entries = nullptr;
	int32 Version = 0;
	Pending = MakeShared<FTransaction>();
	FDomain& Info = *Pending->Fresh;
	if (!Result.TryGetObjectField(TEXT("function_reload"), Manifest) ||
		!(*Manifest)->TryGetNumberField(TEXT("version"), Version) || (Version != 1 && Version != 2) ||
		!(*Manifest)->TryGetStringField(TEXT("anchor"), Info.Anchor) || !Hex(Info.Anchor, 64) ||
		!(*Manifest)->TryGetArrayField(TEXT("units"), Entries) || Entries->IsEmpty() || Entries->Num() > 4096)
		return false;
	TSet<FString> Seen;
	int32 Slots = 0;
	for (const auto& V : *Entries)
	{
		const TSharedPtr<FJsonObject>* Row = nullptr;
		const TArray<TSharedPtr<FJsonValue>>* Edits = nullptr;
		FUnit Unit;
		if (!V || !V->TryGetObject(Row) || !(*Row)->TryGetStringField(TEXT("id"), Unit.Name) || !Hex(Unit.Name, 32) ||
			Seen.Contains(Unit.Name) || !(*Row)->TryGetNumberField(TEXT("count"), Unit.Count) ||
			Unit.Count < 1 || Unit.Count > 4096 || !(*Row)->TryGetArrayField(TEXT("edits"), Edits) ||
			Edits->Num() > Unit.Count || Slots + Unit.Count > 1024 * 1024) return false;
		for (const auto& Edit : *Edits)
		{
			int32 Index = 0;
			if (!Edit || !Edit->TryGetNumber(Index) || Index < 0 || Index >= Unit.Count ||
				(!Unit.Changes.IsEmpty() && Index <= Unit.Changes.Last())) return false;
			Unit.Changes.Add(Index);
		}
		Seen.Add(Unit.Name);
		Unit.Owner = &Info;
		Unit.Offset = Slots;
		Slots += Unit.Count;
		Pending->Changed += Unit.Changes.Num();
		Info.Units.Add(MoveTemp(Unit));
	}
	// A v1 full DLL includes any edits. A v2 full DLL is the unchanged
	// baseline. Its separate delta contains *all* edits relative to it.
	if (Version == 2 && !Pending->Changed) return false;
	if (bCanUpdate && Canonical && Canonical->Anchor == Info.Anchor)
	{
		if (Canonical->Units.Num() != Info.Units.Num()) return false;
		for (int32 I = 0; I < Info.Units.Num(); ++I)
		{
			if (Info.Units[I].Name != Canonical->Units[I].Name || Info.Units[I].Count != Canonical->Units[I].Count)
				return false;
		}
		bFunctionsOnly = true;
		Pending->Active = Canonical;
		Image.Reset();
		if (Pending->Changed && !ReadChangesPath(Result, Dll, Image)) return false;
	}
	else if (Version == 2 && !ReadChangesPath(Result, Dll, Pending->ColdPatch)) return false;
	Pending->Next->Bodies.Reserve(Slots);
	Error.Reset();
	return true;
}

// UE's Windows loader can return a borrowed GetModuleHandle result for
// an already loaded path. A cached revision may be published twice, or
// reselected while an older reader still holds it. Both revisions must
// own their own reference, even when Windows gives them the same handle.
// Loading and retirement of these private images are game-thread only.
static void* AcquireImage(const FString& Path)
{
	check(IsInGameThread());
	const FString FullPath = FPaths::ConvertRelativePathToFull(Path);
	HMODULE Existing = nullptr;
	if (::GetModuleHandleExW(0, *FullPath, &Existing)) return Existing;
	return FPlatformProcess::GetDllHandle(*FullPath);
}

bool FPlan::Load(void*& Handle) const
{
	Handle = Image.IsEmpty() ? nullptr : AcquireImage(Image);
	return Image.IsEmpty() || Handle != nullptr;
}

bool FPlan::Bind(void* Handle, FString& Error)
{
	if (!Pending) return true;
	Error = TEXT("The DLL does not provide the expected native function table. The current code remains active.");
	if (!Pending->ColdPatch.IsEmpty())
	{
		if (!Handle || Pending->StagedPatch) return false;
		Pending->StagedPatch = AcquireImage(Pending->ColdPatch);
		if (!Pending->StagedPatch) return false;
	}
	void* PatchImage = Pending->StagedPatch ? Pending->StagedPatch : Handle;
	for (int32 I = 0; I < Pending->Fresh->Units.Num(); ++I)
	{
		FUnit& Unit = Pending->Fresh->Units[I];
		if (bFunctionsOnly)
		{
			Unit.Original = Pending->Active->Units[I].Original;
		}
		else
		{
			Unit.Original = static_cast<FTable*>(FPlatformProcess::GetDllExport(
				Handle, *(TEXT("UEClingBase_") + Unit.Name)));
			if (!Unit.Original || !Unit.Original->Matches(Unit.Count) || !Unit.Original->Resolve ||
				Unit.Original->Domain || Unit.Original->Enter || Unit.Original->Leave) return false;
		}
		FTable* Patch = nullptr;
		if (!Unit.Changes.IsEmpty())
		{
			Patch = static_cast<FTable*>(FPlatformProcess::GetDllExport(PatchImage, *(TEXT("UEClingDelta_") + Unit.Name)));
			if (!Patch || !Patch->Matches(Unit.Count) || Patch->Domain || Patch->Enter || Patch->Leave ||
				(Patch->Resolve && Patch->Resolve != Unit.Original->Resolve)) return false;
			if (!Patch->Resolve) Patch->Resolve = Unit.Original->Resolve;
		}
		int32 At = 0;
		for (int32 Index = 0; Index < Unit.Count; ++Index)
		{
			void* Body = Patch ? Patch->Body(Index) : nullptr;
			const bool bEdited = At < Unit.Changes.Num() && Unit.Changes[At] == Index;
			if (!Unit.Original->Body(Index) || bEdited != (Body != nullptr)) return false;
			if (bEdited) ++At;
			Pending->Next->Bodies.Add(Body ? Body : Unit.Original->Body(Index));
		}
	}
	Pending->Next->CodeImage = bFunctionsOnly ? Handle : Pending->StagedPatch;
	// A full DLL can include a verified delta for cold restoration. Prepare
	// its private gates before calling its factory or constructing its CDOs.
	// Never install these on the active domain before Commit.
	if (!bFunctionsOnly)
	{
		auto& Domain = *Pending->Fresh;
		Domain.Current = MoveTemp(Pending->Next);
		for (auto& Unit : Domain.Units)
		{
			Unit.Original->Domain = &Unit;
			Unit.Original->Leave = reinterpret_cast<void*>(&Leave);
			std::atomic_ref<void*>(Unit.Original->Enter).store(reinterpret_cast<void*>(&ResolveCall), std::memory_order_release);
		}
	}
	Error.Reset();
	return true;
}

void FPlan::Commit(bool bCanonical)
{
	check(IsInGameThread());
	if (!Pending)
	{
		if (bCanonical) Canonical = nullptr;
		return;
	}
	FDomain* Domain = Pending->Active;
	if (Domain)
	{
		FWriteScopeLock Write(Domain->Lock);
		// A suspended call may also belong to the first full image. Keep its
		// revision observable until that call returns, even after publishing
		// a second revision. Only CodeImage handles are actually freeable.
		if (Domain->Current->CodeImage || !Domain->Current.IsUnique())
			Retired.Add(MoveTemp(Domain->Current));
		Domain->Current = MoveTemp(Pending->Next);
	}
	else
	{
		Domain = Pending->Fresh.Get();
		Owners.Add(MoveTemp(Pending->Fresh));
	}
	if (bCanonical) Canonical = Domain;
	UE_LOG(LogCling, Display, TEXT("file_script functions anchor=%s units=%d slots=%d changes=%d only=%d retired=%d"),
		*Domain->Anchor.Left(12), Domain->Units.Num(), Domain->Current->Bodies.Num(), Pending->Changed,
		bFunctionsOnly ? 1 : 0, Retired.Num());
	Pending->StagedPatch = nullptr; // Owned by Domain->Current until the last reader leaves.
	Pending.Reset();
	Collect();
	if (!Retired.IsEmpty() && !bAwaitingReaders)
	{
		bAwaitingReaders = true;
		FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([](float)
		{
			Collect();
			bAwaitingReaders = !Retired.IsEmpty();
			return bAwaitingReaders;
		}), 0.1f);
	}
}

bool HasReaders()
{
	// All table publications, reconciliation and retirement run on this
	// thread. Independent call stacks own thread-safe shared references.
	check(IsInGameThread());
	for (const auto& Owner : Owners)
	{
		if (!Owner->Current.IsUnique()) return true;
	}
	for (const auto& Revision : Retired)
	{
		if (!Revision.IsUnique()) return true;
	}
	return false;
}

void Collect()
{
	check(IsInGameThread());
	for (int32 I = Retired.Num() - 1; I >= 0; --I)
	{
		// Once detached there are no new readers. The final reference must
		// stay on the game thread, even if a background call just returned.
		if (Retired[I].IsUnique())
		{
			void* Image = Retired[I]->CodeImage;
			Retired.RemoveAtSwap(I, EAllowShrinking::No);
			if (!Image) continue;
			FPlatformProcess::FreeDllHandle(Image);
			UE_LOG(LogCling, Display, TEXT("file_script functions released code-only revision remaining=%d"), Retired.Num());
		}
	}
}

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingRevisionReadersTest,
	"UECling.ScriptReload.RevisionReaders",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingRevisionReadersTest::RunTest(const FString& Parameters)
{
	// Use a local domain to avoid changing real scripts or unloading a
	// fabricated image. The reader drives the same entry/leave callbacks.
	FDomain A, B;
	FUnit UnitA, UnitB;
	UnitA.Owner = &A;
	UnitB.Owner = &B;
	int32 Old = 1, New = 2;
	auto Version = [](int32* Value)
	{
		auto Result = MakeShared<FRevision, ESPMode::ThreadSafe>();
		Result->Bodies.Add(Value);
		return Result;
	};
	A.Current = Version(&Old);
	B.Current = Version(&New);
	FEventRef Reading;
	FEventRef Continue;
	auto Worker = Async(EAsyncExecution::Thread, [&]()
	{
		const bool bFirst = ResolveCall(&UnitA, 0) == &Old;
		Reading->Trigger();
		const bool bSignalled = Continue->Wait(5000);
		const bool bOther = ResolveCall(&UnitB, 0) == &New;
		const bool bNested = ResolveCall(&UnitA, 0) == &Old;
		Leave(&UnitA);
		Leave(&UnitB);
		Leave(&UnitA);
		return bFirst && bSignalled && bOther && bNested && Calls().IsEmpty();
	});
	TestTrue(TEXT("old caller entered"), Reading->Wait(5000));
	TSharedPtr<FRevision, ESPMode::ThreadSafe> Previous;
	{
		FWriteScopeLock Write(A.Lock);
		Previous = MoveTemp(A.Current);
		A.Current = Version(&New);
	}
	TestFalse(TEXT("revision retained while code runs"), Previous.IsUnique());
	TestTrue(TEXT("new independent call sees new revision"), ResolveCall(&UnitA, 0) == &New);
	Leave(&UnitA);
	Continue->Trigger();
	TestTrue(TEXT("reentrant A through B stays on original revision"), Worker.Get());
	TestTrue(TEXT("detached image reclaimable after last caller"), Previous.IsUnique());
	return true;
}
#endif
}
#endif
