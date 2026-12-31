#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "CppHighLight/CppRichTextSyntaxHighlightMarshaller.h"
#include "Framework/Text/SlateTextLayout.h"
#include "Misc/AutomationTest.h"
#include "Styling/ISlateStyle.h"
#include "Widgets/Text/STextBlock.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingBuiltinSyntaxTest, "UECling.CodeView.BuiltinSyntax",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingBuiltinSyntaxTest::RunTest(const FString&)
{
	const FString Input = TEXT("\tint integer = 1; // int");
	auto Owner = SNew(STextBlock);
	for (bool Script : {false, true})
	{
		const auto Highlight = Script ? FCppRichTextSyntaxHighlightMarshaller::CreateForScriptDocument()
			: FCppRichTextSyntaxHighlightMarshaller::CreateForSource();
		auto Layout = FSlateTextLayout::Create(&Owner.Get(), FClingCodeEditorStyle::NormalText);
		Highlight->SetText(Input, *Layout);
		Layout->UpdateIfNeeded();
		FString Actual;
		Layout->GetAsText(Actual);
		TestEqual(TEXT("Tabs and source offsets survive highlighting"), Actual, Input);
		if (!TestEqual(TEXT("One source line"), Layout->GetLineModels().Num(), 1)) return false;
		bool HasKeyword = false;
		bool HasIdentifier = false;
		bool HasComment = false;
		for (const auto& RunModel : Layout->GetLineModels()[0].Runs)
		{
			const auto Run = RunModel.GetRun();
			const auto Range = Run->GetTextRange();
			const FString Token = Input.Mid(Range.BeginIndex, Range.Len());
			const FString& Kind = Run->GetRunInfo().Name;
			HasKeyword |= Token == TEXT("int") && Kind.EndsWith(TEXT(".Keyword"));
			HasIdentifier |= Token == TEXT("integer") && !Kind.EndsWith(TEXT(".Keyword"));
			HasComment |= Token == TEXT("int") && Kind.EndsWith(TEXT(".Comment"));
		}
		TestTrue(TEXT("Complete keyword highlighted"), HasKeyword);
		TestTrue(TEXT("Identifier not split on keyword prefix"), HasIdentifier);
		if (Script) TestTrue(TEXT("Comment overrides keywords"), HasComment);
	}
	const auto& Style = FClingCodeEditorStyle::Get();
	const FSlateBrush* Icon = Style.GetBrush(TEXT("ClassIcon.ClingNotebook"));
	TestTrue(TEXT("Notebook icon comes from the plugin"), Icon && Icon->GetResourceName().ToString().EndsWith(TEXT("ClingNotebook.svg")));
	return true;
}

#endif
