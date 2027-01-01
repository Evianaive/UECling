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
	const FString NewClassSource = FClingScriptDocument::Read(*BP);
	if (!TestTrue(TEXT("New assets have an empty declaration"), FClingScriptDocument::Parse(*BP, NewClassSource, Doc, Error) &&
		Doc.Members.IsEmpty() && !NewClassSource.Contains(TEXT("Evaluate")))) return false;
	// Simulate a pre-document asset for the lossless projection tests below.
	BP->MethodDocument.Reset();
	BP->SourceCode = TEXT("return Value * 2;");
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
	if (!Parse(Doc.AppendMethod(TEXT("int32 Bonus(int32 Value)")))) return false;
	const FString Both = Doc.Text;
	const FString Changed = Doc.Replace(*Doc.Find(TEXT("Bonus")), TEXT("\t\treturn Value + 7;"));
	if (!Parse(Changed)) return false;
	TestEqual(TEXT("Untouched earlier body"), Doc.Content(*Doc.Find(TEXT("Evaluate"))), Body);
	TestEqual(TEXT("Applying the inverse patch restores all trivia"),
		Doc.Replace(*Doc.Find(TEXT("Bonus")), TEXT("\t\treturn {};")), Both);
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
	for (const FString& Type : ClingScriptMethodEditor::LegacyFieldTypes())
	{
		const FString FieldName = TEXT("Field_") + Type;
		if (!Parse(Doc.AppendField(Type, FieldName))) return false;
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
	for (const TCHAR* Spelling : {TEXT(" = 0"), TEXT("{}"), TEXT(" = {}"), TEXT("{0}"), TEXT(" = { 0 }")})
	{
		const FString Initialized = Valid.Replace(TEXT("Field_int32 = -2147483648;"), *(FString(TEXT("Field_int32")) + Spelling + TEXT(";")));
		if (!TestTrue(TEXT("Parse initializer form"), FClingScriptDocument::Parse(*BP, Initialized, Comments, Error))) return false;
		const auto* Field = Comments.Find(TEXT("Field_int32"));
		if (!TestTrue(TEXT("Explicit zero or empty braces are present"), Field && Field->bHasInitializer)) return false;
		TestEqual(TEXT("Remove only the initializer"), Comments.WithoutInitializer(*Field),
			Valid.Replace(TEXT("Field_int32 = -2147483648;"), TEXT("Field_int32;")));
	}
	const auto Commented = Valid.Replace(TEXT("Field_int32 = -2147483648;"),
		TEXT("Field_int32 /* = */ = { /* } */ 9 /* ; */ } /* unit */;"));
	if (!TestTrue(TEXT("Comments inside and around braces"), FClingScriptDocument::Parse(*BP, Commented, Comments, Error))) return false;
	const FString Cleared = Comments.WithoutInitializer(*Comments.Find(TEXT("Field_int32")));
	TestTrue(TEXT("No comment is an initializer token"), Cleared.Contains(TEXT("/* = */")) && Cleared.Contains(TEXT("/* } */")) &&
		Cleared.Contains(TEXT("/* ; */")) && Cleared.Contains(TEXT("/* unit */;")) &&
		FClingScriptDocument::Parse(*BP, Cleared, Comments, Error) && !Comments.Find(TEXT("Field_int32"))->bHasInitializer);
	const auto Reject = [&](const TCHAR* Label, const FString& Bad)
	{
		TestFalse(Label, FClingScriptDocument::Parse(*BP, Bad, Doc, Error));
		TestTrue(TEXT("Line-specific diagnostic"), Error.StartsWith(TEXT("Line ")));
		TestEqual(TEXT("Failed parse does not change the accepted document"), Doc.Text, Valid);
	};
	Reject(TEXT("Reject missing class terminator"), Valid.Left(Valid.Find(TEXT("};\n// Footer"))));
	Reject(TEXT("Duplicate, case-insensitive"), Doc.AppendField(TEXT("int32"), TEXT("bonus")));
	Reject(TEXT("A dangling equal sign is not omission"), Valid.Replace(TEXT("Field_int32 = -2147483648;"), TEXT("Field_int32 = ;")));
	Reject(TEXT("No raw fields"), Doc.AppendField(TEXT("void*"), TEXT("Raw")));
	Reject(TEXT("No globals"), Valid + TEXT("int32 Leak;\n"));
	FClingScriptDocument WithCpp;
	TestTrue(TEXT("Plain C++ storage stays outside reflection"), FClingScriptDocument::Parse(*BP,
		Valid.Replace(TEXT("public:"), TEXT("public:\nint32 Scratch;")), WithCpp, Error) &&
		WithCpp.Find(TEXT("Scratch")) && WithCpp.Find(TEXT("Scratch"))->bCppField);
	Reject(TEXT("No untracked UObject storage"), Valid.Replace(TEXT("public:"), TEXT("public:\nTObjectPtr<UObject> Leak;")));
	Reject(TEXT("Reserved C++ keyword"), Doc.AppendMethod(TEXT("void for()")));
	Reject(TEXT("Receiver name"), Doc.AppendField(TEXT("int32"), TEXT("Self")));
	FClingScriptDocument Typed;
	auto Accept = [&](const TCHAR* Label, const FString& Input)
	{
		FString Reason;
		if (!FClingScriptDocument::Parse(*BP, Input, Typed, Reason))
		{
			AddError(FString(Label) + TEXT(" ") + Reason);
			return false;
		}
		return true;
	};
	const FString NativeField = Doc.AppendField(TEXT("TMap<FName, TObjectPtr<AActor>>"), TEXT("Roster"));
	if (!Accept(TEXT("Object map field"), NativeField)) return false;
	const FString WithActor = Typed.WithTypeIncludes(*Typed.Find(TEXT("Roster")));
	TestTrue(TEXT("Add the native type header on Apply"), WithActor.Contains(TEXT("#include \"GameFramework/Actor.h\"")));
	if (!Accept(TEXT("Native include is ordinary source"), WithActor)) return false;
	TestEqual(TEXT("Include is idempotent"), Typed.WithTypeIncludes(*Typed.Find(TEXT("Roster"))), WithActor);
	const FString NoMain = Valid.Replace(TEXT("Evaluate"), TEXT("Scale")).Replace(TEXT("int32 Bonus"), TEXT("float Bonus"));
	if (!Accept(TEXT("No required entry and non-integer return"), NoMain)) return false;
	TestNull(TEXT("No hidden Evaluate"), Typed.Find(TEXT("Evaluate")));
	const FString Signature = TEXT("bool Find(const TMap<FName, int64>& Lookup, FString& Label, UPARAM(ref) int32& Count, double Threshold = 1.5) const");
	const FString WithMethod = Typed.AppendMethod(Signature);
	if (!Accept(TEXT("Typed parameters"), WithMethod)) return false;
	const auto* Find = Typed.Find(TEXT("Find"));
	if (!TestNotNull(TEXT("Typed function"), Find)) return false;
	TestEqual(TEXT("Round trip canonical signature"), Find->Signature(), Signature);
	TestEqual(TEXT("C++ strips UPARAM only"), Find->Declaration(true), Signature.Replace(TEXT("UPARAM(ref) "), TEXT("")));
	TestEqual(TEXT("Signature location"), Typed.ReplaceSignature(*Find, Signature), WithMethod);
	TestEqual(TEXT("Correct parameter count"), Find->Parameters.Num(), 4);
	TestTrue(TEXT("Input, output, in/out, default"), Find->Parameters[0].Mode == EClingParameterMode::ConstReference &&
		Find->Parameters[1].IsOutput() && Find->Parameters[2].Mode == EClingParameterMode::InOut &&
		Find->Parameters[3].PinDefault == TEXT("1.5"));
	if (!Accept(TEXT("No methods"), Empty.Left(Empty.Find(TEXT("UFUNCTION"))) + TEXT("};\n"))) return false;
	TestTrue(TEXT("Property-only class"), Typed.Members.IsEmpty());
	for (const TCHAR* Bad : {
		TEXT("int32 Overload(int32 X, float x)"), TEXT("void Bad(int32 ReturnValue)"), TEXT("void Bad(int32 Self)"),
		TEXT("void Bad(void)"), TEXT("void Bad(int32)"), TEXT("void Bad(uint8 N = 256)"),
		TEXT("void Bad(int32 N = 2, double Extra)"), TEXT("void Bad(int32& N = 0)"), TEXT("void Bad(FString* Ptr)"),
		TEXT("void Bad(UPARAM(ref) int32 N)"), TEXT("void Bad(const int32&& N)"), TEXT("void Bad(int32* Ptr)"),
		TEXT("void Bad(TArray<AActor*> RawElements)"), TEXT("void Bad(TArray<TSet<FName>> Nested)"), TEXT("void Bad(TMap<FText, int32> Map)"), TEXT("void Bad(NoSuchType Thing)"),
		TEXT("int32& Bad()"), TEXT("int32 Bad(int32 N = Call())"), TEXT("int32 Bad(int32 N = 2147483648)") })
	{
		Reject(Bad, Doc.AppendMethod(Bad));
	}
	Reject(TEXT("Duplicate overload with different types"), Doc.AppendMethod(TEXT("float Bonus(double Value)")));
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
