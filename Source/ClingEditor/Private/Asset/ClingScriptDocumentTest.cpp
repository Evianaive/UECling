#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDefaults.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "ClingScriptBlueprint.h"
#include "Misc/AutomationTest.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptDocumentTest, "UECling.ScriptBlueprint.Document",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptDocumentTest::RunTest(const FString&)
{
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	const FName Name(*FString::Printf(TEXT("BP_Test_%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits)));
	auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		GetTransientPackage(), Name, RF_Transient | RF_Transactional, nullptr, GWarn));
	if (!TestNotNull(TEXT("Script Blueprint"), BP)) return false;
	FClingScriptDocument Doc;
	FString Error;
	const FString Empty = FClingScriptDocument::Read(*BP);
	const auto Parse = [&](const FString& Text)
	{
		if (FClingScriptDocument::Parse(*BP, Text, Doc, Error)) return true;
		AddError(Error + TEXT("\n") + Text);
		return false;
	};
	if (!Parse(Empty)) return false;
	TestEqual(TEXT("One default method"), Doc.Members.Num(), 1);
	TestEqual(TEXT("Exact original body"), Doc.Content(*Doc.Find(TEXT("Evaluate"))), BP->SourceCode);
	const FString Body = TEXT(
		"\t\t// 保留中文、空白和这个 } 符号\n"
		"\t\tauto Twice = [](int32 In) { return In * 2; };\n"
		"\t\tconst auto* Raw = R\"cpp( }\"; { /* )cpp\";\n"
		"\t\tconst char Right = '}'; /* } */\n"
		"\t\tconst char* S = \"\\\" }\";\n"
		"\t\treturn Twice(Value) + 1'024;\n");
	const FString Source = TEXT("// A class comment\n#include \"CoreMinimal.h\"\n\n") +
		Doc.Replace(*Doc.Find(TEXT("Evaluate")), Body) + TEXT("// Footer\n");
	if (!Parse(Source)) return false;
	TestEqual(TEXT("Ignore quoted braces, lambda, comments, separators"), Doc.Content(*Doc.Find(TEXT("Evaluate"))), Body);
	TestEqual(TEXT("Exact byte-for-character projection"), Doc.Replace(*Doc.Find(TEXT("Evaluate")), Body), Source);
	TestTrue(TEXT("Keeps explicit includes"), Doc.Includes.Contains(TEXT("#include \"CoreMinimal.h\"")));
	if (!Parse(Doc.Append(TEXT("int32"), TEXT("Bonus"), true))) return false;
	const FString Both = Doc.Text;
	const FString Changed = Doc.Replace(*Doc.Find(TEXT("Bonus")), TEXT("\t\treturn Value + 7;"));
	if (!Parse(Changed)) return false;
	TestEqual(TEXT("Untouched earlier body"), Doc.Content(*Doc.Find(TEXT("Evaluate"))), Body);
	TestEqual(TEXT("Applying the inverse patch restores all trivia"),
		Doc.Replace(*Doc.Find(TEXT("Bonus")), TEXT("\t\treturn Value;")), Both);
	const FString CrLf = Changed.Replace(TEXT("\n"), TEXT("\r\n"));
	if (!Parse(CrLf)) return false;
	TestEqual(TEXT("Preserve CRLF"), Doc.Replace(*Doc.Find(TEXT("Bonus")), Doc.Content(*Doc.Find(TEXT("Bonus")))), CrLf);

	const TMap<FString, FString> Values = {
		{ TEXT("int32"), TEXT("-2147483648") }, { TEXT("bool"), TEXT("true") },
		{ TEXT("float"), TEXT("-1.25e+3f") }, { TEXT("double"), TEXT("1.123456789012345") },
		{ TEXT("FName"), TEXT("FName(TEXT(\"Boss\"))") }, { TEXT("FString"), TEXT("TEXT(\"测;试 \\\"}\\\\\\n\")") },
		{ TEXT("FVector"), TEXT("FVector(-1, 2, 3)") }, { TEXT("FRotator"), TEXT("FRotator(1, 2, -3.5)") },
		{ TEXT("FLinearColor"), TEXT("FLinearColor(0.1f, 0.5f, 1.0f, 1.0f)") }
	};
	for (const FString& Type : ClingScriptMethodEditor::Types())
	{
		const FString FieldName = TEXT("Field_") + Type;
		if (!Parse(Doc.Append(Type, FieldName, false))) return false;
		const FString Literal = Values.FindChecked(Type);
		if (!Parse(Doc.Replace(*Doc.Find(FieldName), Literal))) return false;
		TestEqual(*Type, Doc.Content(*Doc.Find(FieldName)), Literal);
		FClingScriptDefault Initial, Printed;
		TestTrue(TEXT("Default can be represented"), Initial.Parse(Type, Literal) && Printed.Parse(Type, Initial.Literal(Type)));
		TestEqual(TEXT("Literal round-trip"), Printed.Literal(Type), Initial.Literal(Type));
	}
	const FString Valid = Doc.Text;
	FClingScriptDocument Comments;
	const FString Annotated = Valid.Replace(TEXT("-2147483648;"), TEXT("-2147483648 /* min */;"));
	if (!TestTrue(TEXT("Inline initializer comments"), FClingScriptDocument::Parse(*BP, Annotated, Comments, Error))) return false;
	TestTrue(TEXT("Editing value retains comment"),
		Comments.Replace(*Comments.Find(TEXT("Field_int32")), TEXT("42")).Contains(TEXT("42 /* min */;")));
	const auto Reject = [&](const TCHAR* Label, const FString& Bad)
	{
		TestFalse(Label, FClingScriptDocument::Parse(*BP, Bad, Doc, Error));
		TestTrue(TEXT("Line-specific diagnostic"), Error.StartsWith(TEXT("Line ")));
		TestEqual(TEXT("Failed parse does not change the accepted document"), Doc.Text, Valid);
	};
	Reject(TEXT("Reject missing class terminator"), Valid.Left(Valid.Find(TEXT("};\n// Footer"))));
	Reject(TEXT("Duplicate, case-insensitive"), Doc.Append(TEXT("int32"), TEXT("bonus"), false));
	Reject(TEXT("No raw fields"), Doc.Append(TEXT("void*"), TEXT("Raw"), false));
	Reject(TEXT("No globals"), Valid + TEXT("int32 Leak;\n"));
	Reject(TEXT("No non-reflected members"), Valid.Replace(TEXT("public:"), TEXT("public:\nint32 Leak;")));
	Reject(TEXT("Reserved C++ keyword"), Doc.Append(TEXT("int32"), TEXT("for"), true));
	Reject(TEXT("Receiver name"), Doc.Append(TEXT("int32"), TEXT("Self"), false));
	Reject(TEXT("Invalid overload"), Valid.Replace(TEXT("int32 Bonus"), TEXT("float Bonus")));
	Reject(TEXT("No main entry"), Valid.Replace(TEXT("Evaluate"), TEXT("Missing")));
	Reject(TEXT("Unclosed comment"), Valid + TEXT("/*"));
	Reject(TEXT("Unclosed raw string"), Doc.Replace(*Doc.Find(TEXT("Bonus")), TEXT("return R\"x({;")));
	for (const TCHAR* Token : { TEXT("2147483648"), TEXT("04"), TEXT("1+2"), TEXT("Initialize()"), TEXT("-"), TEXT("") })
		Reject(TEXT("Invalid integer initializer"), Doc.Replace(*Doc.Find(TEXT("Field_int32")), Token));
	Reject(TEXT("Non-finite"), Doc.Replace(*Doc.Find(TEXT("Field_float")), TEXT("1e+128")));
	TestTrue(TEXT("No variables were published by reading or editing text"), BP->NewVariables.IsEmpty());
	TestFalse(TEXT("No compiler run on projection"), BP->HasCompiledMethod());
	FClingScriptDocument::SetDraft(*BP, TEXT(""));
	TestTrue(TEXT("Deleting every character is recoverable"), BP->bHasMethodDraft && FClingScriptDocument::Read(*BP).IsEmpty());
	FClingScriptDocument::DiscardDraft(*BP);
	TestEqual(TEXT("Restored initial text"), FClingScriptDocument::Read(*BP), Empty);
	UE_LOG(LogTemp, Display, TEXT("ClingViews parser fields=%d methods=2 CRLF=1 rollback=1"), Values.Num());
	return true;
}
#endif
