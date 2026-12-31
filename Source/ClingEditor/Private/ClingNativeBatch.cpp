#include "ClingNativeBatch.h"
#include "ClingPropertyMigration.h"
#include "ClingScriptBlueprintDependencies.h"
#include "Engine/Engine.h"
#include "Engine/ObjectReferencer.h"
#include "Kismet2/ReloadUtilities.h"
#include "Misc/TVariant.h"
#include "Misc/EngineVersionComparison.h"
#if !UE_VERSION_OLDER_THAN(5, 9, 0)
#include "StructUtils/StructReinstancer.h"
#endif
#include "UObject/Class.h"
#include "UObject/Package.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "UObject/StrongObjectPtr.h"

namespace ClingNativeBatch
{
using namespace ClingFileScripts;

DEFINE_LOG_CATEGORY_STATIC(LogClingNativeBatch, Log, All);

// All native offsets here come from the two Clang ASTs. The old object
// is read before registration, never after the UE reinstancer runs.
// Copy only value types validated in ClingNativeMigration. Constructors,
// vtable slots, padding, and allocator ownership stay with each generation.
struct FValue
{
	TVariant<uint64, FString, FName, TArray<int32>, FVector, FVector2D, FRotator,
		FQuat, FTransform, FLinearColor, FColor, FGuid> Data;

	explicit FValue(const FNativeValue& Field, const UObject* Object)
	{
		const uint8* Value = reinterpret_cast<const uint8*>(Object) + Field.OldOffset;
		switch (Field.Kind)
		{
		case EValueKind::Scalar:
		{
			uint64 Scalar = 0;
			FMemory::Memcpy(&Scalar, Value, Field.Size);
			Data.Set<uint64>(Scalar);
			break;
		}
		case EValueKind::String: Data.Set<FString>(*reinterpret_cast<const FString*>(Value)); break;
		case EValueKind::Name: Data.Set<FName>(*reinterpret_cast<const FName*>(Value)); break;
		case EValueKind::IntArray: Data.Set<TArray<int32>>(*reinterpret_cast<const TArray<int32>*>(Value)); break;
		case EValueKind::Vector: Data.Set<FVector>(*reinterpret_cast<const FVector*>(Value)); break;
		case EValueKind::Vector2D: Data.Set<FVector2D>(*reinterpret_cast<const FVector2D*>(Value)); break;
		case EValueKind::Rotator: Data.Set<FRotator>(*reinterpret_cast<const FRotator*>(Value)); break;
		case EValueKind::Quat: Data.Set<FQuat>(*reinterpret_cast<const FQuat*>(Value)); break;
		case EValueKind::Transform: Data.Set<FTransform>(*reinterpret_cast<const FTransform*>(Value)); break;
		case EValueKind::LinearColor: Data.Set<FLinearColor>(*reinterpret_cast<const FLinearColor*>(Value)); break;
		case EValueKind::Color: Data.Set<FColor>(*reinterpret_cast<const FColor*>(Value)); break;
		case EValueKind::Guid: Data.Set<FGuid>(*reinterpret_cast<const FGuid*>(Value)); break;
		}
	}

