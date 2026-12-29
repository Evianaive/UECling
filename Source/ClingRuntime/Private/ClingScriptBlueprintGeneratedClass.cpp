#include "ClingScriptBlueprintGeneratedClass.h"

#if WITH_EDITOR
#include "ClingScriptBlueprint.h"
#include "UObject/UnrealType.h"
#include "Misc/ScopeLock.h"

namespace
{
// Only existing fields of an imported type can be read through its older
// declaration. A trailing addition is harmless there. Building an instance
// or choosing a constructor for a new definition requires an exact match.
bool SameStorage(const FClingScriptClassLayout& Live, const FClingScriptClassLayout& Expected, bool bReadOnlyPrefix)
{
	if (&Live == &Expected) return true;
	if (Live.Type != Expected.Type || Live.ParentTail != Expected.ParentTail || Live.NativePath != Expected.NativePath ||
		Live.Alignment != Expected.Alignment || Live.BaseSize != Expected.BaseSize || Live.BaseAlignment != Expected.BaseAlignment ||
		Live.NativeSize != Expected.NativeSize || Live.NativeAlignment != Expected.NativeAlignment ||
		Live.Parent.IsValid() != Expected.Parent.IsValid() || Live.Virtuals.Num() != Expected.Virtuals.Num()) return false;
	for (int32 I = 0; I < Expected.Virtuals.Num(); ++I)
		if (!Live.Virtuals[I].Equals(Expected.Virtuals[I], ESearchCase::CaseSensitive)) return false;
	if (bReadOnlyPrefix)
	{
		if (Live.Size < Expected.Size || Live.Fields.Num() < Expected.Fields.Num()) return false;
	}
	else if (Live.Size != Expected.Size || Live.Fields.Num() != Expected.Fields.Num()) return false;
	for (int32 I = 0; I < Expected.Fields.Num(); ++I)
	{
		const auto& A = Live.Fields[I];
		const auto& B = Expected.Fields[I];
		if (!A.Name.IsEqual(B.Name, ENameCase::CaseSensitive) || A.Offset != B.Offset ||
			A.Size != B.Size || A.Alignment != B.Alignment ||
			A.bReflected != B.bReflected || A.ComponentClassPath != B.ComponentClassPath ||
			!A.Type.Equals(B.Type, ESearchCase::CaseSensitive) ||
			(!bReadOnlyPrefix && !A.Initializer.Equals(B.Initializer, ESearchCase::CaseSensitive))) return false;
	}
	return !Live.Parent || SameStorage(*Live.Parent, *Expected.Parent, bReadOnlyPrefix);
}
}

bool FClingScriptClassLayout::Matches(const FClingScriptClassLayout& Other) const
{
	return SameStorage(*this, Other, false);
}

bool FClingScriptClassLayout::CanReadAs(const FClingScriptClassLayout& Expected) const
{
	return SameStorage(*this, Expected, true);
}

bool FClingScriptClassLayout::CheckBase(const UClass* Base, FString& Error) const
{
	const UClass* Native = Base;
	while (Native && !Native->HasAnyClassFlags(CLASS_Native)) Native = Native->GetSuperClass();
	if (!Native || Native->GetPathName() != NativePath || Native->GetStructureSize() != NativeSize ||
		Native->GetMinAlignment() != NativeAlignment)
	{
		Error = FString::Printf(TEXT("Native base %s layout mismatch. UE %d/%d, C++ %d/%d (size/alignment)."),
			*NativePath, Native ? Native->GetStructureSize() : -1, Native ? Native->GetMinAlignment() : -1,
			NativeSize, NativeAlignment);
		return false;
	}
	if (Base != Native)
	{
		auto* Script = Cast<UClingScriptBlueprintGeneratedClass>(Base);
		if (!Script || !Parent || !Script->UsesLayout(*Parent))
		{
			Error = TEXT("Compile the Script Blueprint parent first. Its live C++ layout is unavailable or changed: ") + Base->GetPathName();
			return false;
		}
	}
	if (Base->GetStructureSize() != BaseSize + ParentTail || Base->GetMinAlignment() != BaseAlignment)
	{
		Error = FString::Printf(TEXT("%s has additional Blueprint storage or a different C++ layout. UE %d/%d, C++ %d/%d. ")
			TEXT("Keep components and Blueprint-only fields on the final child."), *Base->GetPathName(),
			Base->GetStructureSize(), Base->GetMinAlignment(), BaseSize + ParentTail, BaseAlignment);
		return false;
	}
	return true;
}

TSharedPtr<const FClingScriptClassLayout> UClingScriptBlueprint::CompilationLayout() const
{
	if (PendingLayout) return PendingLayout;
	const auto* Current = ActiveBinding();
	return Current ? Current->Layout : nullptr;
}

void UClingScriptBlueprintGeneratedClass::StageLayout(TSharedPtr<const FClingScriptClassLayout> InLayout)
{
	Layout = MoveTemp(InLayout);
	bLinkedCpp = false;
	ZeroFields.Reset();
}

bool UClingScriptBlueprintGeneratedClass::UsesLayout(const FClingScriptClassLayout& Expected) const
{
	if (!bLinkedCpp || !Layout || ClassConstructor != &ConstructInstance || !Layout->Matches(Expected)) return false;
	if (!Expected.Parent) return true;
	const auto* Base = Cast<UClingScriptBlueprintGeneratedClass>(GetSuperClass());
	return Base && Base->GetStructureSize() == Expected.BaseSize + Expected.ParentTail && Base->UsesLayout(*Expected.Parent);
}

