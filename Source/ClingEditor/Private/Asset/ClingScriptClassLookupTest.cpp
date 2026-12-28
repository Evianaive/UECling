// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptCatalog.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/SClingScriptViews.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ClingScriptBlueprint.h"
#include "GameFramework/Actor.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Misc/ScopeExit.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptClassLookupTest, "UECling.ScriptBlueprint.ClassLookup",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FClingScriptClassLookupTest::RunTest(const FString&)
{
	if (!FApp::IsUnattended() || !FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Run unattended with -ClingScriptMethodTest."));
		return true;
	}
	const FString Id = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(10);
	const FString Root = TEXT("/Game/ClingClassLookup_") + Id;
	auto Create = [&](UClass* Parent, const FString& Name) -> UClingScriptBlueprint*
	{
		const FString Path = Root / Name;
		if (FindPackage(nullptr, *Path) || FPackageName::DoesPackageExist(Path)) return nullptr;
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = Parent;
		auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			CreatePackage(*Path), FName(*Name), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn));
		if (BP) FAssetRegistryModule::AssetCreated(BP);
		return BP;
	};
	auto Build = [&](UClingScriptBlueprint& Asset, const FString& Source)
	{
		FString Error;
		FClingScriptDocument::SetDraft(Asset, Source);
		if (FClingScriptDocument::Compile(Asset, Error)) return true;
		AddError(Asset.GetName() + TEXT(" ") + Error);
		return false;
	};
	auto FromEvent = [&](UObject* Object, const TCHAR* Name) -> UClass*
	{
		auto* Function = Object->FindFunction(Name);
		if (!Function) return nullptr;
		auto* Return = CastField<FClassProperty>(Function->GetReturnProperty());
		if (!Return) return nullptr;
		FStructOnScope Params(Function);
		Object->ProcessEvent(Function, Params.GetStructMemory());
		return Cast<UClass>(Return->GetObjectPropertyValue_InContainer(Params.GetStructMemory()));
	};
	const FString Name = TEXT("BP_Declaring_") + Id;
	const FString Type = TEXT("U") + Name;
	const FString Header = TEXT("ScriptBlueprint") + Root + TEXT("/") + Name + TEXT(".h");
	TStrongObjectPtr<UClingScriptBlueprint> Base(Create(UObject::StaticClass(), Name));
	if (!Base) return false;
	const FString BaseText = Base->MethodDocument.Replace(TEXT("UCLASS()"), TEXT("UCLASS(Blueprintable)"))
		.Replace(TEXT("};"), TEXT(
		"UFUNCTION(BlueprintPure)\nTSubclassOf<UObject> DeclaredBy() const { return UScript::StaticClass(); }\n"
		"UFUNCTION(BlueprintPure)\nTSubclassOf<UObject> ActualType() const { return Self->GetClass(); }\n"
		"UFUNCTION(BlueprintPure)\nTSubclassOf<UObject> NativeBase() const { return Super::StaticClass(); }\n};"));
	if (!Build(*Base, BaseText)) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Child(Create(Base->GeneratedClass, TEXT("BP_Child_") + Id));
	TStrongObjectPtr<UClingScriptBlueprint> Other(Create(UObject::StaticClass(), TEXT("BP_Using_") + Id));
	if (!Child || !Other) return false;
	FClingScriptCatalog Catalog;
	Catalog.Refresh(*Child, true);
	TestFalse(TEXT("A base declaration does not add a second import"),
		Catalog.Includes({}, Child->MethodDocument).Insert.Contains(Header));
	const FString ChildText = Child->MethodDocument.Replace(TEXT("};"), TEXT(
		"UFUNCTION(BlueprintPure)\nTSubclassOf<UObject> ChildType() const { return StaticClass(); }\n"
		"UFUNCTION(BlueprintCallable)\nTSubclassOf<UObject> BaseType() { return Super::StaticClass(); }\n"
		"UFUNCTION(BlueprintCallable)\nint32 Evaluate(int32 Value) { return (DeclaredBy() == Super::StaticClass() && "
		"StaticClass() == Self->GetClass()) ? Value + 1 : -1; }\n};"));
	if (!Build(*Child, ChildText)) return false;
	{
		TStrongObjectPtr<UObject> Instance(NewObject<UObject>(GetTransientPackage(), Child->GeneratedClass));
		TestEqual(TEXT("Inherited function sees its declaring class"), FromEvent(Instance.Get(), TEXT("DeclaredBy")), Base->GeneratedClass.Get());
		TestEqual(TEXT("Self still sees the concrete class"), FromEvent(Instance.Get(), TEXT("ActualType")), Child->GeneratedClass.Get());
		TestEqual(TEXT("Native parent class"), FromEvent(Instance.Get(), TEXT("NativeBase")), UObject::StaticClass());
		TestEqual(TEXT("Read-only child"), FromEvent(Instance.Get(), TEXT("ChildType")), Child->GeneratedClass.Get());
		TestEqual(TEXT("Writable Super"), FromEvent(Instance.Get(), TEXT("BaseType")), Base->GeneratedClass.Get());
		int32 Out = 0;
		TestTrue(TEXT("Restore the caller after nested dispatch"), Child->InvokeMethod(Instance.Get(), 40, Out) && Out == 41);
	}
	Catalog.Refresh(*Other, true);
	const FString Body = TEXT("UFUNCTION(BlueprintPure)\nTSubclassOf<UObject> PeerClass() const { return ") + Type +
		TEXT("::StaticClass(); }\n};");
	const FString Before = Other->MethodDocument;
	const FString After = Before.Replace(TEXT("};"), *Body);
	const auto Edit = Catalog.Includes(Before, After);
	if (!TestTrue(TEXT("Unique peer inserts only a logical include"), Edit.Insert.Contains(Header) &&
		!Edit.Insert.Contains(TEXT("EditorDocuments")))) return false;
	FClingScriptDocument Doc;
	FString Error;
	TMultiMap<FString, FString> Ambiguous;
	Ambiguous.Add(Type, Header);
	Ambiguous.Add(Type, TEXT("ScriptBlueprint/Game/Other/") + Name + TEXT(".h"));
	const auto Collision = ClingTypedScriptAssets::FindBlueprintIncludes(Ambiguous, Before, After);
	TestTrue(TEXT("Never guess a folder for two script classes with the same name"),
		!Collision.Insert.Contains(TEXT("ScriptBlueprint/")) && Collision.Insert.Contains(TEXT("Templates/SubclassOf.h")) &&
		Collision.Ambiguous == Type);
	const FString Source = Edit.Insert + After;
	if (!TestTrue(TEXT("Accepted logical import"), FClingScriptDocument::Parse(*Other, Source, Doc, Error))) return false;
	const auto Choices = Catalog.Suggest(Type + TEXT("::Stat"), Source, Doc, false, {});
	TestTrue(TEXT("Receiver-specific StaticClass completion"), Choices.ContainsByPredicate([&](const auto& Choice)
		{ return Choice->Insert == TEXT("StaticClass()") && Choice->Symbol.Header == Header; }));
	const FString Mirror = TEXT("Saved/UECling/EditorDocuments/") + Header;
	TestFalse(TEXT("Never include the physical mirror"), FClingScriptDocument::Parse(*Other,
		Source.Replace(*Header, *Mirror), Doc, Error));
	TestTrue(TEXT("Physical include gives a usable correction"), Error.Contains(Header));
	const FString ThirdParty = TEXT("#include \"Vendor/ScriptBlueprint/Native.h\"\n") + Source;
	TestTrue(TEXT("A third-party native include remains ordinary C++"),
		FClingScriptDocument::Parse(*Other, ThirdParty, Doc, Error) && Doc.Includes.Contains(TEXT("Vendor/ScriptBlueprint/Native.h")));
	if (!Build(*Other, Source)) return false;
	const FString DiskHeader = FPaths::ProjectSavedDir() / TEXT("UECling/EditorDocuments") / Header;
	if (!TestTrue(TEXT("Simulate an old project mirror"), FFileHelper::SaveStringToFile(
		TEXT("struct ") + Type + TEXT(" {};\n"), *DiskHeader))) return false;
	{
		const FGuid BeforeOpen = Other->MethodRevision;
		const auto View = SNew(SClingScriptViews, Other.Get());
		TestTrue(TEXT("Opening the caller does not publish new code"), View->IsEnabled() && BeforeOpen == Other->MethodRevision);
	}
	FString Interface;
	TestTrue(TEXT("Completion mirror agrees with the public class tag"),
		FFileHelper::LoadFileToString(Interface, *DiskHeader) &&
		Interface.Contains(TEXT("class ") + Type + TEXT(" : public UObject {")) && Interface.Contains(TEXT("static UClass* StaticClass();")));
	TStrongObjectPtr<UObject> Caller(NewObject<UObject>(GetTransientPackage(), Other->GeneratedClass));
	TestEqual(TEXT("No parameter or instance needed to resolve a peer"), FromEvent(Caller.Get(), TEXT("PeerClass")), Base->GeneratedClass.Get());
	const FGuid CallerRevision = Other->MethodRevision;
	// A class-only dependency must follow a real structural change without
	// republishing the caller. It must also survive GC without a peer instance.
	const FString Changed = BaseText.Replace(TEXT("};"), TEXT("UPROPERTY(EditAnywhere, BlueprintReadWrite)\nint32 Ammo = 17;\n};"));
	if (!Build(*Base, Changed)) return false;
	TWeakObjectPtr<UClingScriptBlueprint> Target(Base.Get());
	Base->ClearFlags(RF_Standalone);
	Base.Reset();
	Child.Reset();
	CollectGarbage(GARBAGE_COLLECTION_KEEPFLAGS);
	auto* Current = FromEvent(Caller.Get(), TEXT("PeerClass"));
	TestTrue(TEXT("Current class after GC, no caller rebuild"), Target.IsValid() && Current &&
		Current == Target->GeneratedClass && Current->FindPropertyByName(TEXT("Ammo")) && CallerRevision == Other->MethodRevision);
	TestFalse(TEXT("StaticClass belongs to the generated interface"), FClingScriptDocument::Parse(*Other,
		Source.Replace(TEXT("PeerClass()"), TEXT("StaticClass()")), Doc, Error));
	UE_LOG(LogTemp, Display, TEXT("ClingClassLookup target=%s caller=%s unchanged=%d"), *GetPathNameSafe(Current),
		*Other->GetPathName(), CallerRevision == Other->MethodRevision);
	// A class-only import can be used in NewObject<T>() without ever passing
	// a peer through a UFunction parameter. A moved field must stop that old
	// native body, while a class query above may tolerate a trailing addition.
	TStrongObjectPtr<UClingScriptBlueprint> DirectTarget(Target.Get());
	if (!DirectTarget) return false;
	const FString NewObjectCall = Source.Replace(TEXT("};"),
		*(TEXT("UFUNCTION(BlueprintCallable)\nint32 Evaluate(int32 Value) { auto* Created = NewObject<") + Type +
		TEXT(">(); UObject* Raw = Created; return Cast<") + Type +
		TEXT(">(Raw) == Created ? Value + Created->Ammo : -1; }\n};")));
	if (!Build(*Other, NewObjectCall)) return false;
	Caller.Reset(NewObject<UObject>(GetTransientPackage(), Other->GeneratedClass));
	int32 Total = 0;
	if (!TestTrue(TEXT("Native cross-script NewObject and typed access without a peer parameter"),
		Other->InvokeMethod(Caller.Get(), 3, Total) && Total == 20)) return false;
	const FString Moved = Changed.Replace(TEXT("UPROPERTY(EditAnywhere"), TEXT("FString Prefix;\nUPROPERTY(EditAnywhere"));
	if (!Build(*DirectTarget, Moved)) return false;
	if (!TestFalse(TEXT("Old direct caller cannot read a displaced peer field"),
		Other->InvokeMethod(Caller.Get(), 3, Total))) return false;
	if (!Build(*Other, NewObjectCall) || !TestTrue(TEXT("Republishing the caller uses the new peer offsets"),
		Other->InvokeMethod(Caller.Get(), 3, Total) && Total == 20)) return false;
	AddInfo(TEXT("SBP imported NewObject and Cast: 20 -> stale blocked -> 20"));
	const FString ActorName = TEXT("BP_Pickup_") + Id;
	TStrongObjectPtr<UClingScriptBlueprint> Actor(Create(AActor::StaticClass(), ActorName));
	if (!Actor || !Build(*Actor, Actor->MethodDocument.Replace(TEXT("};"), TEXT(
		"UFUNCTION(BlueprintPure)\nTSubclassOf<UObject> ActorType() const { return AScript::StaticClass(); }\n};")))) return false;
	const FString ActorSource = TEXT("#include \"GameFramework/Actor.h\"\n#include \"ScriptBlueprint") + Root +
		TEXT("/") + ActorName + TEXT(".h\"\n") + Before.Replace(TEXT("};"),
		*(TEXT("UFUNCTION(BlueprintPure)\nTSubclassOf<AActor> WeaponClass() const { UClass* Weapon = A") +
			ActorName + TEXT("::StaticClass(); return Weapon; }\n};")));
	if (!Build(*Other, ActorSource)) return false;
	TStrongObjectPtr<UObject> Fresh(NewObject<UObject>(GetTransientPackage(), Other->GeneratedClass));
	TestEqual(TEXT("An Actor class can feed a real class pin without spawning it"),
		FromEvent(Fresh.Get(), TEXT("WeaponClass")), Actor->GeneratedClass.Get());
	UE_LOG(LogTemp, Display, TEXT("ClingClassLookup actor=%s caller=%s"), *GetPathNameSafe(Actor->GeneratedClass.Get()), *Other->GetPathName());

	// Only the external header mentions StaticClass. Resolving a class must
	// work without an instance of the imported type or a hint in another method.
	// "Object" must not introduce a using UObject = ... declaration.
	TStrongObjectPtr<UClingScriptBlueprint> NamedObject(Create(UObject::StaticClass(), TEXT("Object")));
	if (!NamedObject) return false;
	const FString TemplateHeader = FPaths::ConvertRelativePathToFull(
		FPaths::ProjectSavedDir() / (TEXT("ClingLookup_") + Id + TEXT(".h")));
	const TCHAR* Templates = TEXT(
		"template<class T> UClass* ReadType() { return T::StaticClass(); }\n"
		"template<class T> UClass* ReadParent() { using P = typename T::Super; return P::StaticClass(); }\n");
	if (!TestTrue(TEXT("Write an external template header"), FFileHelper::SaveStringToFile(
		Templates, *TemplateHeader, FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM,
		&IFileManager::Get(), FILEWRITE_NoReplaceExisting))) return false;
	ON_SCOPE_EXIT { IFileManager::Get().Delete(*TemplateHeader); };
	const FString Calls = TEXT(
		"UFUNCTION(BlueprintPure)\nTSubclassOf<UObject> LocalFromHeader() const { return ReadType<UScript>(); }\n"
		"UFUNCTION(BlueprintCallable)\nTSubclassOf<UObject> ParentFromHeader() { return ReadParent<UScript>(); }\n"
		"UFUNCTION(BlueprintPure)\nTSubclassOf<UObject> NativeFromHeader() const { return ReadType<UObject>(); }\n"
		"UFUNCTION(BlueprintPure)\nTSubclassOf<UObject> OtherFromHeader() const { return ReadType<A") +
		ActorName + TEXT(">(); }\n};");
	const FString ViaHeader = TEXT("#include \"") + TemplateHeader + TEXT("\"\n#include \"ScriptBlueprint") +
		Root + TEXT("/") + ActorName + TEXT(".h\"\n") + NamedObject->MethodDocument.Replace(TEXT("};"), *Calls);
	if (!TestFalse(TEXT("No direct class lookup in script text"), ViaHeader.Contains(TEXT("StaticClass"))) ||
		!Build(*NamedObject, ViaHeader)) return false;
	TStrongObjectPtr<UObject> Reader(NewObject<UObject>(GetTransientPackage(), NamedObject->GeneratedClass));
	TestEqual(TEXT("Template resolves the declaring class"), FromEvent(Reader.Get(), TEXT("LocalFromHeader")), NamedObject->GeneratedClass.Get());
	TestEqual(TEXT("The native name is still UObject"), FromEvent(Reader.Get(), TEXT("NativeFromHeader")), UObject::StaticClass());
	TestEqual(TEXT("Template resolves the direct parent"), FromEvent(Reader.Get(), TEXT("ParentFromHeader")), UObject::StaticClass());
	TestEqual(TEXT("Template resolves an imported actor"), FromEvent(Reader.Get(), TEXT("OtherFromHeader")), Actor->GeneratedClass.Get());
	return true;
}
#endif
