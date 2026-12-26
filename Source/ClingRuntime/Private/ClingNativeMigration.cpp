#include "ClingNativeMigration.h"

ClingFileScripts::FReinstanceNativeBatch& ClingFileScripts::OnReinstanceNativeBatch()
{
	static FReinstanceNativeBatch Delegate;
	return Delegate;
}

#if WITH_EDITOR && PLATFORM_WINDOWS
#include "Dom/JsonObject.h"
#include "HAL/PlatformProcess.h"
#include "UObject/Class.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

namespace ClingFileScripts::Migration
{
struct FMember
{
	FString Name;
	FString Kind;
	FString Signature;
	int32 Offset = 0;
	int32 Size = 0;
	bool bReflected = false;

	bool IsChild() const { return Name.Contains(TEXT(".")); }
	bool HasValue() const { return Kind != TEXT("property") && Kind != TEXT("record") && Kind != TEXT("opaque"); }
	bool Describe(FNativeValue& Value) const
	{
		Value.Name = Name;
		Value.Size = Size;
		if (Kind == TEXT("FString"))
		{
			Value.Kind = EValueKind::String;
			return Size == sizeof(FString) && Offset % alignof(FString) == 0;
		}
		if (Kind == TEXT("FName"))
		{
			Value.Kind = EValueKind::Name;
			return Size == sizeof(FName) && Offset % alignof(FName) == 0;
		}
		if (Kind == TEXT("TArray<int32>"))
		{
			Value.Kind = EValueKind::IntArray;
			return Size == sizeof(TArray<int32>) && Offset % alignof(TArray<int32>) == 0;
		}
		if (Kind == TEXT("FVector"))
		{
			Value.Kind = EValueKind::Vector;
			return Size == sizeof(FVector) && Offset % alignof(FVector) == 0;
		}
		if (Kind == TEXT("FVector2D"))
		{
			Value.Kind = EValueKind::Vector2D;
			return Size == sizeof(FVector2D) && Offset % alignof(FVector2D) == 0;
		}
		if (Kind == TEXT("FRotator"))
		{
			Value.Kind = EValueKind::Rotator;
			return Size == sizeof(FRotator) && Offset % alignof(FRotator) == 0;
		}
		if (Kind == TEXT("FQuat"))
		{
			Value.Kind = EValueKind::Quat;
			return Size == sizeof(FQuat) && Offset % alignof(FQuat) == 0;
		}
		if (Kind == TEXT("FTransform"))
		{
			Value.Kind = EValueKind::Transform;
			return Size == sizeof(FTransform) && Offset % alignof(FTransform) == 0;
		}
		if (Kind == TEXT("FLinearColor"))
		{
			Value.Kind = EValueKind::LinearColor;
			return Size == sizeof(FLinearColor) && Offset % alignof(FLinearColor) == 0;
		}
		if (Kind == TEXT("FColor"))
		{
			Value.Kind = EValueKind::Color;
			return Size == sizeof(FColor) && Offset % alignof(FColor) == 0;
		}
		if (Kind == TEXT("FGuid"))
		{
			Value.Kind = EValueKind::Guid;
			return Size == sizeof(FGuid) && Offset % alignof(FGuid) == 0;
		}
		return (Kind == TEXT("signed") || Kind == TEXT("unsigned") || Kind == TEXT("real") || Kind == TEXT("bool")) &&
			(Size == 1 || Size == 2 || Size == 4 || Size == 8);
	}
};

struct FType
{
	bool bStruct = false;
	int32 Size = 0;
	int32 Alignment = 0;
	FString Layout;
	TMap<FString, FMember> Fields;
	TArray<FString> Uses;
};

struct FShapes
{
	FString Base;
	TMap<FString, FType> Types;

