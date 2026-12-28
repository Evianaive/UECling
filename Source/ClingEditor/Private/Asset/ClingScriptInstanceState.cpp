#include "Asset/ClingScriptInstanceState.h"
#include "ClingScriptBlueprintGeneratedClass.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UObjectHash.h"

namespace
{
// The parser and the copy operation share the same set of value types. All
// own their storage and none can hide a reference which GC would need to fix.
template<class F>
bool VisitScriptValue(const FString& Type, F&& Visit)
{
	FString Element = Type;
	const bool bArray = Element.RemoveFromStart(TEXT("TArray<"), ESearchCase::CaseSensitive);
	if (bArray && !Element.RemoveFromEnd(TEXT(">"))) return false;
#define CLING_VALUE(T) \
	if (Element.Equals(TEXT(#T), ESearchCase::CaseSensitive)) \
		return bArray ? Visit(static_cast<TArray<T>*>(nullptr)) : Visit(static_cast<T*>(nullptr))
	CLING_VALUE(bool);
	CLING_VALUE(uint8);
	CLING_VALUE(int32);
	CLING_VALUE(int64);
	CLING_VALUE(uint32);
	CLING_VALUE(uint64);
	CLING_VALUE(float);
	CLING_VALUE(double);
	CLING_VALUE(FString);
	CLING_VALUE(FName);
	CLING_VALUE(FVector);
	CLING_VALUE(FVector2D);
	CLING_VALUE(FColor);
	CLING_VALUE(FRotator);
	CLING_VALUE(FTransform);
#undef CLING_VALUE
	return false;
}

const FClingScriptClassLayout* InstanceLayout(UObject* Obj)
{
	if (!IsValid(Obj)) return nullptr;
	const auto* Class = UClingScriptBlueprintGeneratedClass::GetClingScriptGeneratedClass(Obj->GetClass());
	if (!Class || !Class->GetCppLayout() || !Class->UsesLayout(*Class->GetCppLayout())) return nullptr;
	return Class->GetCppLayout().Get();
}
}

bool FClingScriptInstanceState::Supports(const FString& Type)
{
	return VisitScriptValue(Type, [](auto*) { return true; });
}

FClingScriptInstanceState::FClingScriptInstanceState(const UClass* Root)
{
	if (!Root) return;
	TArray<UObject*> Instances;
	GetObjectsOfClass(Root, Instances, true, RF_ClassDefaultObject | RF_ArchetypeObject | RF_BeginDestroyed | RF_FinishDestroyed);
	for (UObject* Obj : Instances)
	{
		FSnapshot Snapshot{Obj, {}};
		for (const auto* L = InstanceLayout(Obj); L; L = L->Parent.Get())
		{
			for (const auto& Field : L->Fields)
			{
				if (Field.bReflected) continue;
				const uint8* Source = reinterpret_cast<const uint8*>(Obj) + Field.Offset;
				VisitScriptValue(Field.Type, [&](auto* Tag)
				{
					using T = std::remove_pointer_t<decltype(Tag)>;
					if (Field.Size != sizeof(T) || Field.Alignment != alignof(T)) return false;
					Snapshot.Values.Add({L->Type, Field.Name, Field.Type, Field.Size, Field.Alignment,
						[Saved = *reinterpret_cast<const T*>(Source)](void* Destination)
						{
							*static_cast<T*>(Destination) = Saved;
						}});
					return true;
				});
			}
		}
		if (!Snapshot.Values.IsEmpty()) Objects.Add(MoveTemp(Snapshot));
	}
	if (Objects.IsEmpty()) return;
	Handle = FCoreUObjectDelegates::OnObjectsReinstanced.AddLambda(
		[this](const FCoreUObjectDelegates::FReplacementObjectMap& Map)
		{
			// A single edit can replace an instance several times (e.g. first
			// relinking a parent then rebuilding its child). Follow every hop,
			// including intermediate classes without an active native layout.
			for (auto& Snapshot : Objects)
			{
				UObject* Current = Map.FindRef(Snapshot.Key);
				if (!Current || Current == Snapshot.Key) continue;
				Snapshot.Key = Current;
				for (const auto* L = InstanceLayout(Current); L; L = L->Parent.Get())
				{
					for (const auto& Field : L->Fields)
					{
						if (Field.bReflected) continue;
						const auto* Old = Snapshot.Values.FindByPredicate([&](const FValue& V)
						{
							return V.Owner == L->Type && V.Name == Field.Name && V.Size == Field.Size &&
								V.Alignment == Field.Alignment && V.Type.Equals(Field.Type, ESearchCase::CaseSensitive);
						});
						if (Old) Old->Restore(reinterpret_cast<uint8*>(Current) + Field.Offset);
					}
				}
			}
		});
}

FClingScriptInstanceState::~FClingScriptInstanceState()
{
	if (Handle.IsValid()) FCoreUObjectDelegates::OnObjectsReinstanced.Remove(Handle);
}