	void Write(const FNativeValue& Field, UObject* Object) const
	{
		uint8* Value = reinterpret_cast<uint8*>(Object) + Field.NewOffset;
		switch (Field.Kind)
		{
		case EValueKind::Scalar: FMemory::Memcpy(Value, &Data.Get<uint64>(), Field.Size); break;
		case EValueKind::String: *reinterpret_cast<FString*>(Value) = Data.Get<FString>(); break;
		case EValueKind::Name: *reinterpret_cast<FName*>(Value) = Data.Get<FName>(); break;
		case EValueKind::IntArray: *reinterpret_cast<TArray<int32>*>(Value) = Data.Get<TArray<int32>>(); break;
		case EValueKind::Vector: *reinterpret_cast<FVector*>(Value) = Data.Get<FVector>(); break;
		case EValueKind::Vector2D: *reinterpret_cast<FVector2D*>(Value) = Data.Get<FVector2D>(); break;
		case EValueKind::Rotator: *reinterpret_cast<FRotator*>(Value) = Data.Get<FRotator>(); break;
		case EValueKind::Quat: *reinterpret_cast<FQuat*>(Value) = Data.Get<FQuat>(); break;
		case EValueKind::Transform: *reinterpret_cast<FTransform*>(Value) = Data.Get<FTransform>(); break;
		case EValueKind::LinearColor: *reinterpret_cast<FLinearColor*>(Value) = Data.Get<FLinearColor>(); break;
		case EValueKind::Color: *reinterpret_cast<FColor*>(Value) = Data.Get<FColor>(); break;
		case EValueKind::Guid: *reinterpret_cast<FGuid*>(Value) = Data.Get<FGuid>(); break;
		}
	}
};

struct FSnapshot
{
	int32 ClassIndex = 0;
	TArray<FValue> Values;
};

// UE 5.9 exports this editor-only API but marks it internal. Isolate it
// here. Native script structs get a new UScriptStruct, unlike a modified
// UUserDefinedStruct. Keep the original type and ops until deserialization.
#if !UE_VERSION_OLDER_THAN(5, 9, 0)
PRAGMA_DISABLE_DEPRECATION_WARNINGS
class FTrackedStructs final
{
public:
	bool Capture(const TArray<FNativeStructEdit>& Structs)
	{
		using namespace UE::StructUtils;
		if (Structs.IsEmpty()) return true;
		if (FStructReinstancer::GetInstance()) return false;
		Scope = MakeUnique<FStructReinstancerScope>();
		auto* Reinstancer = FStructReinstancer::GetInstance();
		for (const auto& Struct : Structs)
		{
			Previous.Emplace(Struct.Previous);
			Reinstancer->AddStruct(Struct.Previous, Struct.Previous);
		}
		Reinstancer->CollectObjects();
		return true;
	}