	bool Parse(const FJsonObject& Result, const FReflection& Definitions)
	{
		const TSharedPtr<FJsonObject>* Document = nullptr;
		const TSharedPtr<FJsonObject>* Entries = nullptr;
		int32 Version = 0;
		if (!Result.TryGetObjectField(TEXT("native_migration"), Document) ||
			!(*Document)->TryGetNumberField(TEXT("version"), Version) || Version != 1 ||
			!(*Document)->TryGetStringField(TEXT("base"), Base) || Base.Len() != 64 ||
			!(*Document)->TryGetObjectField(TEXT("types"), Entries) ||
			(*Entries)->Values.Num() != Definitions.Classes.Num() + Definitions.Structs.Num()) return false;
		for (const auto& Pair : (*Entries)->Values)
		{
			const TSharedPtr<FJsonObject>* Row = nullptr;
			const TArray<TSharedPtr<FJsonValue>>* Fields = nullptr;
			FType Type;
			if (!Pair.Value || !Pair.Value->TryGetObject(Row) ||
				!(*Row)->TryGetBoolField(TEXT("struct"), Type.bStruct) ||
				!(*Row)->TryGetNumberField(TEXT("size"), Type.Size) || Type.Size <= 0 || Type.Size > 16 * 1024 * 1024 ||
				!(*Row)->TryGetNumberField(TEXT("alignment"), Type.Alignment) || Type.Alignment <= 0 ||
				!(*Row)->TryGetStringField(TEXT("layout"), Type.Layout) || Type.Layout.Len() != 64 ||
				!(*Row)->TryGetStringArrayField(TEXT("uses"), Type.Uses) ||
				!(*Row)->TryGetArrayField(TEXT("fields"), Fields) || Fields->Num() > 2048) return false;
			const auto& Declared = Type.bStruct ? Definitions.Structs : Definitions.Classes;
			const FString Path(Pair.Key);
			if (!Declared.ContainsByPredicate([&](const FSourceClass& S) { return S.ClassPath == Path; })) return false;
			for (const auto& Input : *Fields)
			{
				const TSharedPtr<FJsonObject>* Field = nullptr;
				FMember Item;
				if (!Input || !Input->TryGetObject(Field) ||
					!(*Field)->TryGetStringField(TEXT("name"), Item.Name) || Item.Name.IsEmpty() ||
					Type.Fields.Contains(Item.Name) || !(*Field)->TryGetStringField(TEXT("kind"), Item.Kind) ||
					!(*Field)->TryGetStringField(TEXT("signature"), Item.Signature) || Item.Signature.Len() != 64 ||
					!(*Field)->TryGetNumberField(TEXT("size"), Item.Size) || Item.Size <= 0 || Item.Size > Type.Size ||
					!(*Field)->TryGetNumberField(TEXT("offset"), Item.Offset) || Item.Offset < 0 ||
					Item.Offset > Type.Size - Item.Size || !(*Field)->TryGetBoolField(TEXT("reflected"), Item.bReflected)) return false;
				FNativeValue Value;
				if ((Item.HasValue() && !Item.Describe(Value)) || (Item.Kind == TEXT("property") &&
					(!Item.bReflected || Item.IsChild() || Type.bStruct))) return false;
				Type.Fields.Add(Item.Name, Item);
			}
			Types.Add(Path, MoveTemp(Type));
		}
		return true;
	}
};

// UE's registration version belongs to the last structural registrar, not
// to a later body-only DLL whose Info merely points at the current class.
static FShapes Active;
static TMap<FString, const FClassRegistrationInfo*> ClassOwners;
static TMap<FString, const FStructRegistrationInfo*> StructOwners;

void Remember(const FJsonObject& Result, const FReflection& Definitions, void* Handle)
{
	Active = {};
	if (!Active.Parse(Result, Definitions)) Active = {};
	if (!Handle) return;
	using FClass = const FClassRegistrationInfo* (*)(const TCHAR*);
	using FStruct = const FStructRegistrationInfo* (*)(const TCHAR*);
	const auto GetClass = reinterpret_cast<FClass>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingPropertyOwnerForClass")));
	const auto GetStruct = reinterpret_cast<FStruct>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingStructOwner")));
	if (GetClass)
	{
		for (const auto& Def : Definitions.Classes)
		{
			const auto* Current = ClassOwners.FindRef(Def.ClassPath);
			const auto* Next = GetClass(*Def.ClassPath);
			if (Next && Next->OuterSingleton && Next->OuterSingleton->GetPathName() == Def.ClassPath &&
				(!Current || Current->OuterSingleton != Next->OuterSingleton))
				ClassOwners.Add(Def.ClassPath, Next);
		}
	}
	if (GetStruct)
	{
		for (const auto& Def : Definitions.Structs)
		{
			const auto* Current = StructOwners.FindRef(Def.ClassPath);
			FString Package, Name;
			if (!Def.ClassPath.Split(TEXT("."), &Package, &Name)) continue;
			const auto* Next = GetStruct(*Name);
			if (Next && Next->OuterSingleton && Next->OuterSingleton->GetPathName() == Def.ClassPath &&
				(!Current || Current->OuterSingleton != Next->OuterSingleton))
				StructOwners.Add(Def.ClassPath, Next);
		}
	}
}

bool FPlan::Contains(const FString& Path) const
{
	return Batch.Classes.ContainsByPredicate([&](const auto& C) { return C.Path == Path; }) ||
		Batch.Structs.ContainsByPredicate([&](const auto& S) { return S.Path == Path; });
}

static bool Matches(UStruct* Previous, const FType& Old)
{
	if (!Previous || Previous->GetStructureSize() != Old.Size || Previous->GetMinAlignment() != Old.Alignment) return false;
	for (const auto& Pair : Old.Fields)
	{
		const FMember& Item = Pair.Value;
		if (Item.IsChild()) continue;
		const FProperty* P = Previous->FindPropertyByName(FName(*Item.Name));
		if (Item.bReflected != (P != nullptr)) return false;
		if (P && (P->GetOwnerStruct() != Previous || P->GetOffset_ForInternal() != Item.Offset || P->GetSize() != Item.Size))
			return false;
	}
	return true;
}

bool FPlan::Prepare(const FJsonObject& Result, const FReflection& Definitions)
{
	FShapes Next;
	auto Reject = [this](FString Why)
	{
		Rejection = MoveTemp(Why);
		return false;
	};
	if (Active.Base.IsEmpty()) return Reject(TEXT("The installed generation has no complete native migration description."));
	if (!Next.Parse(Result, Definitions)) return Reject(TEXT("Clang and UHT did not establish a complete candidate migration description."));
	if (Active.Types.Num() != Next.Types.Num()) return Reject(TEXT("The set of registered native types changed."));
	if (Active.Base != Next.Base)
		return Reject(TEXT("The declarations outside the fields, method signatures, base classes or compilation inputs changed."));
	TSet<FString> Changed;
	for (const auto& Pair : Next.Types)
	{
		const FType* Old = Active.Types.Find(Pair.Key);
		const FType& Type = Pair.Value;
		if (!Old || Type.bStruct != Old->bStruct || Type.Uses != Old->Uses)
			return Reject(FString::Printf(TEXT("The type or its by-value dependencies changed for %s."), *Pair.Key));
		for (const auto& Member : Old->Fields)
		{
			const FMember* Field = Type.Fields.Find(Member.Key);
			if (!Field) return Reject(FString::Printf(TEXT("Field %s.%s was removed or renamed."), *Pair.Key, *Member.Key));
			if (Field->Signature != Member.Value.Signature || Field->Kind != Member.Value.Kind ||
				Field->bReflected != Member.Value.bReflected ||
				(Field->Kind != TEXT("record") && Field->Size != Member.Value.Size))
				return Reject(FString::Printf(TEXT("Declaration or storage changed for %s.%s (old offset %d, new offset %d)."),
					*Pair.Key, *Member.Key, Member.Value.Offset, Field->Offset));
			// Equal sizeof does not imply equal member offsets. A pure
			// reordering still requires a new object and the old destructor.
			// The snapshot is keyed by full member path, never by ordinal.
			if (Member.Value.Offset != Field->Offset) Changed.Add(Pair.Key);
		}
		if (Type.Fields.Num() != Old->Fields.Num()) Changed.Add(Pair.Key);
	}
	if (Changed.IsEmpty()) return Reject(TEXT("There is no verified field addition or relocation for this change."));
	// E.g. a new field can reuse padding in a by-value struct without
	// changing sizeof the enclosing class. Close the set before registration.
	for (bool bAgain = true; bAgain;)
	{
		bAgain = false;
		for (const auto& Pair : Next.Types)
		{
			if (!Changed.Contains(Pair.Key) &&
				Pair.Value.Uses.ContainsByPredicate([&](const FString& Use) { return Changed.Contains(Use); }))
			{
				Changed.Add(Pair.Key);
				bAgain = true;
			}
		}
	}
	for (const auto& Pair : Next.Types)
	{
		const FType& Old = Active.Types.FindChecked(Pair.Key);
		const FType& Type = Pair.Value;
		if (!Changed.Contains(Pair.Key))
		{
			if (Old.Layout != Type.Layout)
				return Reject(FString::Printf(TEXT("The layout of %s changed outside the planned replacements."), *Pair.Key));
			continue;
		}
		for (const auto& Member : Type.Fields)
		{
			if (Member.Value.Kind == TEXT("opaque"))
				return Reject(FString::Printf(TEXT("No automatic migration for the native field %s.%s. Its owner must handle its lifetime."),
					*Pair.Key, *Member.Key));
		}
		if (Type.bStruct)
		{
			const FStructRegistrationInfo* Owner = StructOwners.FindRef(Pair.Key);
			UScriptStruct* Struct = FindObjectSafe<UScriptStruct>(nullptr, *Pair.Key);
			if (!Owner || !Struct || Owner->OuterSingleton != Struct || !Matches(Struct, Old) ||
				!(Struct->StructFlags & STRUCT_Native) || (Struct->StructFlags & STRUCT_NewerVersionExists) ||
				Struct->HasMetaData(TEXT("UEClingSchemaOnly"))) return false;
			OldStructs.Add(Owner);
			Batch.Structs.Add({Pair.Key, Struct, Type.Size, Type.Alignment});
			continue;
		}
		const FClassRegistrationInfo* Owner = ClassOwners.FindRef(Pair.Key);
		UClass* Class = FindObjectSafe<UClass>(nullptr, *Pair.Key);
		if (!Owner || !Class || Owner->OuterSingleton != Class || !Matches(Class, Old) ||
			!Class->HasAllClassFlags(CLASS_Native | CLASS_Constructed) ||
			Class->HasAnyClassFlags(CLASS_NewerVersionExists | CLASS_CompiledFromBlueprint)) return false;
		FNativeClassEdit Edit;
		Edit.Path = Pair.Key;
		Edit.Previous = Class;
		Edit.Size = Type.Size;
		Edit.Alignment = Type.Alignment;
		for (const auto& Member : Type.Fields)
		{
			const FMember& New = Member.Value;
			const FMember* Before = Old.Fields.Find(Member.Key);
			if (!Before)
			{
				if (New.bReflected && !New.IsChild()) Edit.AddedProperties.Add(FName(*New.Name));
				continue;
			}
			if (!New.HasValue()) continue;
			FNativeValue Value;
			if (!New.Describe(Value) || New.Offset < int32(sizeof(UObject)) || Before->Offset < int32(sizeof(UObject)))
				return false;
			Value.OldOffset = Before->Offset;
			Value.NewOffset = New.Offset;
			Edit.Values.Add(MoveTemp(Value));
		}
		Batch.Classes.Add(MoveTemp(Edit));
		OldClasses.Add(Owner);
	}
	return !Batch.Classes.IsEmpty() || !Batch.Structs.IsEmpty();
}

bool FPlan::CanMigrate(FString& Reason) const
{
	for (const auto& Entry : Batch.Classes)
	{
		TArray<UClass*> Children;
		GetDerivedClasses(Entry.Previous, Children);
		for (const UClass* Class : Children)
		{
			if (Class->HasAnyClassFlags(CLASS_Native) && !Class->HasAnyClassFlags(CLASS_NewerVersionExists))
			{
				Reason = FString::Printf(TEXT("The native base of %s also needs a verified inheritance migration."), *Class->GetPathName());
				return false;
			}
		}
		const TArray<FName> Empty;
		if (!OnCheckScriptPropertyUsers().IsBound() ||
			!OnCheckScriptPropertyUsers().Execute(Entry.Previous, Entry.AddedProperties, Empty, Reason)) return false;
	}
	if (Batch.Structs.IsEmpty()) return true;
	// External type owners, container elements, function parameters and
	// native derived structs cannot be repaired by updating a field pointer.
	for (TObjectIterator<UStruct> It; It; ++It)
	{
		UStruct* Owner = *It;
		if (UClass* Class = Cast<UClass>(Owner); Class && Class->HasAnyClassFlags(CLASS_NewerVersionExists)) continue;
		if (UScriptStruct* Struct = Cast<UScriptStruct>(Owner); Struct && (Struct->StructFlags & STRUCT_NewerVersionExists)) continue;
		for (const auto& Replaced : Batch.Structs)
		{
			if (Owner->GetSuperStruct() == Replaced.Previous)
			{
				Reason = FString::Printf(TEXT("The edited struct has a derived type %s."), *Owner->GetPathName());
				return false;
			}
			for (TFieldIterator<FProperty> Field(Owner, EFieldIterationFlags::None); Field; ++Field)
			{
				TArray<FField*> Nested{*Field};
				Field->GetInnerFields(Nested);
				for (FField* Item : Nested)
				{
					const FStructProperty* Value = CastField<FStructProperty>(Item);
					if (!Value || Value->Struct != Replaced.Previous) continue;
					const FString Path = Owner->GetPathName();
					const FType* Old = Active.Types.Find(Path);
					if (Item != *Field || Value->ArrayDim != 1 || !Contains(Path) || !Old || !Old->Uses.Contains(Replaced.Path))
					{
						Reason = FString::Printf(TEXT("A value owner outside the verified script batch needs migration: %s."),
							*Value->GetPathName());
						return false;
					}
				}
			}
		}
	}
	return true;
}

UPackage* FPlan::Package() const
{
	check(!Batch.Classes.IsEmpty() || !Batch.Structs.IsEmpty());
	return !Batch.Classes.IsEmpty() ? Batch.Classes[0].Previous->GetOutermost() : Batch.Structs[0].Previous->GetOutermost();
}

bool FPlan::Install(void* Handle, UPackage* OwnerPackage, bool bApply) const
{
	if (!bApply)
	{
		// Ask the actual DLL, too. A stale layout sidecar must fail before
		// any subsystem, foreign owner or UE registrar has been touched.
		using FCheck = bool (*)(const TCHAR*, int32, int32, bool);
		const auto CheckShape = reinterpret_cast<FCheck>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingCheckNativeShape")));
		if (!CheckShape) return false;
		for (const auto& Type : Batch.Classes)
			if (!CheckShape(*Type.Path, Type.Size, Type.Alignment, false)) return false;
		for (const auto& Type : Batch.Structs)
			if (!CheckShape(*Type.Path, Type.Size, Type.Alignment, true)) return false;
	}
	using FReplace = bool (*)(UPackage*, const FClassRegistrationInfo* const*, int32,
		const FStructRegistrationInfo* const*, int32, bool);
	const auto Replace = reinterpret_cast<FReplace>(FPlatformProcess::GetDllExport(Handle, TEXT("UEClingReplaceNativeTypes")));
	return Replace && Replace(OwnerPackage, OldClasses.GetData(), OldClasses.Num(), OldStructs.GetData(), OldStructs.Num(), bApply);
}
}
#endif
