#include "ClingPropertyMigration.h"

#include "Engine/Blueprint.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"
#include "UObject/Package.h"
#include "UObject/UnrealType.h"

namespace
{
// Whitelist value types. UObject references and structs with custom copy or
// lifetime rules remain the engine's responsibility.
bool IsScriptValue(const FProperty* Property)
{
	if (const FArrayProperty* Array = CastField<FArrayProperty>(Property))
	{
		return IsScriptValue(Array->Inner);
	}
	if (const FSetProperty* Set = CastField<FSetProperty>(Property))
	{
		return IsScriptValue(Set->ElementProp);
	}
	if (const FMapProperty* Map = CastField<FMapProperty>(Property))
	{
		return IsScriptValue(Map->KeyProp) && IsScriptValue(Map->ValueProp);
	}
	return CastField<FNumericProperty>(Property) || CastField<FBoolProperty>(Property) ||
		CastField<FStrProperty>(Property) || CastField<FNameProperty>(Property) ||
		CastField<FTextProperty>(Property) || CastField<FEnumProperty>(Property);
}
}

bool FClingPropertyMigration::FValue::Read(const FProperty* Property, UObject* Object)
{
	if (Property->ArrayDim != 1)
	{
		return false;
	}
	Name = Property->GetFName();
	// These two types can also be migrated to one another. Compare values
	// across the conversion without depending on the display precision.
	if (const FIntProperty* Int = CastField<FIntProperty>(Property))
	{
		Number = double(Int->GetPropertyValue_InContainer(Object));
		return true;
	}
	if (const FFloatProperty* Float = CastField<FFloatProperty>(Property))
	{
		bFloat = true;
		Number = double(Float->GetPropertyValue_InContainer(Object));
		return true;
	}
	if (IsScriptValue(Property))
	{
		Text = Property->GetCPPType();
		Text.AppendChar(TEXT('='));
		// Export the complete item. Delta export can omit false, empty
		// containers and empty strings, which are valid inherited values.
		Property->ExportTextItem_InContainer(Text, Object, nullptr, Object, PPF_Delimited);
		return true;
	}
	return false;
}

bool FClingPropertyMigration::FValue::Matches(const FValue& Current) const
{
	if (Number && Current.Number && bFloat != Current.bFloat)
	{
		// UE converts even inherited defaults when copying to a different
		// numeric type. A former 4.25f may now be 4, not an override.
		const double Old = Number.GetValue();
		return bFloat
			? Old >= double(MIN_int32) && Old <= double(MAX_int32) && double(int32(Old)) == Current.Number.GetValue()
			: double(float(Old)) == Current.Number.GetValue();
	}
	return Number == Current.Number && Text == Current.Text;
}

TArray<FClingPropertyMigration::FValue> FClingPropertyMigration::Capture(
	UClass* Previous, UObject* Object, const UObject* Defaults)
{
	TArray<FValue> Fields;
	if (IsValid(Object) && IsValid(Defaults))
	{
		for (TFieldIterator<FProperty> It(Previous, EFieldIterationFlags::None); It; ++It)
		{
			FValue Value;
			if (It->Identical_InContainer(Object, Defaults) && Value.Read(*It, Object))
			{
				Fields.Add(MoveTemp(Value));
			}
		}
	}
	return Fields;
}

FClingPropertyMigration::FClingPropertyMigration(UClass* Previous)
{
	TArray<UClass*> Descendants;
	GetDerivedClasses(Previous, Descendants);
	for (UClass* Class : Descendants)
	{
		UBlueprint* Blueprint = Cast<UBlueprint>(Class->ClassGeneratedBy);
		if (!IsValid(Blueprint) || Blueprint->GeneratedClass != Class || Class->HasAnyClassFlags(CLASS_NewerVersionExists))
		{
			continue;
		}
		FChild Child;
		Child.Blueprint = Blueprint;
		Child.Fields = Capture(Previous, Class->GetDefaultObject(false), Class->GetSuperClass()->GetDefaultObject(false));
		for (UClass* Parent = Class; Parent && Parent != Previous; Parent = Parent->GetSuperClass())
		{
			++Child.Depth;
		}
		Children.Add(MoveTemp(Child));
	}
	Children.Sort([](const FChild& A, const FChild& B) { return A.Depth < B.Depth; });

	UClass* Holder = FindObjectSafe<UClass>(nullptr, TEXT("/Script/Engine.ObjectReferencer"));
	if (!Holder)
	{
		return;
	}
	TArray<UObject*> Instances;
	GetObjectsOfClass(Previous, Instances, true, RF_ClassDefaultObject | RF_ArchetypeObject);
	for (UObject* Object : Instances)
	{
		if (!IsValid(Object) || Object->GetClass()->HasAnyClassFlags(CLASS_NewerVersionExists) ||
			(Object->GetOutermost() != GetTransientPackage() && Object->GetClass() == Previous))
		{
			continue;
		}
		const UObject* Defaults = Object->GetClass()->GetDefaultObject(false);
		if (!Defaults || Object->GetArchetype() != Defaults)
		{
			continue;
		}
		TArray<FValue> Fields = Capture(Previous, Object, Defaults);
		if (!Fields.IsEmpty())
		{
			if (!References)
			{
				// A reflected array follows both native and Blueprint object
				// replacements, without saving pointers into retired classes.
				References.Reset(static_cast<UObjectReferencer*>(NewObject<UObject>(GetTransientPackage(), Holder)));
			}
			References->ReferencedObjects.Add(Object);
			Inherited.Add(MoveTemp(Fields));
		}
	}
}

