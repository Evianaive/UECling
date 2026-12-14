#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptIncludes.h"
#include "Asset/ClingCppEditorHost.h"
#include "Asset/ClingTypedScriptAsset.h"
#include "Asset/ClingTypedScriptEditor.h"
#include "Editor.h"
#include "HAL/FileManager.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/ScopeExit.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Widgets/Text/SMultiLineEditableText.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptIncludeTest, "UECling.TypedScriptAssets.IncludeRules",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptIncludeTest::RunTest(const FString&)
{
	using namespace ClingTypedScriptAssets;
	TArray<FSource> Files;
	Files.SetNum(3);
	Files[0].RelativePath = TEXT("Scripts/Foo.h");
	Files[1].RelativePath = TEXT("Scripts/Helpers/Bar.h");
	Files[1].Text = TEXT("struct FBarHelper {};");
	Files[2].RelativePath = TEXT("Scripts/Other.h");
	const FString Before = TEXT("#pragma once\n#include \"Object.h\"\n#include \"Foo.generated.h\"\n\nstruct FFoo {};\n");
	const auto Find = [&](const FString& Body) { return FindIncludes(Files, 0, Before, Before + Body); };
	const auto Edit = Find(TEXT("FBarHelper Bar; TArray<FBarHelper> Values;"));
	TestEqual(TEXT("Local header and template"), Edit.Count, 2);
	TestEqual(TEXT("Generated header stays last"), Edit.Offset, Before.Find(TEXT("#include \"Foo.generated.h\"")));
	TestTrue(TEXT("Path relative to current file"), Edit.Insert.Contains(TEXT("\"Helpers/Bar.h\"")));
	TestEqual(TEXT("Ignore strings, comments, macros and conditionals"),
		Find(TEXT("// FBarHelper Foo;\n/* FBarHelper Foo; */\n\"FBarHelper Foo;\"\nR\"x(FBarHelper Foo;)x\"\n")
			TEXT("#define A FBarHelper Foo;\n#if A\nFBarHelper Foo;\n#endif\n")).Count, 0);
	TestEqual(TEXT("Wait for token boundary"), Find(TEXT("FBarHelper")).Count, 0);
	TestEqual(TEXT("Skip qualified members"), Find(TEXT("P->FBarHelper(); P.FBarHelper(); Other::FBarHelper X;")).Count, 0);
	TestEqual(TEXT("Preserve a continued macro on Windows"), Find(TEXT("#define SAMPLE \\\r\nFBarHelper Value;\r\n")).Count, 0);
	TestEqual(TEXT("Recognize an unqualified base"), Find(TEXT("struct FDerived : FBarHelper {};")).Count, 1);
	TestEqual(TEXT("Respect forward declarations"), Find(TEXT("struct FBarHelper;\nFBarHelper* A;")).Count, 0);
	TestEqual(TEXT("Skip existing directives"), FindIncludes(Files, 0, TEXT(""), TEXT("#include <Helpers/Bar.h>\nFBarHelper B;")).Count, 0);
	TestEqual(TEXT("No change to pre-existing uses"), FindIncludes(Files, 0, TEXT("FBarHelper X;"), TEXT("FBarHelper Y;")).Count, 0);
	TestFalse(TEXT("Unsafe directives stay visible"), ReadIncludes(TEXT("#if A\n#include \"B.h\"\n#endif\n")).bSafe);
	const FString Comment = TEXT("// Copyright\n/* About this file\n */\n");
	TestEqual(TEXT("Preserve copyright before the include block"), ReadIncludes(Comment + Before).Count, 2);
	TestFalse(TEXT("Do not edit inside an open comment"), ReadIncludes(TEXT("/* comment\n")).bSafe);
	Files[2].Text = Files[1].Text;
	const auto Duplicate = Find(TEXT("FBarHelper Bar;"));
	TestTrue(TEXT("Ambiguity needs a human"), Duplicate.Count == 0 && Duplicate.Ambiguous == TEXT("FBarHelper"));
	const FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir()) /
		(TEXT("UECling/Index-") + FGuid::NewGuid().ToString(EGuidFormats::Digits));
	const FString Extra = Root / TEXT("Nested/Helper.hpp");
	if (!IFileManager::Get().MakeDirectory(*FPaths::GetPath(Extra), true)) return false;
	ON_SCOPE_EXIT
	{
		if (FPaths::FileExists(Extra)) IFileManager::Get().Delete(*Extra);
		IFileManager::Get().DeleteDirectory(*FPaths::GetPath(Extra));
		IFileManager::Get().DeleteDirectory(*Root);
	};
	if (!FFileHelper::SaveStringToFile(TEXT("struct FUnopenedType {};"), *Extra)) return false;
	Files[0].RelativePath = Root / TEXT("Test.cpp");
	FScriptHeaderIndex Index;
	Index.Scan(Root);
	const auto FromDisk = [&] { return FindIncludes(Files, 0, TEXT(""), TEXT("FUnopenedType X;"), &Index); };
	TestEqual(TEXT("Find unopened helper"), FromDisk().Insert, FString(TEXT("#include \"Nested/Helper.hpp\"\n")));
	if (!IFileManager::Get().Delete(*Extra)) return false;
	Index.Refresh(Extra);
	TestEqual(TEXT("Drop disappeared helpers"), FromDisk().Count, 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptIncludeEditorTest, "UECling.TypedScriptAssets.IncludeEditor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptIncludeEditorTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestIncludes")))
	{
		AddInfo(TEXT("Use -UEClingTestIncludes to exercise the actual asset editor."));
		return true;
	}
	const FString Name = TEXT("Test") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString Relative = TEXT("Saved/UECling/") + Name + TEXT(".h");
	const FString Path = FPaths::ProjectDir() / Relative;
	const FString Generated = TEXT("#include \"") + Name + TEXT(".generated.h\"\n\n");
	const FString Prefix = TEXT("#pragma once\n#include \"UObject/Object.h\"\n") + Generated;
	const FString Body = TEXT("struct FExample {};\n");
	if (!FFileHelper::SaveStringToFile(Prefix + Body, *Path)) return false;
	ON_SCOPE_EXIT { IFileManager::Get().Delete(*Path); };
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	TStrongObjectPtr<UClingTypedScriptAsset> Asset(NewObject<UClingTypedScriptAsset>(GetTransientPackage(), NAME_None, RF_Transient));
	Asset->HeaderPath = Relative;
	if (!Editors->OpenEditorForAsset(Asset.Get(), EToolkitMode::Standalone, nullptr, false)) return false;
	auto* Instance = Editors->FindEditorForAsset(Asset.Get(), false);
	if (!Instance || Instance->GetEditorName() != TEXT("ClingTypedScriptEditor")) return false;
	auto& Ed = *static_cast<FClingTypedScriptEditor*>(Instance);
	ON_SCOPE_EXIT { Ed.ReloadSources(); Editors->CloseAllEditorsForAsset(Asset.Get()); };
	const bool bHosted = FParse::Param(FCommandLine::Get(), TEXT("UEClingTestCppEditor"));
	if (!TestTrue(TEXT("Expected editor provider"), Ed.CppEditor.IsValid() == bHosted)) return false;
	AddInfo(bHosted ? TEXT("Using UECppEditor.Hosted.v1") : TEXT("Using the built-in Slate editor"));
	if (!TestTrue(TEXT("Visible body only"), Ed.SourceEditor && Ed.SourceEditor->GetText().ToString() == Body)) return false;
	const FString Draft = Body + TEXT("UUserWidget* Widget;\n");
	Ed.SourceEditor->SetText(FText::FromString(Draft));
	const FString Expected = Prefix.Replace(*Generated, *(TEXT("#include \"Blueprint/UserWidget.h\"\n") + Generated)) + Draft;
	if (!TestEqual(TEXT("UHT supplies the public UMG header while typing"), Ed.Sources[0].Text, Expected)) return false;
	FString File;
	TestTrue(TEXT("Draft still in memory"), FFileHelper::LoadFileToString(File, *Path) && File == Prefix + Body);
	TestEqual(TEXT("Still folded"), Ed.SourceEditor->GetText().ToString(), Draft);
	Ed.Navigate(FTextLocation(6, 2));
	TestEqual(TEXT("Jump to physical line"), Ed.SourceEditor->GetCursorLocation().GetLineIndex(), 1);
	Ed.ToggleIncludes();
	TestEqual(TEXT("Full source view"), Ed.SourceEditor->GetText().ToString(), Expected);
	TestEqual(TEXT("Preserve physical caret"), Ed.FileCaret().GetLineIndex(), 6);
	Ed.ToggleIncludes();
	if (!TestTrue(TEXT("Save full file"), Ed.SaveSourceEdits())) return false;
	FString Saved;
	if (!FFileHelper::LoadFileToString(Saved, *Path)) return false;
	Saved.ReplaceInline(TEXT("\r\n"), TEXT("\n"));
	TestEqual(TEXT("External editor sees complete includes"), Saved, Expected);
	Ed.Navigate(FTextLocation(2, 2));
	TestEqual(TEXT("Diagnostic in folded section expands it"), Ed.HiddenLines, 0);
	TestEqual(TEXT("Diagnostic points to the correct include"), Ed.FileCaret().GetLineIndex(), 2);
	Ed.ToggleIncludes();
	Ed.SourceEditor->SetText(FText::FromString(Expected + TEXT("// replacement\n")));
	TestEqual(TEXT("Whole-file paste does not duplicate folded headers"), Ed.Sources[0].Text, Expected + TEXT("// replacement\n"));
	Ed.ReloadSources();
	Ed.ExpandIncludes();
	Ed.SourceEditor->SetText(FText::FromString(Expected + TEXT("TSet<int32> Keys;\n")));
	Ed.ApplyPendingIncludes(0.0f);
	TestTrue(TEXT("Add an include in full view"), Ed.Sources[0].Text.Contains(TEXT("#include \"Containers/Set.h\"")));
	TestEqual(TEXT("Full view remains in sync"), Ed.SourceEditor->GetText().ToString(), Ed.Sources[0].Text);
	Ed.bAutoInclude = false;
	Ed.SourceEditor->SetText(FText::FromString(Ed.Sources[0].Text + TEXT("TMap<int32, int32> Map;\n")));
	TestFalse(TEXT("Respect disabled auto include"), Ed.Sources[0].Text.Contains(TEXT("#include \"Containers/Map.h\"")));
	return true;
}
#endif
