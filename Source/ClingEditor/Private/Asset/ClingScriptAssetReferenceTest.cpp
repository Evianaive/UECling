// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "AssetRegistry/AssetRegistryModule.h"
#include "Asset/ClingCompletionPopup.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/SClingScriptViews.h"
#include "Asset/SClingMethodForm.h"
#include "DragAndDrop/AssetDragDropOp.h"
#include "Framework/Application/SlateApplication.h"
#include "GameFramework/Actor.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Widgets/SWindow.h"
#include "AssetToolsModule.h"
#include "Curves/CurveFloat.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "ClingCompileTrace.h"
#include "Editor.h"
#include "Engine/Blueprint.h"
#include "IAssetTools.h"
#include "K2Node_CallFunction.h"
#include "Kismet/KismetSystemLibrary.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/UnrealType.h"

namespace ClingReferenceTest
{
using namespace UE::AssetRegistry;

bool ValidRoot(const FString& Path)
{
	return FApp::IsUnattended() && Path.StartsWith(TEXT("/Game/ClingRefs_")) && FPackageName::IsValidLongPackageName(Path);
}

bool Unused(const FString& Package)
{
	return !FindPackage(nullptr, *Package) && !FPackageName::DoesPackageExist(Package);
}

bool Save(UObject* Asset)
{
	UPackage* Package = Asset->GetOutermost();
	const FString File = FPackageName::LongPackageNameToFilename(Package->GetName(), FPackageName::GetAssetPackageExtension());
	FSavePackageArgs Args;
	Args.TopLevelFlags = RF_Public | RF_Standalone;
	if (!UPackage::SavePackage(Package, Asset, *File, Args)) return false;
	FAssetRegistryModule::GetRegistry().ScanFilesSynchronous({File}, true);
	return true;
}

UCurveFloat* Curve(const FString& Path, float Value)
{
	if (!Unused(Path)) return nullptr;
	auto* Object = NewObject<UCurveFloat>(CreatePackage(*Path), FName(*FPackageName::GetShortName(Path)),
		RF_Public | RF_Standalone | RF_Transactional);
	Object->FloatCurve.AddKey(0.f, Value);
	FAssetRegistryModule::AssetCreated(Object);
	return Save(Object) ? Object : nullptr;
}

bool Edge(FName Source, FName Target, EDependencyQuery Kind)
{
	auto& Registry = FAssetRegistryModule::GetRegistry();
	TArray<FName> Dependencies, Referencers;
	Registry.GetDependencies(Source, Dependencies, EDependencyCategory::Package, Kind);
	Registry.GetReferencers(Target, Referencers, EDependencyCategory::Package, Kind);
	return Dependencies.Contains(Target) && Referencers.Contains(Source);
}

bool Move(UObject* Object, const FString& NewPath)
{
	if (!Object || !Unused(NewPath)) return false;
	auto& Tools = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get();
	const FAssetRenameData Rename(Object, FPackageName::GetLongPackagePath(NewPath), FPackageName::GetShortName(NewPath));
	return Tools.RenameAssets({Rename}) && Object->GetPackage()->GetName() == NewPath;
}

struct FCompileWatch
{
	UBlueprint& Owner;
	FDelegateHandle Pre, Post;
	int32 Started = 0, Finished = 0;

	explicit FCompileWatch(UBlueprint& InOwner) : Owner(InOwner)
	{
		Pre = GEditor->OnBlueprintPreCompile().AddLambda([this](UBlueprint* BP) { if (BP == &Owner) ++Started; });
		Post = Owner.OnCompiled().AddLambda([this](UBlueprint*) { ++Finished; });
	}
	~FCompileWatch()
	{
		GEditor->OnBlueprintPreCompile().Remove(Pre);
		Owner.OnCompiled().Remove(Post);
	}
	FString State() const
	{
		return FString::Printf(TEXT("pre=%d post=%d status=%d dirty=%d"), Started, Finished,
			int32(Owner.Status), int32(Owner.GetPackage()->IsDirty()));
	}
};
}

