#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "Blueprint/UserWidget.h"
#include "ClingScriptBlueprint.h"
#include "EdGraphSchema_K2.h"
#include "Editor.h"
#include "Engine/DataAsset.h"
#include "Engine/World.h"
#include "GameFramework/Character.h"
#include "GameFramework/Info.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UObjectGlobals.h"
#include "UObject/UnrealType.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNativeBaseTest, "UECling.ScriptBlueprint.NativeBase",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNativeBaseTest::RunTest(const FString&)
{
	// DataAsset omits Blueprintable, Info explicitly opts out, overriding AActor.
	for (UClass* Base : {UDataAsset::StaticClass(), AInfo::StaticClass()})
	{
		if (!TestFalse(TEXT("The ordinary Blueprint factory excludes the base"),
			FKismetEditorUtilities::CanCreateBlueprintOfClass(Base)) ||
			!TestTrue(*Base->GetName(), UClingScriptBlueprintFactory::IsSupportedParent(Base))) return false;
	}
	TestFalse(TEXT("Reflection objects cannot be native bases"), UClingScriptBlueprintFactory::IsSupportedParent(UClass::StaticClass()));
	TestFalse(TEXT("Widget Blueprints still need their own compiler"), UClingScriptBlueprintFactory::IsSupportedParent(UUserWidget::StaticClass()));
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	FString Root;
	const bool bReload = FParse::Value(FCommandLine::Get(), TEXT("ClingNativeBaseReload="), Root);
	const bool bSave = !bReload && FParse::Value(FCommandLine::Get(), TEXT("ClingNativeBaseSave="), Root);
	if ((bReload || bSave) && (!Root.StartsWith(TEXT("/Game/ClingNativeBase_")) || !FPackageName::IsValidLongPackageName(Root))) return false;
	auto Create = [&](UClass* Parent, const FString& Name) -> UClingScriptBlueprint*
	{
		const FString Package = Root / Name;
		if (bReload) return LoadObject<UClingScriptBlueprint>(nullptr, *(Package + TEXT(".") + Name));
		if (bSave && (FPackageName::DoesPackageExist(Package) || FindPackage(nullptr, *Package))) return nullptr;
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = Parent;
		UClass* Type = UClingScriptBlueprint::StaticClass();
		auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(Type, bSave ? CreatePackage(*Package) : GetTransientPackage(),
			bSave ? FName(*Name) : MakeUniqueObjectName(GetTransientPackage(), Type, FName(*Name)),
			RF_Transactional | (bSave ? RF_Public | RF_Standalone : RF_Transient), nullptr, GWarn));
		if (BP && bSave) FAssetRegistryModule::AssetCreated(BP);
		return BP;
	};
	auto Compile = [&](UClingScriptBlueprint& BP, const TCHAR* Members)
	{
		FString Error;
		if (!bReload) FClingScriptDocument::SetDraft(BP, BP.MethodDocument.Replace(TEXT("};"), *(FString(Members) + TEXT("\n};"))));
		if (bReload ? FClingScriptDocument::RestoreAccepted(BP, Error) : FClingScriptDocument::Compile(BP, Error)) return true;
		AddError(Error);
		return false;
	};
	TStrongObjectPtr<UClingScriptBlueprint> Data(Create(UDataAsset::StaticClass(), TEXT("SBP_TestData")));
	if (!TestTrue(TEXT("Data asset created"), Data.IsValid()) || !Compile(*Data, TEXT(
		"UPROPERTY(EditAnywhere) int32 Bonus = 11;\n"
		"UFUNCTION(BlueprintCallable) int32 Evaluate(int32 Value) { return Bonus + Value; }"))) return false;
	auto Check = [&]()
	{
		TStrongObjectPtr<UObject> Object(NewObject<UObject>(GetTransientPackage(), Data->GeneratedClass));
		int32 Result = 0;
		return Object->IsA<UDataAsset>() && Data->InvokeMethod(Object.Get(), 9, Result) && Result == 20;
	};
	if (!TestTrue(TEXT("Data instance and reflected call"), Check())) return false;
	FString Error;
	if (!bReload && (!FClingScriptDocument::Reparent(*Data, UObject::StaticClass(), Error) ||
		!FClingScriptDocument::Reparent(*Data, UDataAsset::StaticClass(), Error)))
	{
		AddError(Error);
		return false;
	}
	if (!TestTrue(TEXT("Reparent back to a native-only base"), Check())) return false;
	TestTrue(TEXT("Kismet exposes the generated data class as a pin type"),
		UEdGraphSchema_K2::IsAllowableBlueprintVariableType(Data->GeneratedClass));
	TestFalse(TEXT("Still cannot change object family"), FClingScriptDocument::Reparent(*Data, AInfo::StaticClass(), Error));
	TStrongObjectPtr<UClingScriptBlueprint> Info(Create(AInfo::StaticClass(), TEXT("SBP_TestInfo")));
	if (!TestTrue(TEXT("Info created"), Info.IsValid()) || !Compile(*Info, TEXT(
		"UFUNCTION(BlueprintCallable) int32 Evaluate(int32 Value) {\n"
		"  return Super::StaticClass() == AInfo::StaticClass() && GetWorld() ? Value + 31 : -1;\n}"))) return false;
	UWorld* World = GEditor->GetEditorWorldContext().World();
	AInfo* Actor = World ? World->SpawnActor<AInfo>(Info->GeneratedClass) : nullptr;
	if (!TestNotNull(TEXT("Native actor spawned"), Actor)) return false;
	int32 Result = 0;
	const bool bCalled = Info->InvokeMethod(Actor, 11, Result);
	Actor->Destroy();
	TestTrue(TEXT("Info parent and world are usable"), bCalled && Result == 42);
	if (!TestTrue(TEXT("SBP can derive from Info script"), UClingScriptBlueprintFactory::IsSupportedParent(Info->GeneratedClass))) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Child(Create(Info->GeneratedClass, TEXT("SBP_DerivedInfo")));
	if (!TestTrue(TEXT("Info child created"), Child && Child->ParentClass == Info->GeneratedClass) ||
		!Compile(*Child, TEXT("UFUNCTION(BlueprintCallable) int32 ReadParent() { return Super::Evaluate(12); }"))) return false;
	if (!TestTrue(TEXT("Ordinary Blueprint can derive from the published script"),
		FKismetEditorUtilities::CanCreateBlueprintOfClass(Child->GeneratedClass))) return false;
	TStrongObjectPtr<UBlueprint> Leaf(FKismetEditorUtilities::CreateBlueprint(Child->GeneratedClass, GetTransientPackage(),
		MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("BP_NativeBaseLeaf")), BPTYPE_Normal,
		UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), TEXT("ClingNativeBase")));
	if (!TestTrue(TEXT("Ordinary Blueprint child compiled"), Leaf && Leaf->GeneratedClass && Leaf->Status != BS_Error)) return false;
	for (UClass* Type : {Child->GeneratedClass.Get(), Leaf->GeneratedClass.Get()})
	{
		AInfo* ChildActor = World->SpawnActor<AInfo>(Type);
		if (!TestNotNull(TEXT("Child actor spawned"), ChildActor)) return false;
		int32 ChildResult = 0;
		UFunction* Function = ChildActor->FindFunction(TEXT("ReadParent"));
		if (Function && TestEqual(TEXT("ReadParent returns an int32"), int32(Function->ParmsSize), int32(sizeof(ChildResult))))
		{
			// AActor suppresses ordinary ProcessEvent calls in an uninitialized
			// editor world. Match UE's editor action dispatch only for this call.
			FEditorScriptExecutionGuard Guard;
			ChildActor->ProcessEvent(Function, &ChildResult);
		}
		ChildActor->Destroy();
		if (!TestEqual(TEXT("Reflected entry calling script super on native base"), ChildResult, 43)) return false;
		AddInfo(FString::Printf(TEXT("Native base leaf=%s result=%d"), *Type->GetName(), ChildResult));
	}
	TestFalse(TEXT("Native metadata unchanged"), FKismetEditorUtilities::CanCreateBlueprintOfClass(AInfo::StaticClass()));
	if (bSave)
	{
		for (auto* BP : {Data.Get(), Info.Get(), Child.Get()})
		{
			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Public | RF_Standalone;
			const FString File = FPackageName::LongPackageNameToFilename(BP->GetOutermost()->GetName(), FPackageName::GetAssetPackageExtension());
			if (!TestTrue(TEXT("Save new native-base fixture"), !FPaths::FileExists(File) && UPackage::SavePackage(BP->GetOutermost(), BP, *File, Args))) return false;
		}
	}
	AddInfo(FString::Printf(TEXT("Native bases DataAsset=20 Info=%d reloaded=%d"), Result, bReload));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNativeCreationTest, "UECling.ScriptBlueprint.NativeCreate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNativeCreationTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = UObject::StaticClass();
	TStrongObjectPtr<UClingScriptBlueprint> BP(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(),
			UClingScriptBlueprint::StaticClass(), TEXT("BP_InlineCounter")), RF_Transient | RF_Transactional, nullptr, GWarn)));
	if (!TestTrue(TEXT("Asset owns the document"), BP && BP->bNativeMethod && BP->NativeScriptHeader.IsEmpty() &&
		BP->ParentClass == UObject::StaticClass())) return false;
	auto Compile = [&](const FString& Doc)
	{
		FClingScriptDocument::SetDraft(*BP, Doc);
		FString Error;
		if (FClingScriptDocument::Compile(*BP, Error)) return true;
		AddError(Error);
		return false;
	};
	const FString Doc = TEXT(
		"UCLASS(Blueprintable)\nclass UCounter : public UObject\n{\nGENERATED_BODY()\npublic:\n"
		"UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 Health = 37;\n"
		"int32 Scratch = 5;\n"
		"TArray<int32> History;\n"
		"UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 Power = 2;\n"
		"UPROPERTY(EditAnywhere, BlueprintReadWrite) FString Label;\n"
		"UFUNCTION(BlueprintCallable)\nint32 Evaluate(int32 Value) {\n"
		"  static_assert(std::is_same_v<decltype(this), UCounter*>);\n"
		"  UObject* Object = this;\n"
		"  UCounter* Other = NewObject<UCounter>();\n"
		"  if (Cast<UCounter>(Object) != this || Other->GetClass() != StaticClass() ||\n"
		"      Other->Scratch != 5 || Super::StaticClass() != UObject::StaticClass()) return -1;\n"
		"  History.Add(Value); Scratch++; Label += TEXT(\"ok\"); Health += Value;\n"
		"  Power = Scratch + History.Num(); return Health + Power;\n"
		"}\n};");
	if (!Compile(Doc)) return false;
	auto* Class = CastChecked<UClingScriptBlueprintGeneratedClass>(BP->GeneratedClass);
	const auto Layout = Class->GetCppLayout();
	if (!TestTrue(TEXT("Kismet owns a linked native object"), Layout && Class->ClassGeneratedBy == BP.Get() &&
		Class->UsesLayout(*Layout) && Class->GetStructureSize() >= Layout->Size)) return false;
	auto* A = FindFProperty<FIntProperty>(Class, TEXT("Health"));
	auto* B = FindFProperty<FIntProperty>(Class, TEXT("Power"));
	auto* S = FindFProperty<FStrProperty>(Class, TEXT("Label"));
	if (!TestTrue(TEXT("Non-reflected storage occupies real space"), A && B && S &&
		!FindFProperty<FProperty>(Class, TEXT("Scratch")) && !FindFProperty<FProperty>(Class, TEXT("History")) &&
		B->GetOffset_ForInternal() >= A->GetOffset_ForInternal() + 2 * sizeof(int32) + sizeof(TArray<int32>))) return false;
	TStrongObjectPtr<UObject> Live(NewObject<UObject>(GetTransientPackage(), Class));
	int32 Value = 0;
	if (!TestTrue(TEXT("Native construction, Cast and direct field access"),
		BP->InvokeMethod(Live.Get(), 4, Value) && Value == 48 &&
		A->GetPropertyValue_InContainer(Live.Get()) == 41 && B->GetPropertyValue_InContainer(Live.Get()) == 7 &&
		S->GetPropertyValue_InContainer(Live.Get()) == TEXT("ok"))) return false;
	const auto* Previous = Live.Get();
	const FString BodyOnly = Doc.Replace(TEXT("return Health + Power;"), TEXT("return Health + Power + 100;"));
	if (!Compile(BodyOnly)) return false;
	if (!TestTrue(TEXT("Body rebind preserves the actual instance and hidden C++ state"),
		BP->GeneratedClass == Class && Class->GetCppLayout() == Layout && Previous == Live.Get() &&
		BP->InvokeMethod(Live.Get(), 1, Value) && Value == 151 &&
		S->GetPropertyValue_InContainer(Live.Get()) == TEXT("okok"))) return false;
	AddInfo(FString::Printf(TEXT("SBP native class=%s size=%d offsets=%d/%d same-instance=48->151"),
		*Class->GetPathName(), Layout->Size, A->GetOffset_ForInternal(), B->GetOffset_ForInternal()));
	// Growing only non-UPROPERTY storage must still make Kismet replace objects.
	// Observe UE's replacement map, never dereference the address of the old object.
	const int32 Offset = B->GetOffset_ForInternal();
	const FString Grown = BodyOnly.Replace(TEXT("int32 Scratch = 5;"), TEXT("int32 Scratch = 5;\nint64 NonReflected = 120;"));
	TStrongObjectPtr<UObject> Replacement;
	const auto Handle = FCoreUObjectDelegates::OnObjectsReinstanced.AddLambda(
		[&](const FCoreUObjectDelegates::FReplacementObjectMap& Replaced)
		{
			if (UObject* New = Replaced.FindRef(Replacement ? Replacement.Get() : Live.Get())) Replacement.Reset(New);
		});
	const bool bCompiled = Compile(Grown);
	FCoreUObjectDelegates::OnObjectsReinstanced.Remove(Handle);
	if (!bCompiled) return false;
	Class = CastChecked<UClingScriptBlueprintGeneratedClass>(BP->GeneratedClass);
	A = FindFProperty<FIntProperty>(Class, TEXT("Health"));
	B = FindFProperty<FIntProperty>(Class, TEXT("Power"));
	S = FindFProperty<FStrProperty>(Class, TEXT("Label"));
	if (!TestTrue(TEXT("Hidden field growth moves the actual reflected offset and reinstantiates the object"),
		A && B && S && B->GetOffset_ForInternal() > Offset && Replacement.IsValid() && Replacement.Get() != Previous &&
		Replacement->GetClass() == Class && Class->GetStructureSize() > Layout->Size)) return false;
	if (!TestTrue(TEXT("Reinstancing preserves reflected values"),
		A->GetPropertyValue_InContainer(Replacement.Get()) == 42 && B->GetPropertyValue_InContainer(Replacement.Get()) == 9 &&
		S->GetPropertyValue_InContainer(Replacement.Get()) == TEXT("okok"))) return false;
	Live.Reset();
	CollectGarbage(RF_NoFlags);
	if (!TestTrue(TEXT("Scratch and TArray survive replacement and collection of the previous instance"),
		BP->InvokeMethod(Replacement.Get(), 2, Value) && Value == 155)) return false;
	AddInfo(FString::Printf(TEXT("SBP grew %d->%d Power=%d->%d replacement result=%d"), Layout->Size,
		Class->GetStructureSize(), Offset, B->GetOffset_ForInternal(), Value));
	// Same size and offset do not imply the same C++ lifetime or type.
	const FString Retyped = Grown.Replace(TEXT("TArray<int32> History;"), TEXT("FString History;"))
		.Replace(TEXT("History.Add(Value);"), TEXT("if (!History.IsEmpty()) return -3; History += TEXT(\"X\");"))
		.Replace(TEXT("History.Num()"), TEXT("History.Len()"));
	const UObject* Original = Replacement.Get();
	const auto SecondHandle = FCoreUObjectDelegates::OnObjectsReinstanced.AddLambda(
		[&](const FCoreUObjectDelegates::FReplacementObjectMap& Replaced)
		{
			if (UObject* New = Replaced.FindRef(Replacement.Get())) Replacement.Reset(New);
		});
	const bool bRetyped = Compile(Retyped);
	FCoreUObjectDelegates::OnObjectsReinstanced.Remove(SecondHandle);
	if (!TestTrue(TEXT("Retyping an equally sized non-reflected field rebuilds the object"),
		bRetyped && Replacement.Get() != Original && BP->InvokeMethod(Replacement.Get(), 1, Value) && Value == 155)) return false;
	Replacement.Reset();
	CollectGarbage(RF_NoFlags);
	return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNativeHierarchyTest, "UECling.ScriptBlueprint.NativeHierarchy",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNativeHierarchyTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	auto Create = [](UClass* Parent, const TCHAR* Name)
	{
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = Parent;
		return Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), Name),
			RF_Transactional | RF_Transient, nullptr, GWarn));
	};
	auto Build = [&](UClingScriptBlueprint& Asset, const FString& Text)
	{
		FClingScriptDocument::SetDraft(Asset, Text);
		FString Error;
		if (FClingScriptDocument::Compile(Asset, Error)) return true;
		AddError(Error);
		return false;
	};
	TStrongObjectPtr<UClingScriptBlueprint> Base(Create(UObject::StaticClass(), TEXT("BP_Stats")));
	if (!Base) return false;
	const FString Parent = Base->MethodDocument.Replace(TEXT("UCLASS()"), TEXT("UCLASS(Blueprintable)")).Replace(TEXT("};"), TEXT(
		"UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 Strength = 3;\n"
		"int32 Counter = 1;\nTArray<int32> History;\n"
		"UFUNCTION(BlueprintCallable) int32 Advance(int32 Value) { History.Add(Value); ++Counter; Strength += Value; return Strength; }\n};"));
	if (!Build(*Base, Parent)) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Child(Create(Base->GeneratedClass, TEXT("BP_SpecialStats")));
	if (!Child) return false;
	const FString Derived = Child->MethodDocument.Replace(TEXT("UCLASS()"), TEXT("UCLASS(Blueprintable)")).Replace(TEXT("};"), TEXT(
		"TArray<FString> Notes;\n"
		"UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 Modifier = 7;\n"
		"UFUNCTION(BlueprintCallable) int32 Evaluate(int32 Value) {\n"
		"  Super* Up = this; UObject* AsObject = Up;\n"
		"  if (Cast<Super>(AsObject) != Up || Super::StaticClass() != StaticClass()->GetSuperClass()) return -2;\n"
		"  Notes.Add(TEXT(\"call\"));\n"
		"  return Super::Advance(Value)*1000 + Modifier*100 + Counter*10 + History.Num() + Notes.Num();\n"
		"}\n};"));
	if (!Build(*Child, Derived)) return false;
	TStrongObjectPtr<UBlueprint> Leaf(FKismetEditorUtilities::CreateBlueprint(Child->GeneratedClass, GetTransientPackage(),
		MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("BP_SpecialLeaf")), BPTYPE_Normal,
		UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), TEXT("ClingNativeHierarchy")));
	if (!TestTrue(TEXT("Ordinary Blueprint can inherit scripts but lacks a C++ declaration for further script inheritance"),
		Leaf && Leaf->GeneratedClass && !UClingScriptBlueprintFactory::IsSupportedParent(Leaf->GeneratedClass))) return false;
	TStrongObjectPtr<UObject> Instances[2];
	Instances[0].Reset(NewObject<UObject>(GetTransientPackage(), Child->GeneratedClass));
	Instances[1].Reset(NewObject<UObject>(GetTransientPackage(), Leaf->GeneratedClass));
	auto Verify = [&](int32 Delta, int32 ExpectedChild, int32 ExpectedLeaf)
	{
		for (int32 I = 0; I < 2; ++I)
		{
			int32 Actual = 0;
			if (!TestTrue(TEXT("Direct native parent call"), Child->InvokeMethod(Instances[I].Get(), Delta + I, Actual)) ||
				!TestEqual(TEXT("Independent inherited and local C++ state"), Actual, I == 0 ? ExpectedChild : ExpectedLeaf))
				return false;
		}
		return true;
	};
	if (!Verify(4, 7722, 8722)) return false;
	int32 Changes[2] = {};
	const auto Handle = FCoreUObjectDelegates::OnObjectsReinstanced.AddLambda(
		[&](const FCoreUObjectDelegates::FReplacementObjectMap& Replaced)
		{
			for (int32 I = 0; I < 2; ++I)
				if (UObject* New = Replaced.FindRef(Instances[I].Get()))
				{
					Instances[I].Reset(New);
					++Changes[I];
				}
		});
	const bool bBuilt = Build(*Base, Parent.Replace(TEXT("int32 Counter = 1;"), TEXT("FString Extra;\nint32 Counter = 1;")));
	FCoreUObjectDelegates::OnObjectsReinstanced.Remove(Handle);
	if (!bBuilt) return false;
	CollectGarbage(RF_NoFlags);
	if (!TestTrue(TEXT("Parent growth replaced both objects"), Changes[0] > 0 && Changes[1] > 0 &&
		IsValid(Instances[0].Get()) && Instances[0]->GetClass() == Child->GeneratedClass &&
		IsValid(Instances[1].Get()) && Instances[1]->GetClass() == Leaf->GeneratedClass)) return false;
	if (!Verify(2, 9734, 11734)) return false;
	AddInfo(FString::Printf(TEXT("SBP parent growth script child and K2 leaf replaced %d/%d. State 7722->9734 and 8722->11734"),
		Changes[0], Changes[1]));
	return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNativeCharacterTest, "UECling.ScriptBlueprint.NativeCharacter",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNativeCharacterTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	struct FCharacterExtent : public ACharacter { int32 First; };
	AddInfo(FString::Printf(TEXT("MSVC ACharacter sizeof=%d align=%d derived first=%d UE=%d"),
		int32(sizeof(ACharacter)), int32(alignof(ACharacter)), int32(STRUCT_OFFSET(FCharacterExtent, First)), ACharacter::StaticClass()->GetStructureSize()));
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = ACharacter::StaticClass();
	TStrongObjectPtr<UClingScriptBlueprint> BP(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(),
			UClingScriptBlueprint::StaticClass(), TEXT("BP_Runner")), RF_Transient | RF_Transactional, nullptr, GWarn)));
	if (!TestTrue(TEXT("Native character parent"), BP && BP->bNativeMethod && BP->ParentClass == ACharacter::StaticClass())) return false;
	const FString Doc = TEXT(
		"UCLASS(Blueprintable)\nclass ARunner : public ACharacter\n{\nGENERATED_BODY()\npublic:\n"
		"int32 Laps = 3;\n"
		"UPROPERTY(EditAnywhere, BlueprintReadWrite) int32 Stamina = 20;\n"
		"UFUNCTION(BlueprintCallable)\nint32 Evaluate(int32 Value) {\n"
		"  static_assert(std::is_base_of_v<ACharacter, ARunner>);\n"
		"  ACharacter* Character = this; UObject* Object = Character;\n"
		"  if (Cast<ARunner>(Object) != this || StaticClass() != GetClass() || Super::StaticClass() != ACharacter::StaticClass()) return -1;\n"
		"  if (!GetRootComponent() || !Super::GetCapsuleComponent() || !Character->GetCharacterMovement()) return -2;\n"
		"  return ++Laps + (Stamina -= Value);\n"
		"}\n};");
	auto Check = [&](const FString& Document, bool bReflectedFirst)
	{
		FClingScriptDocument::SetDraft(*BP, Document);
		FString Error;
		if (!FClingScriptDocument::Compile(*BP, Error)) { AddError(Error); return false; }
		auto* World = GEditor->GetEditorWorldContext().World();
		FActorSpawnParameters Spawn;
		Spawn.ObjectFlags |= RF_Transient;
		Spawn.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
		auto* Runner = World ? World->SpawnActor<ACharacter>(BP->GeneratedClass, Spawn) : nullptr;
		if (!TestNotNull(TEXT("Concrete script Character"), Runner)) return false;
		int32 Result = 0;
		const bool bOk = BP->InvokeMethod(Runner, 2, Result);
		Runner->Destroy();
		const auto Layout = CastChecked<UClingScriptBlueprintGeneratedClass>(BP->GeneratedClass)->GetCppLayout();
		if (!TestTrue(TEXT("Native Character construction, components and direct parent calls"), bOk && Result == 22 && Layout &&
			Layout->BaseSize == sizeof(ACharacter) && Layout->Fields.Num() == 2 && Layout->Fields[0].Offset >= Layout->BaseSize &&
			Layout->Fields[0].bReflected == bReflectedFirst)) return false;
		AddInfo(FString::Printf(TEXT("SBP ACharacter base=%d script=%d UE=%d first=%s@%d result=%d"), Layout->BaseSize, Layout->Size,
			BP->GeneratedClass->GetStructureSize(), *Layout->Fields[0].Name.ToString(), Layout->Fields[0].Offset, Result));
		return true;
	};
	if (!Check(Doc, false)) return false;
	const FString Reflected = Doc.Replace(TEXT("int32 Laps = 3;\n"), TEXT("")).Replace(
		TEXT("int32 Stamina = 20;"), TEXT("int32 Stamina = 20;\nint32 Laps = 3;"));
	if (!Check(Reflected, true)) return false;
	return true;
}
#endif