void UClingScriptBlueprintGeneratedClass::ConstructInstance(const FObjectInitializer& Init)
{
	// A normal Blueprint may derive from the script. Find the nearest compiled
	// C++ subobject. UE initializes any additional Blueprint-owned tail itself.
	for (const UClass* Owner = Init.GetObj()->GetClass(); Owner; Owner = Owner->GetSuperClass())
	{
		if (const auto* Script = Cast<UClingScriptBlueprintGeneratedClass>(Owner);
			Script && Script->bLinkedCpp && Script->Layout)
		{
			Script->Layout->Construct(Init, Script->ZeroFields.GetData());
			return;
		}
		if (Owner->ClassConstructor && Owner->ClassConstructor != &ConstructInstance)
		{
			Owner->ClassConstructor(Init);
			return;
		}
	}
	checkNoEntry();
}

#endif

void UClingScriptBlueprintGeneratedClass::Serialize(FArchive& Ar)
{
#if WITH_EDITOR
	// The reinstancer duplicates the class *before* changing the class of
	// existing instances. Its Link must see the exact old offsets (including
	// Blueprint-only tails), even while the asset already has a candidate.
	// Only a process-local opaque key is copied. Never save an address or
	// accept a layout from a package, and never look up a class by short name.
	if (Ar.HasAnyPortFlags(PPF_Duplicate) && (Ar.IsSaving() || Ar.IsLoading()))
	{
		static FCriticalSection Guard;
		static TMap<FGuid, TWeakPtr<const FClingScriptClassLayout>> InFlight;
		FGuid Key;
		if (Ar.IsSaving() && Layout && bLinkedCpp)
		{
			Key = Layout->Generation;
			FScopeLock Lock(&Guard);
			if (InFlight.Num() >= 128)
				for (auto It = InFlight.CreateIterator(); It; ++It)
					if (!It.Value().IsValid()) It.RemoveCurrent();
			InFlight.Add(Key, Layout);
		}
		Ar << Key;
		if (Ar.IsLoading())
		{
			FScopeLock Lock(&Guard);
			StageLayout(InFlight.FindRef(Key).Pin());
		}
	}
#endif
	Super::Serialize(Ar);
}

#if WITH_EDITOR
void UClingScriptBlueprintGeneratedClass::Bind()
{
	Super::Bind();
	if (bLinkedCpp) ClassConstructor = &ConstructInstance;
}

void UClingScriptBlueprintGeneratedClass::Link(FArchive& Ar, bool bRelinkExistingProperties)
{
	Super::Link(Ar, bRelinkExistingProperties);
	bLinkedCpp = false;
	if (!Layout || !GetSuperClass()) return;
	FString Reason;
	if (!Layout->CheckBase(GetSuperClass(), Reason)) return;

	// Validate all existing K2 properties before changing any offsets. During
	// incremental graph construction not every new property need exist yet.
	const auto& L = *Layout;
	TArray<uint8> Mask;
	if (L.Parent)
	{
		const auto* Parent = Cast<UClingScriptBlueprintGeneratedClass>(GetSuperClass());
		if (!Parent || Parent->ZeroFields.Num() != L.InheritedCount) return;
		Mask = Parent->ZeroFields;
	}
	Mask.AddZeroed(L.Fields.Num());
	for (int32 I = 0; I < L.Fields.Num(); ++I)
	{
		const auto& Field = L.Fields[I];
		if (!Field.bReflected) continue;
		auto* P = FindFProperty<FProperty>(this, Field.Name, EFieldIterationFlags::None);
		if (!P || P->GetOwnerStruct() != this || P->ArrayDim != 1 || P->GetSize() != Field.Size ||
			P->GetMinAlignment() != Field.Alignment || !IsAligned(Field.Offset, Field.Alignment))
			return;
		// Two different component types have the same pointer layout. A K2-only
		// edit must not let an old thunk dereference the replacement as its old type.
		if (!Field.ComponentClassPath.IsEmpty())
		{
			const auto* Object = CastField<FObjectProperty>(P);
			if (!Object || !Object->PropertyClass || Object->PropertyClass->GetPathName() != Field.ComponentClassPath) return;
		}
		Mask[L.InheritedCount + I] = P->HasAnyPropertyFlags(CPF_ZeroConstructor);
	}
	int32 End = L.Size;
	int32 Alignment = L.Alignment;
	for (FProperty* P : TFieldRange<FProperty>(this, EFieldIteratorFlags::ExcludeSuper))
	{
		const auto* Field = L.Fields.FindByPredicate([&](const auto& F) { return F.bReflected && F.Name == P->GetFName(); });
		// Unmapped Kismet slots (e.g. event frames) must follow the complete
		// native object, even when the native type has trailing padding.
		SetPropertiesSize(Field ? Field->Offset : End);
		const int32 After = P->Link(Ar);
		if (!Field) End = After;
		Alignment = FMath::Max(Alignment, P->GetMinAlignment());
	}
	SetPropertiesSize(End);
	MinAlignment = static_cast<int16>(Alignment);
	ZeroFields = MoveTemp(Mask);
	bLinkedCpp = true;
	ClassConstructor = &ConstructInstance;
	AssembleReferenceTokenStream(true);
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingTraceLayout")))
	{
		FString Slots;
		for (FProperty* P : TFieldRange<FProperty>(this, EFieldIteratorFlags::ExcludeSuper))
			Slots += FString::Printf(TEXT(" %s@%d"), *P->GetName(), P->GetOffset_ForInternal());
		UE_LOG(LogTemp, Display, TEXT("SBP link %s generation=%s size=%d%s"), *GetName(), *L.Generation.ToString(),
			GetStructureSize(), *Slots);
	}
}
#endif
