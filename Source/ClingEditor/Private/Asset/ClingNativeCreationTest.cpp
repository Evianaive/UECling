#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Asset/ClingActorScriptEditor.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptIncludes.h"
#include "Asset/ClingTypedScriptEditor.h"
#include "Asset/ClingTypedScriptSource.h"
#include "AssetToolsModule.h"
#include "BlueprintEditorTabs.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingScriptBlueprint.h"
#include "GameFramework/Actor.h"
#include "Editor.h"
#include "Framework/Docking/TabManager.h"
#include "Misc/ScopeExit.h"
#include "SSubobjectEditor.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Widgets/Docking/SDockTab.h"
#include "UObject/Script.h"
#include "UObject/UnrealType.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "Misc/Paths.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"

namespace ClingNativeCreationTest
{
int32 Call(UObject* Instance, const TCHAR* Name = TEXT("NativeScore"))
{
	if (!Instance) return MIN_int32;
	UFunction* Method = Instance->FindFunction(Name);
	if (!Method || !Method->HasAllFunctionFlags(FUNC_Native | FUNC_BlueprintCallable) ||
		Method->NumParms != 1 || !CastField<FIntProperty>(Method->GetReturnProperty())) return MIN_int32;
	FEditorScriptExecutionGuard Guard;
	int32 Result = 0;
	Instance->ProcessEvent(Method, &Result);
	return Result;
}

bool Edit(FAutomationTestBase& Test, UClingScriptBlueprint& BP, const FString& Owner, const FString& Peer, bool bReopen)
{
	using namespace ClingTypedScriptAssets;
	if (bReopen)
	{
		return Test.TestEqual(TEXT("Updated implementation survives restart"),
			Call(NewObject<UObject>(GetTransientPackage(), BP.GeneratedClass)), 46);
	}
	TArray<FSource> Files;
	Files.SetNum(2);
	FText Error;
	const FString Header = BP.NativeScriptHeader;
	if (!LoadSource(Header, Files[0], Error) || !LoadSource(FPaths::ChangeExtension(Header, TEXT("cpp")), Files[1], Error))
	{
		Test.AddError(Error.ToString());
		return false;
	}
	// Call actual C++ from a template in the implementation file. The source
	// uses both headers and never explicitly calls its own StaticClass().
	Files[0].Text.ReplaceInline(TEXT("};"), TEXT("    UPROPERTY(EditAnywhere, BlueprintReadWrite, Category=\"Test\")\n")
		TEXT("    int32 Seed = 37;\n\n    UFUNCTION(BlueprintCallable, Category=\"Test\")\n    int32 NativeScore() const;\n};"));
	Files[1].Text += FString::Printf(TEXT("#include \"%s.h\"\n\n")
		TEXT("template<class T> static bool IsScriptOwner(const T* Value)\n{\n")
		TEXT("    const UObject* Root = Value;\n")
		TEXT("    using Parent = typename T::Super;\n")
		TEXT("    return Root->IsA(T::StaticClass()) && Parent::StaticClass() == UObject::StaticClass();\n}\n")
		TEXT("int32 U%s::NativeScore() const\n{\n")
		TEXT("    return IsScriptOwner(this) && Super::StaticClass() == UObject::StaticClass() &&\n")
		TEXT("           A%s::StaticClass()->IsChildOf(AActor::StaticClass()) ? Seed + 4 : -1;\n}\n"), *Peer, *Owner, *Peer);
	auto Apply = [&]
	{
		FString Detail;
		if (!SaveSources(Files, Error) || !ClingFileScripts::WaitForSavedBuild(Detail))
		{
			Test.AddError(Error.ToString() + TEXT(" ") + Detail);
			return false;
		}
		return true;
	};
	if (!Apply()) return false;
	TStrongObjectPtr<UObject> Live(NewObject<UObject>(GetTransientPackage(), BP.GeneratedClass));
	if (!Test.TestEqual(TEXT("Native this, Super, T::StaticClass and cross-script calls"), Call(Live.Get()), 41)) return false;
	UClass* Before = BP.ParentClass.Get();
	Files[1].Text.ReplaceInline(TEXT("Seed + 4"), TEXT("Seed + 9"));
	if (!Apply()) return false;
	Test.AddInfo(TEXT("NativeSBP UFUNCTION invoked on the same instance, expected 41 then 46"));
	return Test.TestTrue(TEXT("Body edit preserves owner class"), BP.ParentClass.Get() == Before && Live->GetClass() == BP.GeneratedClass) &&
		Test.TestEqual(TEXT("Live instance uses current implementation"), Call(Live.Get()), 46);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNativeCreationTest, "UECling.ScriptBlueprint.NativeCreate",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNativeCreationTest::RunTest(const FString& Parameters)
{
	using namespace ClingFileScripts;
	FString Suffix;
	if (!FParse::Value(FCommandLine::Get(), TEXT("ClingNativeCreate="), Suffix))
	{
		AddInfo(TEXT("Use -ClingNativeCreate=N and a dedicated NativeSBPN source root to create persistent test assets."));
		return true;
	}
	if (!FApp::IsUnattended() || !Suffix.IsNumeric() || Suffix.Len() > 9 ||
		SourceDirectory() != TEXT("NativeSBP") + Suffix || !FPaths::ValidatePath(Suffix))
	{
		AddError(TEXT("Use a disposable NativeSBP fixture."));
		return false;
	}
	const bool bReopen = FParse::Param(FCommandLine::Get(), TEXT("ClingNativeReopen"));
	const FString Folder = TEXT("/Game/NativeSBP") + Suffix;
	const FString Source = SourceDirectory() / TEXT("ScriptBlueprints");
	const FString First = TEXT("BP_ZOwner") + Suffix;
	const FString Second = TEXT("BP_AActor") + Suffix;
	const bool bSubclass = FParse::Param(FCommandLine::Get(), TEXT("ClingNativeSubclass"));
	const FString ChildName = First + TEXT("_Child");
	auto Create = [&](const FString& Name, UClass* Parent) -> UClingScriptBlueprint*
	{
		const FString Path = Folder / Name;
		if (bReopen) return LoadObject<UClingScriptBlueprint>(nullptr, *(Path + TEXT(".") + Name));
		if (FPackageName::DoesPackageExist(Path) || FindPackage(nullptr, *Path)) return nullptr;
		auto* Factory = Name == ChildName ? UClingScriptBlueprintFactory::ForNativeSubclass(Parent) :
			NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = Parent;
		return Cast<UClingScriptBlueprint>(FAssetToolsModule::GetModule().Get().CreateAsset(Name, Folder,
			UClingScriptBlueprint::StaticClass(), Factory));
	};
	auto Verify = [&](UClingScriptBlueprint* BP, const FString& Name, UClass* Base)
	{
		const FString Path = GetStartupPackage().ToString() + TEXT(".") + Name;
		UClass* Native = FindLatestClass(Path);
		if (!TestTrue(TEXT("Persistent Blueprint with a real parent"), BP && Native &&
			Native->HasAnyClassFlags(CLASS_Native) && Native->GetPathName() == Path && Native->GetSuperClass() == Base &&
			GetLatestReflection().SessionPackage.IsEmpty() && BP->ParentClass == Native && BP->GeneratedClass &&
			BP->GeneratedClass->GetSuperClass() == Native && BP->GeneratedClass->GetDefaultObject()->IsA(Native) &&
			BP->NativeScriptHeader == Source / (Name + TEXT(".h")) && !BP->bNativeMethod &&
			BP->MethodDocument.IsEmpty() && !BP->HasCompiledMethod())) return false;
		FText Error;
		ClingTypedScriptAssets::FSource Header, Body;
		if (!TestTrue(TEXT("Normal C++ declarations on disk"),
			ClingTypedScriptAssets::LoadSource(BP->NativeScriptHeader, Header, Error) &&
			ClingTypedScriptAssets::LoadSource(FPaths::ChangeExtension(BP->NativeScriptHeader, TEXT("cpp")), Body, Error) &&
			Header.bExists && Body.bExists && Header.Text.Contains(FString(TEXT("class ")) + Native->GetPrefixCPP() + Name + TEXT(" : public ") + Base->GetPrefixCPP() + Base->GetName()) &&
			Body.Text.Contains(TEXT("#include \"") + Name + TEXT(".h\"")))) return false;
		AddInfo(FString::Printf(TEXT("NativeSBP asset=%s class=%s parent=%s gen=%s"), *BP->GetPathName(), *Path,
			*Base->GetPathName(), *GetLatestReflection().Generation));
		if (bReopen) return true;
		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Public | RF_Standalone;
		const FString File = FPackageName::LongPackageNameToFilename(BP->GetOutermost()->GetName(), FPackageName::GetAssetPackageExtension());
		return TestTrue(TEXT("Saved configuration"), !FPaths::FileExists(File) && UPackage::SavePackage(BP->GetOutermost(), BP, *File, Args));
	};

	if (bReopen && !HasCanonicalTypes() && !EnsureStartupTypes())
	{
		AddError(GetStatus().Message);
		return false;
	}
	TStrongObjectPtr<UClingScriptBlueprint> One(Create(First, UObject::StaticClass()));
	if (!Verify(One.Get(), First, UObject::StaticClass())) return false;
	UClass* Original = One->ParentClass.Get();
	TStrongObjectPtr<UObject> Live(NewObject<UObject>(GetTransientPackage(), One->GeneratedClass));
	TStrongObjectPtr<UClingScriptBlueprint> Two(Create(Second, AActor::StaticClass()));
	if (!Verify(Two.Get(), Second, AActor::StaticClass())) return false;
	if (!TestTrue(TEXT("Existing class and instances survive append; Actor has SCS"), Two->SimpleConstructionScript &&
		One->ParentClass == Original && Live->GetClass() == One->GeneratedClass && Live->IsA(Original))) return false;
	const FString Generation = GetLatestReflection().Generation;
	TStrongObjectPtr<UClingScriptBlueprint> Variant(Create(TEXT("BP_Config") + Suffix, Original));
	if (!Verify(Variant.Get(), First, UObject::StaticClass()) ||
		!TestTrue(TEXT("Existing parent is reused"), Variant->ParentClass == Original && GetLatestReflection().Classes.Num() == (bReopen && bSubclass ? 3 : 2) &&
			GetLatestReflection().Generation == Generation)) return false;
	Live.Reset();
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingNativeViews")))
	{
		auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
		auto Check = [&](UClingScriptBlueprint* Asset, bool bActor)
		{
			if (!TestTrue(TEXT("Open native configuration"), Editors &&
				Editors->OpenEditorForAsset(Asset, EToolkitMode::Standalone, nullptr, false))) return false;
			ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(Asset); };
			auto* Host = Editors->FindEditorForAsset(Asset, false);
			const FName Kind = bActor ? TEXT("ClingActorScriptEditor") : TEXT("ClingTypedScriptEditor");
			if (!TestTrue(TEXT("Expected native editor"), Host && Host->GetEditorName() == Kind)) return false;
			FClingScriptSourcePane* Pane;
			if (bActor)
			{
				auto* Actor = static_cast<FClingActorScriptEditor*>(Host);
				const auto Tabs = Actor->GetTabManager();
				const auto Tree = Actor->GetSubobjectEditor();
				if (!TestTrue(TEXT("Native component tree, viewport and shared source"),
					!Actor->IsInlineScript() && Tree && Tree->GetBlueprint() == Asset && Tree->IsEditingAllowed() &&
					Actor->GetSubobjectViewport().IsValid() && Tabs && !Tabs->HasTabSpawner(FBlueprintEditorTabs::GraphEditorID) &&
					Tabs->TryInvokeTab(FBlueprintEditorTabs::SCSViewportID) &&
					Tabs->TryInvokeTab(FName(TEXT("ClingActorSharedSource"))))) return false;
				Pane = &Actor->GetSourcePane();
			}
			else Pane = &static_cast<FClingTypedScriptEditor*>(Host)->GetSourcePane();
			if (!TestTrue(TEXT("Both real C++ files are open"), Pane->NativeChild == Asset && Pane->Sources.Num() == 2 &&
				Pane->Sources[0].RelativePath == Asset->NativeScriptHeader &&
				Pane->Sources[1].RelativePath == FPaths::ChangeExtension(Asset->NativeScriptHeader, TEXT("cpp")))) return false;
			if (bActor)
			{
				const FString& Before = Pane->Sources[1].Text;
				const FString After = Before + TEXT("\nUClass* OwnerClass() { return U") + First + TEXT("::StaticClass(); }\n");
				const auto Edit = ClingTypedScriptAssets::FindIncludes(Pane->Sources, 1, Before, After, &Pane->ScriptHeaders);
				AddInfo(TEXT("NativeSBP auto include ") + Edit.Insert.TrimStartAndEnd().Replace(TEXT("\n"), TEXT(" ")));
				const FString Sibling = TEXT("#include \"") + First + TEXT(".h\"\n");
				const FString Engine = TEXT("#include \"UObject/Class.h\"\n");
				if (!TestEqual(TEXT("Only the authored sibling and UClass headers"), Edit.Insert, Sibling + Engine)) return false;
				const FString Deduced = Before + TEXT("\nauto OwnerClass() { return U") + First + TEXT("::StaticClass(); }\n");
				const auto Single = ClingTypedScriptAssets::FindIncludes(Pane->Sources, 1, Before, Deduced, &Pane->ScriptHeaders);
				if (!TestEqual(TEXT("A deduced return type only needs the sibling"), Single.Insert, Sibling)) return false;
			}
			return true;
		};
		if (!Check(One.Get(), false) || !Check(Two.Get(), true)) return false;
		// In this synchronous probe the very next statement can change the class layout.
		// Let UE finish the viewport resource requests before editing in the same frame.
		if (IsAsyncLoading())
		{
			AddInfo(TEXT("NativeSBP waiting for preview packages before synchronous test edit"));
			FlushAsyncLoading();
		}
	}
	if ((bSubclass || FParse::Param(FCommandLine::Get(), TEXT("ClingNativeEdit"))) &&
		!ClingNativeCreationTest::Edit(*this, *One, First, Second, bReopen)) return false;
	if (!bSubclass) return true;
	UClass* Base = One->ParentClass.Get();
	TStrongObjectPtr<UClingScriptBlueprint> Child(Create(ChildName, Base));
	if (!Verify(Child.Get(), ChildName, Base) ||
		!TestTrue(TEXT("Configuration is separate from the native parent"),
			Child->GeneratedClass->IsChildOf(Base) && !Child->GeneratedClass->IsChildOf(One->GeneratedClass))) return false;
	if (!bReopen)
	{
		TArray<ClingTypedScriptAssets::FSource> Files;
		Files.SetNum(2);
		FText Error;
		FString Detail;
		const FString& Header = Child->NativeScriptHeader;
		if (!ClingTypedScriptAssets::LoadSource(Header, Files[0], Error) ||
			!ClingTypedScriptAssets::LoadSource(FPaths::ChangeExtension(Header, TEXT("cpp")), Files[1], Error))
		{
			AddError(Error.ToString());
			return false;
		}
		Files[0].Text.ReplaceInline(TEXT("};"), TEXT("    UFUNCTION(BlueprintCallable, Category=\"Test\")\n    int32 ChildScore() const;\n};"));
		Files[1].Text += TEXT("int32 U") + ChildName + TEXT("::ChildScore() const\n{\n")
			TEXT("    Super* Other = NewObject<Super>(GetTransientPackage());\n")
			TEXT("    return Other && Other->GetClass() == Super::StaticClass() && Other->NativeScore() == 46\n")
			TEXT("        ? Super::NativeScore() + 7 : -1;\n}\n");
		if (!ClingTypedScriptAssets::SaveSources(Files, Error) || !WaitForSavedBuild(Detail))
		{
			AddError(Error.ToString() + TEXT(" ") + Detail);
			return false;
		}
	}
	UObject* Instance = NewObject<UObject>(GetTransientPackage(), Child->GeneratedClass);
	const int32 Inherited = ClingNativeCreationTest::Call(Instance);
	const int32 Derived = ClingNativeCreationTest::Call(Instance, TEXT("ChildScore"));
	AddInfo(FString::Printf(TEXT("NativeSBP inherited=%d derived=%d"), Inherited, Derived));
	return TestEqual(TEXT("Inherited UFUNCTION on child"), Inherited, 46) &&
		TestEqual(TEXT("C++ Super call from subclass"), Derived, 53);
}
#endif
