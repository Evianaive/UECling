// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0
#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingCppEditorHost.h"
#include "Asset/ClingCompletionPopup.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptCatalog.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingSlateSymbols.h"
#include "Asset/ClingViewTestUtils.h"
#include "Asset/SClingScriptViews.h"
#include "ClingScriptBlueprint.h"
#include "Framework/Application/SlateApplication.h"
#include "GameFramework/Actor.h"
#include "InputCoreTypes.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "UObject/StrongObjectPtr.h"
#include "Widgets/SWindow.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingSlateSymbolsTest, "UECling.ScriptBlueprint.SlateSymbols",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingSlateSymbolsTest::RunTest(const FString&)
{
	using namespace ClingTypedScriptAssets;
	FClingScriptCatalog Catalog;
	const FClingScriptDocument Doc;
	const auto Check = [&](const FString& Source, const TCHAR* Expected, const TCHAR* Header)
	{
		const auto Items = Catalog.Suggest(Source, Source, Doc, false, {});
		TestTrue(*Source, Items.Num() && Items[0]->Insert.Equals(Expected, ESearchCase::CaseSensitive) &&
			Items[0]->Symbol.Header == Header && !Items[0]->bInsideCall);
	};
	Check(TEXT("return SNe"), TEXT("SNew()"), TEXT("Widgets/DeclarativeSyntaxSupport.h"));
	Check(TEXT("SNEW"), TEXT("SNew()"), TEXT("Widgets/DeclarativeSyntaxSupport.h"));
	Check(TEXT("SAss"), TEXT("SAssignNew()"), TEXT("Widgets/DeclarativeSyntaxSupport.h"));
	Check(TEXT("SNew(SBu"), TEXT("SButton"), TEXT("Widgets/Input/SButton.h"));
	Check(TEXT("SAssignNew(Button, STextB"), TEXT("STextBlock"), TEXT("Widgets/Text/STextBlock.h"));
	for (const TCHAR* Negative : {TEXT("// SNe"), TEXT("\"SNe"), TEXT("/* SNe"), TEXT("#if 0\nSNe"),
		TEXT("Thing.SNe"), TEXT("Thing->SNe"), TEXT("Thing::SNe")})
	{
		const auto Items = Catalog.Suggest(Negative, Negative, Doc, false, {});
		TestFalse(Negative, Items.ContainsByPredicate([](const auto& Item) { return Item->Symbol.Name == TEXT("SNew"); }));
	}
	const FString Macro = TEXT("#include \"Widgets/DeclarativeSyntaxSupport.h\"\n");
	const FString Button = TEXT("#include \"Widgets/Input/SButton.h\"\n");
	const auto Includes = [&](const FString& Text) { return Catalog.Includes({}, Text).Insert; };
	TestEqual(TEXT("Exact public headers"), Includes(TEXT("return SNew(SButton);")), Macro + Button);
	TestEqual(TEXT("Already included"), Includes(Macro + Button + TEXT("SNew(SButton);")), FString());
	TestEqual(TEXT("Second argument"), Includes(TEXT("SAssignNew(Find(A, B), SButton, Arg)")), Macro + Button);
	TestEqual(TEXT("Nested widget calls keep independent argument positions"),
		Includes(TEXT("SAssignNew(Get(SAssignNew(Inner, SButton)), SBox)")),
		Macro + Button + TEXT("#include \"Widgets/Layout/SBox.h\"\n"));
	TestEqual(TEXT("Deduplicate sibling slots"), Includes(TEXT("SNew(SHorizontalBox)[SNew(SVerticalBox)]")),
		Macro + TEXT("#include \"Widgets/SBoxPanel.h\"\n"));
	TestEqual(TEXT("Not all calls are widget constructors"), Includes(TEXT("Get(SButton);")), FString());
	TestEqual(TEXT("No include for non-code"), Includes(TEXT("// SNew(SButton)\n\"SAssignNew(A, SBox)\"\n#if 0\nSNew(SBorder);\n#endif\n")), FString());
	for (const auto& Widget : ClingSlate::Widgets)
	{
		TestEqual(Widget.Name, FindPublicTypeHeader(Widget.Name), FString(Widget.Header));
	}
	return !HasAnyErrors();
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingSlateKeysTest, "UECling.ScriptBlueprint.SlateKeys",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingSlateKeysTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingSlateKeys")))
	{
		AddInfo(TEXT("Use -ClingSlateKeys -ClingScriptMethodTest to exercise the focused SBP method editor."));
		return true;
	}
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = AActor::StaticClass();
	auto Asset = MakeShared<TStrongObjectPtr<UClingScriptBlueprint>>(Cast<UClingScriptBlueprint>(
		Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(), GetTransientPackage(),
			MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), TEXT("BP_SlateInput")),
			RF_Transient | RF_Transactional, nullptr, GWarn)));
	if (!TestNotNull(TEXT("Test asset"), Asset->Get())) return false;
	const auto View = SNew(SClingScriptViews, Asset->Get());
	View->SwitchTo(SClingScriptViews::EView::Text);
	View->Code->SetText(INVTEXT("#include \"CoreMinimal.h\"\nUCLASS()\nclass AScript : public AActor\n{\n"
		"\tGENERATED_BODY()\npublic:\n\tvoid BuildPanel()\n\t{\n\t\t\n\t}\n};\n"));
	View->JumpTo(8, 2);
	View->SwitchTo(SClingScriptViews::EView::Members);
	if (!TestTrue(TEXT("Open a real C++ method"), View->Code && View->Selected == TEXT("BuildPanel"))) return false;
	FString Expected;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingExpectedCodeView="), Expected) &&
		!TestEqual(TEXT("Expected provider"), View->Code->GetHosted().IsValid(), Expected == TEXT("hosted"))) return false;
	const auto Window = SNew(SWindow).ClientSize(FVector2D(1100, 740))[View];
	FSlateApplication::Get().AddWindow(Window);
	const double Start = FPlatformTime::Seconds();
	AddCommand(new FFunctionLatentCommand([this, View, Window, Asset, Start, Step=0, Due=0.]() mutable
	{
		const double Now = FPlatformTime::Seconds();
		const auto Input = View->Code->GetTextWidget();
		const auto Host = View->Code->GetHosted();
		auto& Slate = FSlateApplication::Get();
		const auto Finish = [&]() { Window->RequestDestroyWindow(); return true; };
		const auto Text = [&]() { return Input->GetText().ToString().Replace(TEXT("\r"), TEXT("")); };
		const auto Key = [&](FKey K, bool bShift = false)
		{
			const FKeyEvent Event(K, FModifierKeysState(bShift, false, false, false, false, false, false, false, false), 0, false, 0, 0);
			Slate.ProcessKeyDownEvent(Event);
			Slate.ProcessKeyUpEvent(Event);
		};
		const auto Type = [&](const FString& Chars)
		{
			for (const TCHAR C : Chars) Slate.ProcessKeyCharEvent(FCharacterEvent(C, FModifierKeysState(), 0, false));
		};
		const auto Capture = [&](const TCHAR* Name)
		{
			FString Folder;
			if (FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), Folder))
				TestTrue(Name, ClingViewTest::Capture(View, Folder, Name));
		};
		if (Now - Start > 40.)
		{
			AddError(FString::Printf(TEXT("Timed out at step %d focus=%d ready=%d, %s"), Step,
				Input->HasKeyboardFocus(), View->HasLanguageCompletion(), *Text()));
			return Finish();
		}
		if (Step == 0 || Step == 9)
		{
			Slate.SetKeyboardFocus(Input, EFocusCause::SetDirectly);
			++Step;
			return false;
		}
		if (Host) Host->TickLanguageServerForAutomation();
		if (Now < Due || !Input->HasKeyboardFocus() || (Host && !View->HasLanguageCompletion())) return false;
		if (Step == 1)
		{
			Input->SetText(INVTEXT("\t\t"));
			Input->GoTo(FTextLocation(0,2));
			Type(TEXT("SNEW"));
		}
		else if (Step == 2)
		{
			TestEqual(TEXT("Only one provider"), View->ShowAssistPanel(), !Host.IsValid());
			if (Host)
			{
				const bool bNew = Host->GetWidget()->GetMetaData<FCppCompletionVocabularyV1>().IsValid();
				TestEqual(TEXT("Use input metadata only on legacy providers"),
					Input->GetMetaData<FCppCompletionHintsV1>().IsValid(), !bNew);
				AddInfo(bNew ? TEXT("Vocabulary via editor API") : TEXT("Vocabulary via legacy input"));
			}
			Capture(TEXT("slate-macro.png"));
			Key(EKeys::Tab);
			if (!TestEqual(TEXT("Accept SNew"), Text(), FString(TEXT("\t\tSNew()")))) return Finish();
			TestTrue(TEXT("Slot for the widget type"), Input->GetCursorLocation() == FTextLocation(0,7));
			Type(TEXT("SBu"));
		}
		else if (Step == 3)
		{
			Capture(TEXT("slate-widget.png"));
			Key(EKeys::Tab);
			Type(TEXT(")"));
			if (!TestEqual(TEXT("Accept widget and skip generated parenthesis"), Text(), FString(TEXT("\t\tSNew(SButton)")))) return Finish();
			const FString Source = FClingScriptDocument::Read(*Asset->Get());
			for (const TCHAR* Header : {TEXT("Widgets/DeclarativeSyntaxSupport.h"), TEXT("Widgets/Input/SButton.h")})
				TestTrue(Header, Source.Contains(Header) && Source.Find(Header) ==
					Source.Find(Header, ESearchCase::CaseSensitive, ESearchDir::FromEnd));
			Key(EKeys::Enter);
			Type(TEXT("["));
			if (!Host) { Type(TEXT("]")); Key(EKeys::Left); }
			Key(EKeys::Enter);
			TestEqual(TEXT("Nested slot"), Text(), FString(TEXT("\t\tSNew(SButton)\n\t\t[\n\t\t\t\n\t\t]")));
			TestTrue(TEXT("Start of nested slot"), Input->GetCursorLocation() == FTextLocation(2,3));
			Type(TEXT("SNe"));
		}
		else if (Step == 4)
		{
			Key(EKeys::Tab);
			Type(TEXT("STextB"));
		}
		else if (Step == 5)
		{
			Key(EKeys::Tab);
			Type(TEXT(")"));
			TestEqual(TEXT("Second slot does not move the cursor when the hidden prefix changes"), Text(),
				FString(TEXT("\t\tSNew(SButton)\n\t\t[\n\t\t\tSNew(STextBlock)\n\t\t]")));
			TestTrue(TEXT("Inner header"), FClingScriptDocument::Read(*Asset->Get()).Contains(TEXT("Widgets/Text/STextBlock.h")));
			Input->SelectText(FTextLocation(2, 3), FTextLocation(1, 0));
			Key(EKeys::Tab);
			TestTrue(TEXT("Indent selection"), Text().Contains(TEXT("\n\t\t\t[\n\t\t\t\tSNew")));
			Key(EKeys::Tab, true);
			TestTrue(TEXT("Unindent selection"), Text().Contains(TEXT("\n\t\t[\n\t\t\tSNew")));
			Input->ClearSelection();
			if (Host)
			{
				Input->GoTo(FTextLocation(2, FString(TEXT("\t\t\tSNew(STextBlock)")).Len()));
				Type(TEXT(".Text"));
			}
		}
		else if (Step == 6)
		{
			if (Host)
			{
				// No synthetic member names. This requires the real server to see
				// the new includes in the hidden prefix of the method document.
				if (!ClingViewTest::HasCompletionLabel(Host->GetWidget(), TEXT("Text"))) return false;
				Capture(TEXT("slate-member.png"));
				Key(EKeys::Tab);
				TestTrue(TEXT("Accept the Text setter"), Text().Contains(TEXT("SNew(STextBlock).Text()")));
			}
			Input->SetText(INVTEXT("    SNe(SButton);"));
			Input->GoTo(FTextLocation(0,7));
		}
		else if (Step == 7)
		{
			// Explicit completion inside an existing invocation.
			const FKeyEvent Event(EKeys::SpaceBar, FModifierKeysState(false,false,true,false,false,false,false,false,false),0,false,0,0);
			Slate.ProcessKeyDownEvent(Event);
			Slate.ProcessKeyUpEvent(Event);
		}
		else if (Step == 8)
		{
			Key(EKeys::Tab);
			TestEqual(TEXT("Keep existing arguments"), Text(), FString(TEXT("    SNew(SButton);")));
			View->SwitchTo(SClingScriptViews::EView::Text);
		}
		else if (Step == 10)
		{
			Input->SetText(INVTEXT("#include \"CoreMinimal.h\"\nUCLASS()\nclass AScript : public AActor\n{\n"
				"\tGENERATED_BODY()\npublic:\n\tvoid BuildPanel()\n\t{\n\t\t\n\t}\n};\n"));
			Input->GoTo(FTextLocation(8, 2));
			Type(TEXT("SNe"));
		}
		else if (Step == 11)
		{
			Key(EKeys::Tab);
		}
		else if (Step == 12)
		{
			TestTrue(TEXT("Follow the inserted header"), Input->GetCursorLocation() == FTextLocation(9, 7));
			Type(TEXT("SBox"));
		}
		else if (Step == 13)
		{
			Key(EKeys::Tab);
		}
		else if (Step == 14)
		{
			Type(TEXT(");"));
			TestTrue(TEXT("Skip the closer after the second insert"), Text().Contains(TEXT("\t\tSNew(SBox);\n")));
			TestTrue(TEXT("Box header"), Text().Contains(TEXT("Widgets/Layout/SBox.h")));
			TestTrue(TEXT("Full source caret"), Input->GetCursorLocation() == FTextLocation(10, 13));
			View->bAutoInclude = false;
			Key(EKeys::Enter);
			Type(TEXT("SAss"));
		}
		else if (Step == 15)
		{
			Key(EKeys::Tab);
			Type(TEXT("Icon, SImag"));
		}
		else if (Step == 16)
		{
			Key(EKeys::Tab);
			Type(TEXT(");"));
		}
		else if (Step == 17)
		{
			TestTrue(TEXT("Continue the existing indentation and complete the second argument"),
				Text().Contains(TEXT("\t\tSNew(SBox);\n\t\tSAssignNew(Icon, SImage);")));
			TestFalse(TEXT("Manual includes stay manual"), FClingScriptDocument::Read(*Asset->Get()).Contains(TEXT("SImage.h")));
			if (HasAnyErrors()) AddInfo(TEXT("Full source: ") + Text());
			Input->SetText(INVTEXT("// Compare two tabs, eight spaces and mixed indentation\nvoid BuildPanel()\n{\n"
				"\t\tSNew(SBox);\n        SNew(SBox);\n \t    SNew(SBox);\n}"));
			Input->GoTo(FTextLocation(3, 1));
		}
		else
		{
			const auto Info = Input->GetMetaData<FCppCompletionLayoutV1>();
			const auto Layout = Info ? Info->Layout.Pin() : nullptr;
			if (!TestTrue(TEXT("Live source layout"), Layout.IsValid())) return Finish();
			Layout->UpdateIfNeeded();
			if (!TestTrue(TEXT("Three test lines"), Layout->GetLineViews().Num() >= 6)) return Finish();
			const auto X = [&](int32 Line, int32 Offset)
			{
				return FVector2D(Layout->GetLocationAt(FTextLocation(Line, Offset), true)).X;
			};
			const double Middle = X(3, 1), End = X(3, 2), Space = X(4, 8), Mixed = X(5, 6);
			AddInfo(FString::Printf(TEXT("Indent x: first tab %.1f, second %.1f, spaces %.1f, mixed %.1f"),
				Middle, End, Space, Mixed));
			TestTrue(TEXT("Identical visual columns"), End > Middle && FMath::Abs(End - Space) < 1.5 &&
				FMath::Abs(Mixed - Space) < 1.5 && FMath::Abs(Middle - X(4, 4)) < 1.5);
			const auto& Line = Layout->GetLineViews()[3];
			for (const double Fraction : {0.25, 0.75})
			{
				const auto Hit = Layout->GetTextLocationAt(Line, FVector2D(Middle + (End - Middle) * Fraction, 0));
				TestTrue(TEXT("Click either half of the tab"), Hit == FTextLocation(3, Fraction < 0.5 ? 1 : 2));
			}
			TestTrue(TEXT("Keep source offsets"), Text().Contains(TEXT("\t\tSNew(SBox);\n        SNew(SBox);\n \t    SNew(SBox);")));
			AddInfo(TEXT("Completed Slate editing with ") + View->Code->GetProviderLabel().ToString());
			return Finish();
		}
		++Step;
		Due = Now + 0.4;
		return false;
	}));
	return true;
}
#endif
