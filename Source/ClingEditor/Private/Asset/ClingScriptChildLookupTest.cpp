// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ClingScriptBlueprint.h"
#include "Curves/CurveFloat.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "UObject/AssetRegistryTagsContext.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingChildLookupTest, "UECling.ScriptBlueprint.ChildLookup",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingChildLookupTest::RunTest(const FString&)
{
	FString Root, Error;
	const bool bReload = FParse::Value(FCommandLine::Get(), TEXT("ClingChildLookupReload="), Root);
	if (!bReload && !FParse::Value(FCommandLine::Get(), TEXT("ClingChildLookupSave="), Root))
	{
		AddInfo(TEXT("Use -ClingChildLookupSave=/Game/ClingLookup_<id> and -ClingChildLookupReload=<same root> in separate Editors."));
		return true;
	}
	if (!Root.StartsWith(TEXT("/Game/ClingLookup_")) || !FPackageName::IsValidLongPackageName(Root)) return false;
	auto AddField = [&](UClingScriptBlueprint& BP, const FString& Name)
	{
		Error.Reset();
		FClingScriptDocument::SetDraft(BP, BP.MethodDocument.Replace(TEXT("};"),
			*(TEXT("UPROPERTY(EditAnywhere, BlueprintReadWrite)\nint32 ") + Name + TEXT(" = 5;\n};"))));
		return FClingScriptDocument::Compile(BP, Error);
	};
	if (!bReload)
	{
		auto Create = [&](const FString& Name, UClass* Parent, const FString& Field) -> UClingScriptBlueprint*
		{
			const FString Package = Root / Name;
			if (!Parent || FPackageName::DoesPackageExist(Package) || FindPackage(nullptr, *Package)) return nullptr;
			auto* Factory = UClingScriptBlueprintFactory::ForInlineDocument();
			Factory->ParentClass = Parent;
			auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
				CreatePackage(*Package), FName(*Name), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn));
			if (!BP) return nullptr;
			FAssetRegistryModule::AssetCreated(BP);
			if (!AddField(*BP, Field)) { AddError(Error); return nullptr; }
			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Public | RF_Standalone;
			const FString Path = FPackageName::LongPackageNameToFilename(Package, FPackageName::GetAssetPackageExtension());
			return UPackage::SavePackage(BP->GetPackage(), BP, *Path, Args) ? BP : nullptr;
		};
		const auto* Base = Create(TEXT("BP_Base"), UObject::StaticClass(), TEXT("BaseValue"));
		const auto* Middle = Base ? Create(TEXT("BP_Middle"), Base->GeneratedClass, TEXT("MiddleValue")) : nullptr;
		return TestTrue(TEXT("Save a chain and an independent script asset"), Middle &&
			Create(TEXT("BP_Leaf"), Middle->GeneratedClass, TEXT("LeafValue")) &&
			Create(TEXT("BP_Other"), UObject::StaticClass(), TEXT("OtherValue")));
	}

	IAssetRegistry& Registry = FModuleManager::LoadModuleChecked<FAssetRegistryModule>("AssetRegistry").Get();
	Registry.WaitForCompletion();
	auto Path = [&](const FString& Name) { return FSoftObjectPath(Root / (Name + TEXT(".") + Name)); };
	auto Open = [&](const FString& Name) { return LoadObject<UClingScriptBlueprint>(nullptr, *Path(Name).ToString()); };
	TStrongObjectPtr<UClingScriptBlueprint> Base(Open(TEXT("BP_Base")));
	const auto Middle = Registry.GetAssetByObjectPath(Path(TEXT("BP_Middle")), true);
	const auto Leaf = Registry.GetAssetByObjectPath(Path(TEXT("BP_Leaf")), true);
	const auto Other = Registry.GetAssetByObjectPath(Path(TEXT("BP_Other")), true);
	auto Cold = [&] { return !Middle.IsAssetLoaded() && !Leaf.IsAssetLoaded() && !Other.IsAssetLoaded(); };
	if (!TestTrue(TEXT("Only open the parent"), Base && Middle.IsValid() && Leaf.IsValid() && Other.IsValid() && Cold())) return false;

	// An unscoped registry query may visit every in-memory asset without
	// loading a single package. Observe the two effects separately.
	const FString ProbeName = TEXT("Curve_") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	TStrongObjectPtr<UCurveFloat> Probe(NewObject<UCurveFloat>(CreatePackage(*(Root / ProbeName)),
		FName(*ProbeName), RF_Public));
	int32 TagVisits = 0, ProbeVisits = 0, LoadedPackages = 0;
	auto& Tags = UObject::FAssetRegistryTag::OnGetExtraObjectTagsWithContext;
	const auto TagHandle = Tags.AddLambda([&](FAssetRegistryTagsContext Context)
	{
		if (IsInGameThread() && Context.GetCaller() == EAssetRegistryTagsCaller::AssetRegistryQuery)
		{
			++TagVisits;
			if (Context.GetObject() == Probe.Get()) ++ProbeVisits;
		}
	});
	const auto LoadHandle = FCoreUObjectDelegates::OnEndLoadPackage.AddLambda([&](const FEndLoadPackageContext& Context)
	{
		if (IsInGameThread()) LoadedPackages += Context.LoadedPackages.Num();
	});
	ON_SCOPE_EXIT
	{
		Tags.Remove(TagHandle);
		FCoreUObjectDelegates::OnEndLoadPackage.Remove(LoadHandle);
		Probe->ClearFlags(RF_Public);
	};
	if (!TestTrue(TEXT("The unrelated object is a registry-visible asset"), Probe->IsAsset())) return false;
	const FGuid Revision = Base->MethodRevision;
	auto Reject = [&](UClingScriptBlueprint& BP, const FString& Field, const FString& Child)
	{
		const bool bBlocked = !AddField(BP, Field) && Error.Contains(Field) && Error.Contains(Child);
		FClingScriptDocument::DiscardDraft(BP);
		return TestTrue(TEXT("Expected collision with ") + Child + TEXT(" for ") + Field + TEXT(". ") + Error, bBlocked);
	};
	const double Start = FPlatformTime::Seconds();
	if (!Reject(*Base, TEXT("MiddleValue"), TEXT("BP_Middle")) || !Reject(*Base, TEXT("LeafValue"), TEXT("BP_Leaf"))) return false;
	UE_LOG(LogTemp, Display, TEXT("ClingLookup conflicts=2 tag_callbacks=%d unrelated_curve=%d packages=%d elapsed_ms=%.3f"),
		TagVisits, ProbeVisits, LoadedPackages, 1000. * (FPlatformTime::Seconds() - Start));
	TestEqual(TEXT("Do not request tags from an unrelated in-memory asset"), ProbeVisits, 0);
	TestTrue(TEXT("Conflicts leave the assets cold and the published version intact"), Cold() && Base->MethodRevision == Revision);
	if (!AddField(*Base, TEXT("OtherValue"))) { AddError(Error); return false; }
	TestTrue(TEXT("Unrelated declarations are allowed without loading any fixture"), Cold());
	TestEqual(TEXT("Successful edit also skips unrelated assets"), ProbeVisits, 0);

	TStrongObjectPtr<UClingScriptBlueprint> LoadedMiddle(Open(TEXT("BP_Middle")));
	if (!LoadedMiddle || !TestFalse(TEXT("Grandchild still unopened"), Leaf.IsAssetLoaded())) return false;
	if (!Reject(*Base, TEXT("LeafValue"), TEXT("BP_Leaf"))) return false;
	if (!TestFalse(TEXT("Check through a loaded intermediate does not open its child"), Leaf.IsAssetLoaded())) return false;

	// Move the middle class without saving it. The saved parent edge is now
	// wrong, while its unopened leaf still has a valid parent tag.
	TStrongObjectPtr<UClingScriptBlueprint> NewBase(Open(TEXT("BP_Other")));
	if (!NewBase || !FClingScriptDocument::Reparent(*LoadedMiddle, NewBase->GeneratedClass, Error))
	{
		AddError(TEXT("Reparent middle script. ") + Error);
		return false;
	}
	if (!Reject(*NewBase, TEXT("LeafValue"), TEXT("BP_Leaf"))) return false;
	if (!AddField(*Base, TEXT("LeafValue"))) { AddError(TEXT("Stale parent edge. ") + Error); return false; }
	TestFalse(TEXT("Unsaved reparent preserves the unopened branch"), Leaf.IsAssetLoaded());
	return !HasAnyErrors();
}
#endif
