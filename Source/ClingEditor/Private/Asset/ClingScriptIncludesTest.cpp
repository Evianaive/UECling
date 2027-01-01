#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptIncludes.h"
#include "Asset/ClingScriptCatalog.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingCppEditorHost.h"
#include "Asset/ClingScriptStruct.h"
#include "Asset/ClingTypedScriptAsset.h"
#include "Asset/ClingTypedScriptEditor.h"
#include "ClingCommandExecutor.h"
#include "ClingConsoleAssist.h"
#include "ClingEditorSetting.h"
#include "ClingFileScriptWorkspace.h"
#include "ClingRuntime.h"
#include "Editor.h"
#include "Framework/Application/SlateApplication.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/ScopeExit.h"
#include "OutputLogModule.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "Templates/UnrealTemplate.h"
#include "Widgets/Input/SMultiLineEditableTextBox.h"
#include "Widgets/SWindow.h"
#include "Widgets/Text/SMultiLineEditableText.h"

#if ENGINE_MAJOR_VERSION == 5 && ENGINE_MINOR_VERSION >= 5
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingConsoleAssistTest, "UECling.Integration.ConsoleAssist",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingConsoleAssistTest::RunTest(const FString&)
{
	if (!FApp::IsUnattended()) return true;
	FClingCommandExecutor Console;
	TGuardValue<bool> AutoInclude(GetMutableDefault<UClingEditorSetting>()->bConsoleAutoInclude, true);
	const auto Suggest = [&Console](const TCHAR* Source)
	{
		TArray<FConsoleSuggestion> Results;
		Console.GetSuggestedCompletions(Source, Results);
		return Results;
	};
	const auto Offers = [&Suggest](const TCHAR* Source, const TCHAR* Code, const TCHAR* Hint = TEXT(""))
	{
		return Suggest(Source).ContainsByPredicate([&](const auto& Row)
		{
			return Row.Name.Equals(Code, ESearchCase::CaseSensitive) && (!*Hint || Row.Help.Contains(Hint));
		});
	};
	ClingConsoleAssist::Commit(FString());
	ON_SCOPE_EXIT { ClingConsoleAssist::Commit(FString()); };
	TestTrue(TEXT("UHT type and header"), Offers(TEXT("UUserWidg"), TEXT("#include \"Blueprint/UserWidget.h\"\nUUserWidget"), TEXT("Blueprint/UserWidget.h")));
	TestTrue(TEXT("Accepting a static member also inserts its header"),
		Offers(TEXT("FPaths::ProjectD"), TEXT("#include \"Misc/Paths.h\"\nFPaths::ProjectDir()"), TEXT("FString ProjectDir()")));
	TestTrue(TEXT("Suggestions open on the operator alone"), Offers(TEXT("FPaths::"), TEXT("#include \"Misc/Paths.h\"\nFPaths::ProjectDir()")));
	TestTrue(TEXT("Place the caret before the first input"), Offers(TEXT("FPaths::FileEx"), TEXT("#include \"Misc/Paths.h\"\nFPaths::FileExists(")));
	TestTrue(TEXT("Do not duplicate an explicit header"), Offers(TEXT("#include <Misc/Paths.h>\nFPaths::ProjectD"),
		TEXT("#include <Misc/Paths.h>\nFPaths::ProjectDir()")));
	TestTrue(TEXT("Call hint keeps the input intact"), Offers(TEXT("FPaths::FileExists("),
		TEXT("FPaths::FileExists("), TEXT("Parameter: const FString& InPath")));
	TestTrue(TEXT("Preserve multiline prefix and get reflected method"),
		Offers(TEXT("AActor* Target = nullptr;\nTarget->SetActorTickEn"), TEXT("#include \"GameFramework/Actor.h\"\nAActor* Target = nullptr;\nTarget->SetActorTickEnabled("), TEXT("bool")));
	TestTrue(TEXT("No accidental completion inside comments, literals or conditional blocks"),
		Suggest(TEXT("// FPaths::Proj")).IsEmpty() && Suggest(TEXT("\"UUserWidg")).IsEmpty() &&
		Suggest(TEXT("#if 0\nFPaths::Proj")).IsEmpty());
	TestTrue(TEXT("No implicit .run, reset or unrelated class completions"),
		Suggest(TEXT(".run ")).IsEmpty() && Suggest(TEXT(".r")).IsEmpty() && Suggest(TEXT("Unknown->GetAct")).IsEmpty());
	ClingConsoleAssist::Commit(TEXT("AActor* Guide = nullptr; FString Caption; int32 SumPoints(int32 A, int32 B) { AActor* Hidden; return A+B; }"));
	TestTrue(TEXT("Names from the same session"), Offers(TEXT("Gui"), TEXT("Guide"), TEXT("AActor* Guide")));
	TestTrue(TEXT("Member of a prior pointer"), Offers(TEXT("Guide->GetActorLoc"), TEXT("Guide->GetActorLocation()")));
	TestTrue(TEXT("Dot receiver from a prior command"), Offers(TEXT("Caption.Le"), TEXT("Caption.Len()")));
	TestTrue(TEXT("Dot without a prefix offers string methods"), Offers(TEXT("Caption."), TEXT("Caption.Len()")));
	FClingScriptCatalog ActorCatalog;
	ActorCatalog.RefreshConsole();
	const auto All = ActorCatalog.Suggest(TEXT("AActor* Guide = nullptr; Guide->"), TEXT("Guide->"),
		FClingScriptDocument(), false, FString());
	const int32 Index = All.IndexOfByPredicate([](const auto& Item) { return Item->Insert == TEXT("GetActorLocation()"); });
	const auto Rows = Suggest(TEXT("Guide->"));
	const int32 Shown = Rows.IndexOfByPredicate([](const auto& Item) { return Item.Name == TEXT("Guide->GetActorLocation()"); });
	AddInfo(FString::Printf(TEXT("Actor catalog=%d location_index=%d console=%d visible_index=%d"), All.Num(), Index, Rows.Num(), Shown));
	TestTrue(TEXT("Common C++ methods survive the native receiver limit"), Index != INDEX_NONE && Shown != INDEX_NONE &&
		Rows.Num() <= 40 && Offers(TEXT("Guide->"), TEXT("Guide->GetActorRotation()")));
	TestTrue(TEXT("Filtering still reaches reflected methods"), Offers(TEXT("Guide->SetActorTickEn"), TEXT("Guide->SetActorTickEnabled(")));
	TestTrue(TEXT("Correct active parameter across nested calls"), Offers(TEXT("SumPoints(FMath::Max(1, 2), "),
		TEXT("SumPoints(FMath::Max(1, 2), "), TEXT("Parameter: int32 B")));
	TestTrue(TEXT("No locals or mismatched receiver operators"),
		Suggest(TEXT("Hidden->GetActorL")).IsEmpty() && Suggest(TEXT("Guide.GetActorL")).IsEmpty());
	GetMutableDefault<UClingEditorSetting>()->bConsoleAutoInclude = false;
	TestTrue(TEXT("Independent of the automatic include preference"),
		Offers(TEXT("Caption.IsEm"), TEXT("Caption.IsEmpty()")) && Offers(TEXT("FPaths::ProjectD"), TEXT("FPaths::ProjectDir()")) &&
		Suggest(TEXT("FPaths::ProjectDir();")).IsEmpty());
	TestTrue(TEXT("Bound the native type list"), Suggest(TEXT("UAc")).Num() <= 40);
	ClingConsoleAssist::Commit(FString());
	TestTrue(TEXT("Reset clears the receivers and functions"),
		Suggest(TEXT("Guide->GetActorL")).IsEmpty() && Suggest(TEXT("SumPoin")).IsEmpty());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingConsoleInputTest, "UECling.Integration.ConsoleInput",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingConsoleInputTest::RunTest(const FString&)
{
	if (!FApp::IsUnattended() || !FParse::Param(FCommandLine::Get(), TEXT("UEClingTestConsoleInput")))
	{
		AddInfo(TEXT("Use -UEClingTestConsoleInput with the Cling executor selected in an isolated Editor."));
		return true;
	}
	TGuardValue<bool> AutoInclude(GetMutableDefault<UClingEditorSetting>()->bConsoleAutoInclude, true);
	auto& App = FSlateApplication::Get();
	TSharedPtr<SWidget> Previous = App.GetKeyboardFocusedWidget();
	auto Executions = MakeShared<int32>(0);
	UE::OutputLog::FConsoleInputBoxCreationParams Params;
	Params.OnInterceptConsoleCommand.BindLambda([Executions](const FName&, const FString&) { ++*Executions; return true; });
	auto Input = FOutputLogModule::Get().MakeConsoleInputBox(Params);
	if (!TestTrue(TEXT("Stock Output Log controls"), Input.ConsoleInputBox && Input.ExposedEditableTextBox)) return false;
	auto Window = SNew(SWindow).Title(FText::FromString(TEXT("Cling console input test")))
		.ClientSize(FVector2D(800, 140))[Input.ConsoleInputBox.ToSharedRef()];
	App.AddWindow(Window);
	ON_SCOPE_EXIT
	{
		Input.ExposedEditableTextBox->SetText(FText::GetEmpty());
		if (Previous) App.SetKeyboardFocus(Previous, EFocusCause::SetDirectly);
		Window->RequestDestroyWindow();
	};
	App.SetKeyboardFocus(Input.ExposedEditableTextBox, EFocusCause::SetDirectly);
	if (!TestTrue(TEXT("Focus in the Output Log input"), Input.ConsoleInputBox->HasFocusedDescendants())) return false;
	Input.ExposedEditableTextBox->SetText(FText::FromString(TEXT("FPaths::ProjectD")));
	const FKeyEvent Tab(EKeys::Tab, FModifierKeysState(), 0, false, 0, 0);
	const bool bHandled = App.ProcessKeyDownEvent(Tab);
	App.ProcessKeyUpEvent(Tab);
	const FString Code = Input.ExposedEditableTextBox->GetText().ToString();
	AddInfo(FString::Printf(TEXT("Output Log Tab handled=%d submissions=%d text=%s"), bHandled, *Executions, *Code));
	TestTrue(TEXT("Tab handled by the input"), bHandled);
	TestEqual(TEXT("Real Tab accepts the method and header"), Code, FString(TEXT("#include \"Misc/Paths.h\"\nFPaths::ProjectDir()")));
	TestEqual(TEXT("Tab must not execute the command"), *Executions, 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingConsoleTest, "UECling.Integration.ConsoleIncludes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingConsoleTest::RunTest(const FString&)
{
	using namespace ClingTypedScriptAssets;
	TGuardValue<bool> AutoInclude(GetMutableDefault<UClingEditorSetting>()->bConsoleAutoInclude, true);
	FClingCommandExecutor Executor;
	auto Suggest = [&Executor](const TCHAR* Input)
	{
		TArray<FConsoleSuggestion> Suggestions;
		Executor.GetSuggestedCompletions(Input, Suggestions);
		return Suggestions.Num() == 1 ? Suggestions[0].Name : FString();
	};
	const TCHAR* Query = TEXT("TArray<int> A; TArray<int> B; FPaths::ProjectDir();");
	const FString Expanded = Suggest(Query);
	TestEqual(TEXT("Show the exact command and deduplicate headers"), Expanded,
		FString(TEXT("#include \"Containers/Array.h\"\n#include \"Misc/Paths.h\"\n")) + Query);
	TestTrue(TEXT("Tab then Enter is idempotent"), Suggest(*Expanded).IsEmpty());
	TestTrue(TEXT("Explicit includes win"), Suggest(TEXT("#include <Misc/Paths.h>\r\nFPaths::ProjectDir();")).IsEmpty());
	TestTrue(TEXT("Reset needs no header"), Suggest(TEXT(".r")).IsEmpty());
	TestTrue(TEXT("Ignore strings and comments"), Suggest(TEXT("TEXT(\"FPaths::ProjectDir()\"); // TArray<int> A;")).IsEmpty());
	TestTrue(TEXT("Avoid conditional code"), Suggest(TEXT("#if X\nTArray<int> A;\n#endif\n")).IsEmpty());
	TestTrue(TEXT("Do not guess qualified types"), Suggest(TEXT("Other::FPaths::ProjectDir();")).IsEmpty());
	TestTrue(TEXT("C++ names are case-sensitive"), Suggest(TEXT("Fpaths::ProjectDir();")).IsEmpty());
	TestTrue(TEXT("Ignore a forward declaration"), Suggest(TEXT("class FPaths; FPaths* Ptr;")).IsEmpty());
	TestEqual(TEXT("Size queries are type uses"), FindConsoleIncludes(TEXT("sizeof(FPaths) + alignof(FPaths)")).Count, 1);
	TestEqual(TEXT("Slate works without a reflected declaration"), Suggest(TEXT("FSlateApplication::IsInitialized();")),
		FString(TEXT("#include \"Framework/Application/SlateApplication.h\"\nFSlateApplication::IsInitialized();")));
	{
		TGuardValue<bool> Disabled(GetMutableDefault<UClingEditorSetting>()->bConsoleAutoInclude, false);
		TestTrue(TEXT("Disable per user"), Suggest(Query).IsEmpty());
	}
	// This part writes the disposable project's console history and resets its session.
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestConsole"))) return true;
	const FString Command = TEXT("int ClingConsoleAnswer() { return GetDefault<UUserWidget>()->GetWidgetFromName(NAME_None) == nullptr ? 42 : -1; }");
	if (!TestEqual(TEXT("Public UHT header from the active target"), Suggest(*Command),
		FString(TEXT("#include \"Blueprint/UserWidget.h\"\n")) + Command)) return false;
	const double PreviewStart = FPlatformTime::Seconds();
	int32 ExpandedCount = 0;
	for (int32 N = 0; N < 100; ++N)
	{
		if (!Suggest(*Command).IsEmpty()) ++ExpandedCount;
	}
	const double PreviewMs = (FPlatformTime::Seconds() - PreviewStart) * 1000.;
	TestEqual(TEXT("Warm previews keep finding the same header"), ExpandedCount, 100);
	AddInfo(FString::Printf(TEXT("Cling console 100 cached-index previews in %.3f ms"), PreviewMs));
	const double Deadline = FPlatformTime::Seconds() + 300.0;
	AddCommand(new FFunctionLatentCommand([this, Deadline, Command, Submitted = 0.0, Polls = 0, bReset = false]() mutable
	{
		FClingRuntimeModule& Runtime = FClingRuntimeModule::Get();
		if (Submitted != 0.0)
		{
			if (FPlatformTime::Seconds() > Deadline)
			{
				Runtime.RestartConsoleInterpreter();
				AddError(TEXT("Timed out waiting for the console."));
				return true;
			}
			if (bReset)
			{
				// Let the worker start, then cancel before either command can run.
				if (Polls++ == 0) return false;
				if (Polls == 2) FClingCommandExecutor().Exec(TEXT(".r"));
				return !Runtime.IsConsoleBusy();
			}
			if (Runtime.IsConsoleBusy())
			{
				++Polls;
				return false;
			}
			TestTrue(TEXT("The Editor ticked while the console was compiling"), Polls > 1);
			TArray<FConsoleSuggestion> Suggestions;
			FClingCommandExecutor().GetSuggestedCompletions(TEXT("ClingConsoleAns"), Suggestions);
			TestTrue(TEXT("Successful queued function reached the live shell index"),
				Suggestions.ContainsByPredicate([](const auto& Item) { return Item.Name == TEXT("ClingConsoleAnswer()"); }));
			AddInfo(FString::Printf(TEXT("Console completion %.3f s after submission, %d Editor polls"),
				FPlatformTime::Seconds() - Submitted, Polls));
			if (FParse::Param(FCommandLine::Get(), TEXT("UEClingTestConsoleCancel")))
			{
				bReset = true;
				Polls = 0;
				for (int32 Index = 0; Index < 2; ++Index)
				{
					Runtime.QueueConsoleInput(TEXT("UE_LOG(LogTemp, Error, TEXT(\"Cancelled console command ran\"));"));
				}
				return false;
			}
			Runtime.RestartConsoleInterpreter();
			return true;
		}
		const auto Status = ClingFileScripts::GetStatus();
		if (FParse::Param(FCommandLine::Get(), TEXT("UEClingTestUnified")) && Status.Phase != TEXT("active"))
		{
			if (FPlatformTime::Seconds() < Deadline && (Status.Phase == TEXT("queued") || Status.Phase == TEXT("building")))
				return false;
			AddError(Status.Message + TEXT(" ") + Status.LogPath);
			return true;
		}
		TGuardValue<bool> Enabled(GetMutableDefault<UClingEditorSetting>()->bConsoleAutoInclude, true);
		FClingCommandExecutor Console;
		Console.Exec(TEXT(".r"));
		Submitted = FPlatformTime::Seconds();
		Console.Exec(TEXT("UE_LOG(LogTemp, Display, TEXT(\"Cling type %s\"), *UUserWidget::StaticClass()->GetName());"));
		Console.Exec(*Command);
		TArray<FString> History;
		Console.GetExecHistory(History);
		TestTrue(TEXT("Enter keeps the original history"), !History.IsEmpty() && History.Last() == Command);
		Console.Exec(TEXT("UE_LOG(LogTemp, Display, TEXT(\"UECling console returned %d\"), ClingConsoleAnswer());"));
#if WITH_EDITORONLY_DATA
		// This ordinary class can have equal sizeof and an unequal member offset.
		FString SlateCheck = FString::Printf(TEXT(
			"static_assert(sizeof(FSlateApplication) == %u);\n"
			"static_assert(__builtin_offsetof(FSlateApplication, OnDragDropCheckOverride) == %u);\n"
			"UE_LOG(LogTemp, Display, TEXT(\"UECling Slate member offset %%d\"), "
			"int(__builtin_offsetof(FSlateApplication, OnDragDropCheckOverride)));"),
			uint32(sizeof(FSlateApplication)), uint32(STRUCT_OFFSET(FSlateApplication, OnDragDropCheckOverride)));
		TestTrue(TEXT("Non-reflected Slate type is expanded before submission"),
			FindConsoleIncludes(SlateCheck).Insert == TEXT("#include \"Framework/Application/SlateApplication.h\"\n"));
#if defined(_DLL) && !defined(_DEBUG)
		SlateCheck += TEXT("\n#if !defined(_MT) || !defined(_DLL)\n#error Expected the Editor DLL runtime\n#endif\n");
#endif
#ifdef _DISABLE_EXTENDED_ALIGNED_STORAGE
		SlateCheck += TEXT("\n#ifndef _DISABLE_EXTENDED_ALIGNED_STORAGE\n#error Missing target aligned storage policy\n#endif\n");
#endif
		Console.Exec(*SlateCheck);
#endif
		TestTrue(TEXT("The console returned with input still queued"), Runtime.IsConsoleBusy());
		AddInfo(FString::Printf(TEXT("Console submission took %.3f ms"), (FPlatformTime::Seconds() - Submitted) * 1000.0));
		return false;
	}));
	return true;
}
#endif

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
	TestEqual(TEXT("Type operand after punctuation"), Find(TEXT("sizeof(FBarHelper) + alignof(FBarHelper)")).Count, 1);
	TestEqual(TEXT("Removal adds nothing"), FindIncludes(Files, 0, TEXT("FBarHelper X;"), TEXT("int x;")).Count, 0);
	TArray<FString> CompletionTokens;
	TestTrue(TEXT("Completion owns its tokens after the temporary input goes away"),
		TokensBeforeCaret(TEXT("Foo::Bar()->Field"), CompletionTokens) &&
		FString::Join(CompletionTokens, TEXT("|")) == TEXT("Foo|::|Bar|(|)|->|Field"));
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
	const FString OriginalPath = Files[0].RelativePath;
	Files[0].RelativePath = TEXT("Scripts/Body.inl");
	TestEqual(TEXT("Leave context-dependent .inl bodies alone"), Find(TEXT("FBarHelper Local;")).Count, 0);
	Files[0].RelativePath = OriginalPath;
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

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptHelperFilesTest, "UECling.TypedScriptAssets.HelperFiles",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptHelperFilesTest::RunTest(const FString&)
{
	using namespace ClingTypedScriptAssets;
	const FString Folder = TEXT("Saved/UECling/Helpers-") + FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString Root = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / Folder);
	const FString Header = Folder / TEXT("Rules.hpp");
	const FString File = Folder / TEXT("Nested/Rules.inl");
	const FString Full = Root / TEXT("Nested/Rules.inl");
	const FString Generated = Root / TEXT("Rules.generated.h");
	ON_SCOPE_EXIT
	{
		IFileManager::Get().Delete(*Full, false);
		IFileManager::Get().Delete(*(Root / TEXT("Rules.hpp")), false);
		IFileManager::Get().Delete(*Generated, false);
		IFileManager::Get().DeleteDirectory(*(Root / TEXT("Nested")));
		IFileManager::Get().DeleteDirectory(*Root);
	};
	FText Error;
	TArray<FSource> Files;
	if (!TestTrue(TEXT("New header"), LoadSource(Header, Files.AddDefaulted_GetRef(), Error)) ||
		!TestTrue(TEXT("New template body"), LoadSource(File, Files.AddDefaulted_GetRef(), Error))) return false;
	Files[0].Text = TEXT("#pragma once\n");
	Files[1].Text = TEXT("template<class T> T Twice(T In) { return In + In; }\n");
	if (!TestTrue(TEXT("Save template helpers"), SaveSources(Files, Error)) ||
		!FFileHelper::SaveStringToFile(TEXT("// generated"), *Generated)) return false;
	const auto Found = FindScriptSourceFiles(Root);
	TestEqual(TEXT("Only user files"), Found.Num(), 2);
	TestTrue(TEXT("Nested inl"), Found.Contains(Full));
	TestFalse(TEXT("Generated code stays out"), Found.Contains(Generated));
	FSource Loaded;
	if (!TestTrue(TEXT("Reopen body"), LoadSource(File, Loaded, Error))) return false;
	TestEqual(TEXT("Read back text"), Loaded.Text, Files[1].Text);
	// A mirror can be read for navigation and includes, but only the
	// owning asset may change it, even if a paste replaces the whole buffer.
	TestFalse(TEXT("Handwritten helper remains editable"), Files[0].IsStructMirror());
	Files[0].Text = FString(UClingScriptStruct::HeaderMarker) + TEXT("fixture\n#pragma once\n");
	if (!TestTrue(TEXT("Asset stages mirror"), SaveSources(Files, Error, ESourceWriter::ScriptStruct))) return false;
	const FString Mirror = Files[0].Text;
	TestTrue(TEXT("Generated source is read-only"), Files[0].IsStructMirror());
	Files[0].Text = TEXT("// remove marker\n");
	TestFalse(TEXT("Editor cannot overwrite mirror"), SaveSources(Files, Error));
	TestTrue(TEXT("Mirror bytes kept"), LoadSource(Header, Loaded, Error) && Loaded.Text == Mirror);
	Files[0] = MoveTemp(Loaded);
	Files[1].Text += TEXT("// draft\n");
	if (!FFileHelper::SaveStringToFile(TEXT("// external"), *Full)) return false;
	TestFalse(TEXT("External edit wins"), SaveSources(Files, Error));
	TestTrue(TEXT("External change kept"), LoadSource(File, Loaded, Error) && Loaded.Text == TEXT("// external"));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptHelperEditorTest, "UECling.TypedScriptAssets.HelperEditor",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptHelperEditorTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("UEClingTestActorSources")))
	{
		AddInfo(TEXT("Use -UEClingTestActorSources with the ActorAndNative example in Scripts."));
		return true;
	}
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	TStrongObjectPtr<UClingTypedScriptAsset> Asset(NewObject<UClingTypedScriptAsset>(GetTransientPackage(), NAME_None, RF_Transient));
	Asset->HeaderPath = TEXT("Scripts/ScoreBoard.h");
	Asset->ImplementationPaths = {TEXT("Scripts/ScoreBoard.cpp")};
	if (!Editors->OpenEditorForAsset(Asset.Get(), EToolkitMode::Standalone, nullptr, false)) return false;
	auto* Instance = Editors->FindEditorForAsset(Asset.Get(), false);
	if (!Instance || Instance->GetEditorName() != TEXT("ClingTypedScriptEditor")) return false;
	auto& Ed = static_cast<FClingTypedScriptEditor*>(Instance)->GetSourcePane();
	ON_SCOPE_EXIT { Ed.ReloadSources(); Editors->CloseAllEditorsForAsset(Asset.Get()); };
	if (!TestTrue(TEXT("Automatic asset"), Ed.bAutomaticSources && Ed.SourceEditor.IsValid())) return false;
	const FString Helper = TEXT("Scripts/ScoreLedger.h");
	const FString Rules = TEXT("Scripts/ScoreRules.hpp");
	const FString Body = TEXT("Scripts/ScoreRules.inl");
	Ed.MakeFileMenu();
	TestEqual(TEXT("Menu leaves template unopened"), Ed.FindSource(Body), INDEX_NONE);
	Ed.OpenScriptFile(Helper);
	if (!TestTrue(TEXT("Plain C++ file"), Ed.SelectedSource != INDEX_NONE && Ed.SelectedSource == Ed.FindSource(Helper))) return false;
	TestTrue(TEXT("Ordinary class"), Ed.Sources[Ed.SelectedSource].Text.Contains(TEXT("class FScoreLedger")));
	Ed.OpenScriptFile(Rules);
	TestEqual(TEXT("Template header"), Ed.SelectedSource, Ed.FindSource(Rules));
	TestTrue(TEXT("Header accepts auto includes"), Ed.CanInsertIncludes());
	ClingFileScripts::FDiagnostic Item;
	Item.File = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir() / Body);
	Item.Line = 6;
	Item.Column = 5;
	Ed.GoToDiagnostic(Item);
	if (!TestTrue(TEXT("Open the .inl from diagnostics"), Ed.SelectedSource != INDEX_NONE && Ed.SelectedSource == Ed.FindSource(Body))) return false;
	TestEqual(TEXT("Physical line"), Ed.FileCaret().GetLineIndex(), 5);
	TestFalse(TEXT("Fragment skips auto includes"), Ed.CanInsertIncludes());
	const int32 Count = Ed.Sources.Num();
	Ed.SourceEditor->SetText(FText::FromString(Ed.SourceEditor->GetText().ToString() + TEXT("// edit\n")));
	Ed.OpenScriptFile(Helper);
	Ed.OpenScriptFile(Body);
	TestEqual(TEXT("Reuse helper buffer"), Ed.Sources.Num(), Count);
	TestTrue(TEXT("Keep unsaved work"), Ed.Sources[Ed.SelectedSource].Text.Contains(TEXT("// edit")));
	TestEqual(TEXT("No new build inputs in the asset"), Asset->ImplementationPaths.Num(), 1);
	TestEqual(TEXT("Other files stay external"), Ed.FindOrLoadSource(FPaths::GetProjectFilePath()), INDEX_NONE);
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
	auto& Ed = static_cast<FClingTypedScriptEditor*>(Instance)->GetSourcePane();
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