	void Restore(const TArray<UScriptStruct*>& Replacements)
	{
		if (!Scope) return;
		check(Previous.Num() == Replacements.Num());
		auto* Reinstancer = UE::StructUtils::FStructReinstancer::GetInstance();
		for (int32 I = 0; I < Previous.Num(); ++I)
			Reinstancer->SetCompiledStruct(Previous[I].Get(), Replacements[I]);
		Reinstancer->ReinstanceObjects();
		Scope.Reset();
	}

private:
	TArray<TStrongObjectPtr<UScriptStruct>> Previous;
	TUniquePtr<UE::StructUtils::FStructReinstancerScope> Scope;
};
PRAGMA_ENABLE_DEPRECATION_WARNINGS
#endif

EReinstanceResult Apply(const FNativeBatch& Batch, TFunctionRef<bool()> Install)
{
	check(IsInGameThread());
	TSet<const UClass*> Retired;
	TArray<TUniquePtr<FClingPropertyMigration>> Migrations;
	TStrongObjectPtr<UObjectReferencer> References;
	TArray<FSnapshot> Saved;
	for (int32 I = 0; I < Batch.Classes.Num(); ++I)
	{
		const auto& Edit = Batch.Classes[I];
		if (!IsValid(Edit.Previous) || Edit.Previous->IsChildOf(UEngine::StaticClass()) ||
			Edit.Previous->GetPathName() != Edit.Path) return EReinstanceResult::Failed;
		Retired.Add(Edit.Previous);
		Migrations.Add(MakeUnique<FClingPropertyMigration>(Edit.Previous));
		if (Edit.Values.IsEmpty()) continue;
		TArray<UObject*> Objects;
		GetObjectsOfClass(Edit.Previous, Objects, true, RF_ClassDefaultObject | RF_ArchetypeObject);
		for (UObject* Object : Objects)
		{
			if (!IsValid(Object) || Object->GetClass()->HasAnyClassFlags(CLASS_NewerVersionExists)) continue;
			if (!References)
			{
				UClass* Holder = FindObjectSafe<UClass>(nullptr, TEXT("/Script/Engine.ObjectReferencer"));
				if (!Holder) return EReinstanceResult::Failed;
				References.Reset(static_cast<UObjectReferencer*>(NewObject<UObject>(GetTransientPackage(), Holder)));
			}
			// A reflected reference follows both UE's class replacement and
			// a subsequent recompile of a dependent Blueprint.
			References->ReferencedObjects.Add(Object);
			auto& Snapshot = Saved.AddDefaulted_GetRef();
			Snapshot.ClassIndex = I;
			for (const FNativeValue& Field : Edit.Values)
				Snapshot.Values.Emplace(Field, Object);
		}
	}
#if !UE_VERSION_OLDER_THAN(5, 9, 0)
	FTrackedStructs Tracked;
	if (!Tracked.Capture(Batch.Structs)) return EReinstanceResult::Failed;
#else
	if (!Batch.Structs.IsEmpty()) return EReinstanceResult::Failed;
#endif
	FClingScriptBlueprintDependencies Dependencies(Retired);
	TArray<UScriptStruct*> StructReplacements;
	TArray<UClass*> Replacements;
	{
		FReload Reload(EActiveReloadType::Reinstancing, TEXT("UECling"), *GLog);
		if (!Reload.GetEnableReinstancing(false) || !Install()) return EReinstanceResult::Failed;
		for (const auto& Edit : Batch.Structs)
		{
			auto* Next = FindObjectSafe<UScriptStruct>(nullptr, *Edit.Path);
			if (!Next || Next == Edit.Previous || !(Edit.Previous->StructFlags & STRUCT_NewerVersionExists) ||
				Next->GetStructureSize() != Edit.Size || Next->GetMinAlignment() != Edit.Alignment ||
				!Next->GetCppStructOps() || Next->GetCppStructOps()->GetSize() != Edit.Size)
			{
				UE_LOG(LogClingNativeBatch, Error, TEXT("Batch failed to verify script struct %s"), *Edit.Path);
				return EReinstanceResult::Failed;
			}
			StructReplacements.Add(Next);
		}
		for (const auto& Edit : Batch.Classes)
		{
			auto* Next = FindObjectSafe<UClass>(nullptr, *Edit.Path);
			if (!Next || Next == Edit.Previous || Reload.GetReinstancedClasses().FindRef(Edit.Previous) != Next ||
				Next->GetStructureSize() != Edit.Size || Next->GetMinAlignment() != Edit.Alignment)
			{
				UE_LOG(LogClingNativeBatch, Error, TEXT("Batch failed to verify script class %s"), *Edit.Path);
				return EReinstanceResult::Failed;
			}
			Replacements.Add(Next);
			FClingPropertyMigration::RebindPackageTypes(Edit.Previous, Next);
		}
#if !UE_VERSION_OLDER_THAN(5, 9, 0)
		Tracked.Restore(StructReplacements);
#endif
		Reload.Finalize(false);
	}
	const bool bBlueprintsReady = Dependencies.Recompile();
	for (int32 I = 0; I < Migrations.Num(); ++I)
		Migrations[I]->Apply(Replacements[I]);
	if (!Saved.IsEmpty() && (!References || References->ReferencedObjects.Num() != Saved.Num()))
	{
		UE_LOG(LogClingNativeBatch, Error, TEXT("Script instance reference count changed during reinstancing."));
		return EReinstanceResult::Failed;
	}
	int32 Restored = 0;
	for (int32 I = 0; I < Saved.Num(); ++I)
	{
		const FSnapshot& Snapshot = Saved[I];
		UObject* Next = References->ReferencedObjects[I];
		if (!IsValid(Next) || !Next->IsA(Replacements[Snapshot.ClassIndex]))
		{
			UE_LOG(LogClingNativeBatch, Error, TEXT("No compatible replacement for script instance %d"), I);
			return EReinstanceResult::Failed;
		}
		for (int32 N = 0; N < Snapshot.Values.Num(); ++N)
		{
			Snapshot.Values[N].Write(Batch.Classes[Snapshot.ClassIndex].Values[N], Next);
			++Restored;
		}
	}
	UE_LOG(LogClingNativeBatch, Display, TEXT("file_script native_batch classes=%d structs=%d instances=%d restored=%d"),
		Batch.Classes.Num(), Batch.Structs.Num(), Saved.Num(), Restored);
	return bBlueprintsReady ? EReinstanceResult::Installed : EReinstanceResult::BlueprintErrors;
}
}