void FClingPropertyMigration::Propagate(
	UClass* Replacement, UObject* Object, const UObject* Defaults, const TArray<FValue>& Fields)
{
	if (!IsValid(Object) || !IsValid(Defaults) || !Object->IsA(Replacement) || !Defaults->IsA(Replacement))
	{
		return;
	}
	for (const FValue& Old : Fields)
	{
		FProperty* Property = Replacement->FindPropertyByName(Old.Name);
		FValue Current;
		// A new override may already have been assigned by UE or a callback.
		if (Property && Property->GetOwnerClass() == Replacement &&
			!Property->Identical_InContainer(Object, Defaults) && Current.Read(Property, Object) &&
			Old.Matches(Current))
		{
			Property->CopyCompleteValue_InContainer(Object, Defaults);
		}
	}
}

int32 FClingPropertyMigration::RebindPackageTypes(UClass* Previous, UClass* Replacement)
{
	// UE redirects object instances, but an unchanged native sibling can
	// keep the retired UClass in its reflected property type. Limit this to
	// our script package, including UFunction arguments and container fields.
	UPackage* Package = Replacement->GetOutermost();
	if (!Package || Package == GetTransientPackage())
	{
		return 0;
	}
	TArray<UObject*> Objects;
	GetObjectsWithOuter(Package, Objects, EGetObjectsFlags::IncludeNestedObjects);
	TArray<FField*> Fields;
	int32 Updated = 0;
	for (UObject* Object : Objects)
	{
		UStruct* Owner = Cast<UStruct>(Object);
		if (!IsValid(Owner) || Owner == Previous || Owner->GetOutermost() != Package)
		{
			continue;
		}
		Fields.Reset();
		for (TFieldIterator<FProperty> It(Owner, EFieldIterationFlags::None); It; ++It)
		{
			Fields.Add(*It);
			It->GetInnerFields(Fields);
		}
		for (FField* Field : Fields)
		{
			if (FObjectPropertyBase* Reference = CastField<FObjectPropertyBase>(Field); Reference && Reference->PropertyClass == Previous)
			{
				Reference->SetPropertyClass(Replacement);
				++Updated;
			}
			if (FClassProperty* Class = CastField<FClassProperty>(Field); Class && Class->MetaClass == Previous)
			{
				Class->SetMetaClass(Replacement);
				++Updated;
			}
			if (FSoftClassProperty* Soft = CastField<FSoftClassProperty>(Field); Soft && Soft->MetaClass == Previous)
			{
				Soft->SetMetaClass(Replacement);
				++Updated;
			}
		}
	}
	return Updated;
}

void FClingPropertyMigration::Apply(UClass* Replacement) const
{
	for (const FChild& Child : Children)
	{
		UBlueprint* Blueprint = Child.Blueprint.Get();
		UClass* Class = Blueprint ? Blueprint->GeneratedClass.Get() : nullptr;
		if (IsValid(Class) && Class->IsChildOf(Replacement) && !Class->HasAnyClassFlags(CLASS_NewerVersionExists))
		{
			Propagate(Replacement, Class->GetDefaultObject(false), Class->GetSuperClass()->GetDefaultObject(false), Child.Fields);
		}
	}
	if (!References || References->ReferencedObjects.Num() != Inherited.Num())
	{
		return;
	}
	for (int32 Index = 0; Index < Inherited.Num(); ++Index)
	{
		UObject* Object = References->ReferencedObjects[Index];
		if (IsValid(Object) && Object->GetArchetype() == Object->GetClass()->GetDefaultObject(false))
		{
			Propagate(Replacement, Object, Object->GetClass()->GetDefaultObject(false), Inherited[Index]);
		}
	}
}