// A native control for the editor behavior. Never operate on user assets.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingBlueprintReferenceTest, "UECling.ScriptBlueprint.ReferenceControl",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FClingBlueprintReferenceTest::RunTest(const FString&)
{
	using namespace ClingReferenceTest;
	FString Root;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ClingRefControl="), Root))
	{
		AddInfo(TEXT("Use -ClingRefControl=/Game/ClingRefs_<fresh id> in an isolated project."));
		return true;
	}
	if (!ValidRoot(Root)) return false;
	FAssetRegistryModule::GetRegistry().WaitForCompletion();
	for (bool bSoft : {false, true})
	{
		const FString Folder = Root / (bSoft ? TEXT("Soft") : TEXT("Hard"));
		const FString Package = Folder / TEXT("BP_Control");
		if (!Unused(Package)) return false;
		TStrongObjectPtr<UCurveFloat> Target(Curve(Folder / TEXT("Before"), 31.f));
		if (!Target) return false;
		TStrongObjectPtr<UBlueprint> BP(FKismetEditorUtilities::CreateBlueprint(UObject::StaticClass(),
			CreatePackage(*Package), TEXT("BP_Control"), BPTYPE_Normal));
		if (!BP) return false;
		FAssetRegistryModule::AssetCreated(BP.Get());
		const FName Field(TEXT("CurveRef"));
		if (bSoft)
		{
			FEdGraphPinType Type;
			Type.PinCategory = UEdGraphSchema_K2::PC_SoftObject;
			Type.PinSubCategoryObject = UCurveFloat::StaticClass();
			if (!FBlueprintEditorUtils::AddMemberVariable(BP.Get(), Field, Type)) return false;
		}
		else
		{
			UEdGraph* Graph = FBlueprintEditorUtils::FindEventGraph(BP.Get());
			if (!Graph) return false;
			FGraphNodeCreator<UK2Node_CallFunction> Creator(*Graph);
			auto* Call = Creator.CreateNode();
			Call->SetFromFunction(UKismetSystemLibrary::StaticClass()->FindFunctionByName(TEXT("IsValid")));
			Creator.Finalize();
			UEdGraphPin* Pin = Call->FindPin(TEXT("Object"));
			if (!Pin) return false;
			Graph->GetSchema()->TrySetDefaultObject(*Pin, Target.Get());
			if (!TestTrue(TEXT("Hard reference is stored on a graph pin"), Pin->DefaultObject == Target.Get())) return false;
		}
		auto GetSoft = [&]() -> FSoftObjectPtr*
		{
			auto* Property = FindFProperty<FSoftObjectProperty>(BP->GeneratedClass, Field);
			return Property ? Property->ContainerPtrToValuePtr<FSoftObjectPtr>(BP->GeneratedClass->GetDefaultObject()) : nullptr;
		};
		FCompileWatch Watch(*BP);
		FKismetEditorUtilities::CompileBlueprint(BP.Get());
		if (!TestTrue(TEXT("Compile control event was observed"), Watch.Started && Watch.Finished)) return false;
		if (bSoft)
		{
			if (!GetSoft()) return false;
			*GetSoft() = FSoftObjectPtr(Target.Get());
			FBlueprintEditorUtils::MarkBlueprintAsModified(BP.Get());
			FKismetEditorUtilities::CompileBlueprint(BP.Get());
		}
		if (!Save(BP.Get())) return false;
		const FName Owner(*Package);
		const auto Kind = bSoft ? EDependencyQuery::Soft : EDependencyQuery::Hard;
		if (!TestTrue(TEXT("Saved control reference"), Edge(Owner, Target->GetPackage()->GetFName(), Kind))) return false;
		Watch.Started = Watch.Finished = 0;
		const FString Before = Watch.State();
		if (!TestTrue(TEXT("Move control asset"), Move(Target.Get(), Folder / TEXT("Moved/After")))) return false;
		const FString After = Watch.State();
		if (!Save(BP.Get())) return false;
		AddInfo(FString::Printf(TEXT("RefControl %s before[%s] move[%s] save[%s]"), bSoft ? TEXT("soft") : TEXT("pin"),
			*Before, *After, *Watch.State()));
		if (bSoft) TestTrue(TEXT("Soft default now points to new target"), GetSoft() && GetSoft()->ToSoftObjectPath() == FSoftObjectPath(Target.Get()));
		TestTrue(TEXT("Registry tracks moved target"), Edge(Owner, Target->GetPackage()->GetFName(), Kind));
	}
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptAssetReferenceTest, "UECling.ScriptBlueprint.AssetReferences",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FClingScriptAssetReferenceTest::RunTest(const FString&)
{
	using namespace ClingReferenceTest;
	FString Root;
	const bool bReopen = FParse::Value(FCommandLine::Get(), TEXT("ClingRefReopen="), Root);
	if (!bReopen && !FParse::Value(FCommandLine::Get(), TEXT("ClingRefCreate="), Root))
	{
		AddInfo(TEXT("Use -ClingRefCreate=/Game/ClingRefs_<id> and -ClingRefReopen=<same root> in separate editors."));
		return true;
	}
	if (!ValidRoot(Root) || !FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return false;
	auto& Registry = FAssetRegistryModule::GetRegistry();
	Registry.WaitForCompletion();
	const FString Package = Root / TEXT("BP_Consumer");
	const FName Source(*Package), Key(TEXT("Pulse"));
	const FString Original = Root / TEXT("A/Pulse");
	const FString Other = Root / TEXT("B/Pulse");
	const FString Moved = Root / TEXT("Moved/Sunset");
	const FSoftObjectPath Destination(Moved + TEXT(".Sunset"));
	const FName ClassKey(TEXT("BP_Beacon"));
	const FString Template = Root / TEXT("BP_Beacon");
	const FString NewTemplate = Root / TEXT("Moved/BP_Lantern");
	const FSoftObjectPath ClassDestination(NewTemplate + TEXT(".BP_Lantern_C"));
	auto VerifyValue = [this](UClingScriptBlueprint& Script, UObject* Existing, int32 Expected)
	{
		int32 Value = MIN_int32;
		return TestTrue(TEXT("Execute the compiled method"), Script.InvokeMethod(Existing, 0, Value)) &&
			TestEqual(TEXT("Current curve value"), Value, Expected);
	};
	FString Error;
	if (bReopen)
	{
		if (!TestTrue(TEXT("Saved soft link, before either asset opens"), Edge(Source, FName(*Moved), EDependencyQuery::Soft)) ||
			!TestNull(TEXT("Target starts unloaded"), Destination.ResolveObject()) ||
			!TestTrue(TEXT("Generated class soft link"), Edge(Source, FName(*NewTemplate), EDependencyQuery::Soft)) ||
			!TestNull(TEXT("Target class starts unloaded"), ClassDestination.ResolveObject())) return false;
		TStrongObjectPtr<UClingScriptBlueprint> Script(LoadObject<UClingScriptBlueprint>(nullptr, *(Package + TEXT(".BP_Consumer"))));
		if (!TestFalse(TEXT("Original curve package is no longer referenced"), Edge(Source, FName(*Other), EDependencyQuery::Soft)) ||
			!TestFalse(TEXT("Original class package is no longer referenced"), Edge(Source, FName(*Template), EDependencyQuery::Soft))) return false;
		if (!Script || !TestTrue(TEXT("Restored binding after move"), Script->ScriptAssets.Num() == 2 &&
			Script->ScriptAssets.Contains(ClassKey) && Script->ScriptAssets[ClassKey].Target == ClassDestination &&
			Script->ScriptAssets.Contains(Key) && Script->ScriptAssets[Key].Target == Destination)) return false;
		if (!FClingScriptDocument::RestoreAccepted(*Script, Error)) { AddError(Error); return false; }
		TStrongObjectPtr<UObject> Existing(NewObject<UObject>(GetTransientPackage(), Script->GeneratedClass));
		if (!TestNull(TEXT("Script and code restoration did not load the target"), Destination.ResolveObject()) ||
			!VerifyValue(*Script, Existing.Get(), -1)) return false;
		TStrongObjectPtr<UObject> Loaded(Destination.TryLoad());
		if (!Loaded || !TestNull(TEXT("The target class is still unloaded"), ClassDestination.ResolveObject()) ||
			!VerifyValue(*Script, Existing.Get(), -2)) return false;
		TStrongObjectPtr<UObject> LoadedClass(ClassDestination.TryLoad());
		if (!LoadedClass || !VerifyValue(*Script, Existing.Get(), 83)) return false;
		AddInfo(TEXT("ClingRef reopen cold=-1 curve=-2 both=83 reverse=1"));
		return true;
	}

	if (!Unused(Package)) return false;
	TStrongObjectPtr<UCurveFloat> A(Curve(Original, 37.f)), B(Curve(Other, 83.f));
	if (!A || !B || !Unused(Template)) return false;
	TStrongObjectPtr<UBlueprint> Beacon(FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(),
		CreatePackage(*Template), ClassKey, BPTYPE_Normal));
	if (!Beacon) return false;
	FAssetRegistryModule::AssetCreated(Beacon.Get());
	if (!Save(Beacon.Get())) return false;
	auto* Factory = UClingScriptBlueprintFactory::ForInlineDocument();
	Factory->ParentClass = UObject::StaticClass();
	TStrongObjectPtr<UClingScriptBlueprint> BP(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), CreatePackage(*Package), TEXT("BP_Consumer"),
		RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn)));
	if (!BP) return false;
	FAssetRegistryModule::AssetCreated(BP.Get());
	const FString Initial = BP->MethodDocument.Replace(TEXT("};"), TEXT(
		"UFUNCTION(BlueprintCallable)\nint32 Evaluate(int32 Value)\n{\n"
		"    auto Ref = ;\n"
		"    auto Kind = ;\n"
		"    const auto* Curve = Ref.Get();\n"
		"    if (Curve && !Kind.Get()) return -2;\n"
		"    return Curve ? int32(Curve->GetFloatValue(0.f)) : -1;\n}\n};"));
	FClingScriptDocument::SetDraft(*BP, Initial);
	const auto View = SNew(SClingScriptViews, BP.Get());
	auto Window = SNew(SWindow).ClientSize(FVector2D(1180, 720))[View];
	auto& Slate = FSlateApplication::Get();
	Slate.AddWindow(Window);
	ON_SCOPE_EXIT { Window->RequestDestroyWindow(); };
	View->ShowText();
	auto Drop = [&](const FAssetData& Data, const FString& Prefix, bool bShift)
	{
		if (!TestTrue(TEXT("An editable body has been selected"), View->CanInsertAsset())) return false;
		const auto Input = View->ActiveEditor()->GetTextWidget();
		Slate.ForceRedrawWindow(Window);
		Slate.ForceRedrawWindow(Window);
		const auto Info = Input->GetMetaData<FCppCompletionLayoutV1>();
		const auto Layout = Info ? Info->Layout.Pin() : nullptr;
		if (!TestTrue(TEXT("Editor has a live text layout"), Layout.IsValid())) return false;
		const SMultiLineEditableText& Widget = *Input;
		for (int32 Line = 0; Line < Widget.GetTextLineCount(); ++Line)
		{
			FString Contents;
			Input->GetTextLine(Line, Contents);
			const int32 At = Contents.Find(Prefix, ESearchCase::CaseSensitive);
			if (At == INDEX_NONE) continue;
			const FTextLocation Location(Line, At + Prefix.Len());
			// Slate's shaped run measures to the bottom of the glyph. Aim inside its row.
			const FVector2D Local = FVector2D(Layout->GetLocationAt(Location, true)) / Layout->GetScale() + FVector2D(1, -5);
			const auto Point = Input->GetCachedGeometry().LocalToAbsolute(Local);
			const FPointerEvent Mouse(0, Point, Point, TSet<FKey>(), EKeys::LeftMouseButton, 0.f,
				FModifierKeysState(bShift, false, false, false, false, false, false, false, false));
			FDragDropEvent Event(Mouse, FAssetDragDropOp::New(Data));
			const auto Where = View->AssetDropLocation(Event);
			if (!TestTrue(FString::Printf(TEXT("Drop expected %d:%d, got %d:%d"), Line, At + Prefix.Len(),
				Where.IsSet() ? Where->GetLineIndex() : -1, Where.IsSet() ? Where->GetOffset() : -1), Where.IsSet() && Where.GetValue() == Location)) return false;
			return TestTrue(TEXT("Asset drag over editable code"), View->OnDragOver(View->GetCachedGeometry(), Event).IsEventHandled()) &&
				TestTrue(TEXT("Drop on code"), View->OnDrop(View->GetCachedGeometry(), Event).IsEventHandled());
		}
		AddError(TEXT("Missing drop destination ") + Prefix);
		return false;
	};
	if (!Drop(FAssetData(A.Get()), TEXT("auto Ref = "), false)) return false;
	// Enter the other reference in the method-only editor.
	View->SyncEditorIncludes();
	if (!View->ReadDraft()) return false;
	View->ShowMembers();
	const FAssetData Blueprint = Registry.GetAssetByObjectPath(FSoftObjectPath(Beacon.Get()), true);
	if (!Drop(Blueprint, TEXT("auto Kind = "), false)) return false;
	const FString Draft = FClingScriptDocument::Read(*BP);
	AddInfo(TEXT("ClingRef draft ") + Draft);
	if (!TestTrue(TEXT("Typed reference, no path or implicit load"), BP->ScriptAssets.Num() == 2 &&
		BP->ScriptAssets.Contains(ClassKey) && BP->ScriptAssets[ClassKey].bGeneratedClass &&
		Draft.Contains(TEXT("ScriptClass<AActor>(TEXT(\"BP_Beacon\"))")) &&
		Draft.Contains(TEXT("ScriptAsset<UCurveFloat>(TEXT(\"Pulse\"))")) && !Draft.Contains(Root) &&
		!Draft.Contains(TEXT("LoadSynchronous")) && Draft.Contains(TEXT("Curves/CurveFloat.h")))) return false;
	if (!FClingScriptDocument::Compile(*BP, Error)) { AddError(Error); return false; }
	TStrongObjectPtr<UObject> Existing(NewObject<UObject>(GetTransientPackage(), BP->GeneratedClass));
	if (!VerifyValue(*BP, Existing.Get(), 37) || !Save(BP.Get())) return false;
	TestTrue(TEXT("Real bidirectional soft package dependency"), Edge(Source, FName(*Original), EDependencyQuery::Soft));
	TestFalse(TEXT("No hard dependency"), Edge(Source, FName(*Original), EDependencyQuery::Hard));
	TestTrue(TEXT("Blueprint as soft class"), Edge(Source, FName(*Template), EDependencyQuery::Soft));
	TestFalse(TEXT("Blueprint not hard linked"), Edge(Source, FName(*Template), EDependencyQuery::Hard));
	const auto Revision = BP->MethodRevision;
	const uint64 CompileCount = FClingCompileTrace::CatalogRevision();
	const UClass* Generated = BP->GeneratedClass;
	FCompileWatch Watch(*BP);
	View->OpenDocument();
	const auto Picker = View->MakeAssetMenu();
	View->FindAssetUse(Key);
	const auto At = View->Code->GetCursorLocation();
	FString Line;
	View->Code->GetTextWidget()->GetTextLine(At.GetLineIndex(), Line);
	if (!TestTrue(TEXT("Locate reference in the full source"), Line.Mid(At.GetOffset()).StartsWith(TEXT("\"Pulse\"")))) return false;
	View->SetAssetTarget(Blueprint, Key);
	if (!TestTrue(TEXT("Wrong picker type kept previous value"), BP->ScriptAssets[Key].Target == FSoftObjectPath(A.Get()))) return false;
	View->SetAssetTarget(FAssetData(), Key);
	if (!VerifyValue(*BP, Existing.Get(), -1)) return false;
	View->SetAssetTarget(FAssetData(B.Get()), Key);
	if (!VerifyValue(*BP, Existing.Get(), 83) || !Save(BP.Get())) return false;
	TestTrue(TEXT("Old target no longer referenced"), !Edge(Source, FName(*Original), EDependencyQuery::Soft));
	TestTrue(TEXT("Replacement is tracked"), Edge(Source, FName(*Other), EDependencyQuery::Soft));
	if (!Move(B.Get(), Moved) || !TestTrue(TEXT("UE automatically rewrites the binding"), BP->ScriptAssets[Key].Target == Destination) ||
		!Save(BP.Get()) || !VerifyValue(*BP, Existing.Get(), 83)) return false;
	if (!Move(Beacon.Get(), NewTemplate) ||
		!TestTrue(TEXT("Moved generated class path"), BP->ScriptAssets[ClassKey].Target == ClassDestination) ||
		!TestEqual(TEXT("Class picker presents the asset"), View->AssetPickerPath(ClassKey), Beacon->GetPathName()) ||
		!Save(BP.Get()) || !VerifyValue(*BP, Existing.Get(), 83)) return false;
	if (!TestTrue(TEXT("Moved soft target is indexed"), Edge(Source, FName(*Moved), EDependencyQuery::Soft)) ||
		!TestTrue(TEXT("Moved class is indexed"), Edge(Source, FName(*NewTemplate), EDependencyQuery::Soft)) ||
		!TestTrue(TEXT("No code or class changes"), BP->HasCompiledMethod() && FClingCompileTrace::CatalogRevision() == CompileCount && BP->MethodRevision == Revision &&
			BP->MethodDocument == Draft && !BP->bHasMethodDraft && BP->GeneratedClass == Generated && Watch.Started == 0 && Watch.Finished == 0))
		return false;
	AddInfo(TEXT("ClingRef same_instance=37/empty/83/83 revision=") + Revision.ToString() + TEXT(" ") + Watch.State());

	// A new selection reuses the moved asset's existing key.
	View->SetLevel(SClingScriptViews::ELevel::Worker);
	if (!TestTrue(TEXT("Generated code is read only"), !View->CanInsertAsset() && !View->InsertAsset(FAssetData(A.Get()), false))) return false;
	View->SetLevel(SClingScriptViews::ELevel::Source);
	View->ShowMembers();
	View->EditSignature(false);
	if (!TestTrue(TEXT("Signature editor opened"), View->MethodForm.IsValid() && !View->CanInsertAsset())) return false;
	View->MethodForm->SelectPage(2);
	if (!Drop(FAssetData(A.Get()), TEXT("auto Ref = "), true)) return false;
	const FString Body = View->ActiveEditor()->GetTextWidget()->GetText().ToString();
	if (!TestTrue(TEXT("Same-name draft binding and explicit load"), View->FormAssets.Contains(TEXT("Pulse_2")) &&
		Body.Contains(TEXT("ScriptAsset<UCurveFloat>(TEXT(\"Pulse_2\")).LoadSynchronous()")) &&
		BP->ScriptAssets.Num() == 2 && !BP->bHasMethodDraft)) return false;
	View->MethodForm->SelectPage(0);
	if (!TestFalse(TEXT("Cannot drop on a hidden body"), View->CanInsertAsset())) return false;
	View->CancelSignature();
	if (!TestTrue(TEXT("Cancel leaves no dependencies"), View->FormAssets.IsEmpty() && !BP->bHasMethodDraft)) return false;
	View->ShowText();
	if (!Drop(FAssetData(B.Get()), TEXT("auto Ref = "), false) ||
		!TestTrue(TEXT("Moved asset reused the same key"), BP->ScriptAssets.Num() == 2 &&
			BP->MethodDraft.Contains(TEXT("TEXT(\"Pulse\"))ScriptAsset")))) return false;
	FClingScriptDocument::DiscardDraft(*BP);
	View->OpenDocument();
	if (!Drop(FAssetData(A.Get()), TEXT("auto Ref = "), false) ||
		!TestTrue(TEXT("New same-name asset got a distinct key"), BP->ScriptAssets.Contains(TEXT("Pulse_2")))) return false;
	FClingScriptDocument::SetDraft(*BP, TEXT("UCLASS()"));
	if (!TestTrue(TEXT("Failed draft leaves live code and dependencies intact"),
		!FClingScriptDocument::Compile(*BP, Error) && !Error.IsEmpty() && BP->ScriptAssets.Num() == 3 &&
		BP->MethodRevision == Revision) || !VerifyValue(*BP, Existing.Get(), 83)) return false;
	FClingScriptDocument::DiscardDraft(*BP);
	if (!TestTrue(TEXT("Discard prunes draft-only keys"), BP->ScriptAssets.Num() == 2 && !BP->ScriptAssets.Contains(TEXT("Pulse_2"))) ||
		!VerifyValue(*BP, Existing.Get(), 83)) return false;

	// A second script in the same project can drop its last use without
	// changing the first. A raw path in a string is not a registry edge.
	const FString PeerPackage = Root / TEXT("BP_Peer");
	if (!Unused(PeerPackage)) return false;
	auto* PeerFactory = UClingScriptBlueprintFactory::ForInlineDocument();
	PeerFactory->ParentClass = UObject::StaticClass();
	TStrongObjectPtr<UClingScriptBlueprint> Peer(Cast<UClingScriptBlueprint>(PeerFactory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), CreatePackage(*PeerPackage), TEXT("BP_Peer"),
		RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn)));
	if (!Peer) return false;
	FAssetRegistryModule::AssetCreated(Peer.Get());
	Peer->ScriptAssets = BP->ScriptAssets;
	FClingScriptDocument::SetDraft(*Peer, Draft);
	Error.Reset();
	if (!FClingScriptDocument::Compile(*Peer, Error)) { AddError(Error); return false; }
	const FName PeerName(*PeerPackage);
	if (!Save(Peer.Get()) || !TestTrue(TEXT("Two scripts can reference one curve"), Edge(PeerName, FName(*Moved), EDependencyQuery::Soft))) return false;
	FClingScriptDocument PeerDoc;
	if (!FClingScriptDocument::Parse(*Peer, Draft, PeerDoc, Error) || !PeerDoc.Find(TEXT("Evaluate"))) return false;
	const FString Literal = TEXT("\n    const TCHAR* Path = TEXT(\"") + Destination.ToString() + TEXT("\");\n    return Path[0];\n");
	FClingScriptDocument::SetDraft(*Peer, PeerDoc.Replace(*PeerDoc.Find(TEXT("Evaluate")), Literal));
	if (!FClingScriptDocument::Compile(*Peer, Error)) { AddError(Error); return false; }
	if (!Save(Peer.Get()) || !TestTrue(TEXT("Last use pruned without breaking other script"), Peer->ScriptAssets.IsEmpty() &&
		!Edge(PeerName, FName(*Moved), EDependencyQuery::Soft) && Edge(Source, FName(*Moved), EDependencyQuery::Soft))) return false;
	AddInfo(TEXT("ClingRef read_only=1 shift=1 cancel=1 reuse=1 collision=1 failed_draft_held=1 prune=1 literal_edge=0"));
	return !HasAnyErrors();
}

// Run in a separate unattended Editor after saving the fixtures. Do not
// query the object until the Asset Registry and the load/compile probes are armed.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingReferenceColdTest, "UECling.ScriptBlueprint.ReferenceColdMove",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FClingReferenceColdTest::RunTest(const FString&)
{
	using namespace ClingReferenceTest;
	FString Root, Control;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ClingRefCold="), Root) ||
		!FParse::Value(FCommandLine::Get(), TEXT("ClingRefColdControl="), Control))
	{
		AddInfo(TEXT("Use -ClingRefCold=<created root> -ClingRefColdControl=<control root> in an isolated project."));
		return true;
	}
	if (!ValidRoot(Root) || !ValidRoot(Control)) return false;
	FAssetRegistryModule::GetRegistry().WaitForCompletion();
	auto Measure = [&](const TCHAR* Case, const FString& Owner, const FString& Target, EDependencyQuery Kind)
	{
		const FName Source(*Owner);
		if (!TestTrue(TEXT("On-disk dependency before moving"), Edge(Source, FName(*Target), Kind)) ||
			!TestNull(TEXT("Owner begins unopened"), FindPackage(nullptr, *Owner))) return false;
		int32 Loads = 0, Started = 0, DuringLoad = 0, AnyPost = 0;
		TWeakObjectPtr<UClingScriptBlueprint> Script;
		const uint64 Before = FClingCompileTrace::CatalogRevision();
		const auto Load = FCoreUObjectDelegates::OnAssetLoaded.AddLambda([&](UObject* Object)
		{
			if (Object && Object->IsA<UBlueprint>() && Object->GetPackage()->GetFName() == Source)
			{
				++Loads;
				Script = Cast<UClingScriptBlueprint>(Object);
			}
		});
		const auto Pre = GEditor->OnBlueprintPreCompile().AddLambda([&](UBlueprint* BP)
		{
			if (BP && BP->GetPackage()->GetFName() == Source)
			{
				++Started;
				if (BP->bIsRegeneratingOnLoad) ++DuringLoad;
			}
		});
		const auto Post = GEditor->OnBlueprintCompiled().AddLambda([&]() { ++AnyPost; });
		ON_SCOPE_EXIT
		{
			GEditor->OnBlueprintCompiled().Remove(Post);
			GEditor->OnBlueprintPreCompile().Remove(Pre);
			FCoreUObjectDelegates::OnAssetLoaded.Remove(Load);
		};
		const FString Path = Target + TEXT(".") + FPackageName::GetShortName(Target);
		const FString Next = FPackageName::GetLongPackagePath(Target) / TEXT("ColdMove");
		TStrongObjectPtr<UCurveFloat> Object(LoadObject<UCurveFloat>(nullptr, *Path));
		if (!Object || !TestTrue(TEXT("Loading the curve alone did not load the owner"), !Loads && !Started)) return false;
		if (!TestTrue(TEXT("Move the target of the closed fixture"), Move(Object.Get(), Next))) return false;
		// The editor just resaved both packages. A query on the same tick can
		// still see the graph before the DirectoryWatcher delivers the events.
		FAssetRegistryModule::GetRegistry().ScanFilesSynchronous({
			FPackageName::LongPackageNameToFilename(Owner, FPackageName::GetAssetPackageExtension()),
			FPackageName::LongPackageNameToFilename(Next, FPackageName::GetAssetPackageExtension())}, true);
		const bool bNewEdge = Edge(Source, FName(*Next), Kind);
		const bool bRedirector = FAssetRegistryModule::GetRegistry().GetAssetByObjectPath(FSoftObjectPath(Path), true).IsRedirector();
		const bool bCompileChanged = FClingCompileTrace::CatalogRevision() != Before;
		const bool bCompiledMethod = Script.IsValid() && Script->HasCompiledMethod();
		AddInfo(FString::Printf(TEXT("ClingRef cold_move=%s owner_loaded=%d pre=%d regenerating=%d global_post=%d timeline_changed=%d active_method=%d direct=%d redirector=%d"),
			Case, Loads, Started, DuringLoad, AnyPost, bCompileChanged, bCompiledMethod, bNewEdge, bRedirector));
		return TestTrue(TEXT("Moving a dependency did not start script compilation"), !bCompileChanged && !bCompiledMethod) &&
			TestTrue(TEXT("Moved edge or a redirector"), bNewEdge || bRedirector);
	};
	return Measure(TEXT("pin"), Control / TEXT("Hard/BP_Control"), Control / TEXT("Hard/Moved/After"), EDependencyQuery::Hard) &&
		Measure(TEXT("soft"), Control / TEXT("Soft/BP_Control"), Control / TEXT("Soft/Moved/After"), EDependencyQuery::Soft) &&
		Measure(TEXT("script"), Root / TEXT("BP_Consumer"), Root / TEXT("Moved/Sunset"), EDependencyQuery::Soft);
}
#endif
