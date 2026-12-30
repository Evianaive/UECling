#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingDispatcherEdit.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "ClingScriptBlueprint.h"
#include "Misc/AutomationTest.h"
#include "UObject/StrongObjectPtr.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingDispatcherDraftTest, "UECling.ScriptBlueprint.DispatcherDraft",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingDispatcherDraftTest::RunTest(const FString&)
{
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	TStrongObjectPtr<UClingScriptBlueprint> BP(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), GetTransientPackage(),
		MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), TEXT("BP_DelegateDraft")),
		RF_Transient | RF_Transactional, nullptr, GWarn)));
	if (!TestNotNull(TEXT("Dispatcher draft"), BP.Get())) return false;

	const FString Original = FClingScriptDocument::EmptyClass(*BP).Replace(TEXT("UCLASS()"), TEXT(
		"// UCLASS() in comments must not move the insertion point\n"
		"DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(\n"
		"    FScoreUpdate, int32, Score); // shared\n"
		"DECLARE_DYNAMIC_MULTICAST_DELEGATE_OneParam(FLabels, TArray<FString>, Names);\n"
		"DECLARE_DYNAMIC_MULTICAST_DELEGATE(FUnbound) // no semicolon\n"
		"/** Class documentation */\n"
		"UCLASS()")).Replace(TEXT("};"), TEXT(
		"\tUPROPERTY(BlueprintAssignable, /* retain */ Transient, meta=(ToolTip=\"x, y\", Category=\"A\"))\n"
		"\tFScoreUpdate /* type */ OnScore;\n"
		"\tUPROPERTY(BlueprintAssignable) FScoreUpdate OnOther;\n"
		"\tUPROPERTY(BlueprintAssignable) FLabels Labels;\n"
		"\tUFUNCTION(BlueprintCallable) void Notify() { OnOther.Broadcast(7); }\n};")).Replace(TEXT("\n"), TEXT("\r\n"));
	FClingScriptDocument::SetDraft(*BP, Original);
	FClingScriptDocument Doc;
	FString Error, Text;
	auto Check = [&](bool bOk) { if (!bOk) AddError(Error); return bOk; };
	if (!Check(FClingScriptDocument::Parse(*BP, Original, Doc, Error))) return false;
	const auto* Score = Doc.FindDelegate(TEXT("FScoreUpdate"));
	if (!TestNotNull(TEXT("Source macro"), Score)) return false;
	TestTrue(TEXT("Multi-line macro locates its first dispatcher"), Doc.AtLine(Score->LastLine) == Doc.Find(TEXT("OnScore")));
	FClingDispatcherEdit Edit;
	if (!TestTrue(TEXT("Shared C++ type"), Edit.Load(*BP, Doc, TEXT("OnScore")) && Edit.bShared)) return false;
	if (!Check(Edit.Write(*BP, Doc, Text, Error))) return false;
	TestEqual(TEXT("Unchanged form preserves exact CRLF, comments, and layout"), Text, Original);
	Edit.Flags = CPF_BlueprintCallable | CPF_BlueprintAuthorityOnly;
	Edit.Category = TEXT("Gameplay|Score, \"A\"");
	Edit.Inputs[0].Name = TEXT("Points");
	Edit.Name = TEXT("OnPoints");
	if (!Check(Edit.Write(*BP, Doc, Text, Error))) return false;
	FClingScriptDocument Changed;
	if (!Check(FClingScriptDocument::Parse(*BP, Text, Changed, Error))) return false;
	const auto* Field = Changed.Find(TEXT("OnPoints"));
	if (!TestNotNull(TEXT("Renamed draft"), Field)) return false;
	const FString Independent = TEXT("F") + Doc.DeclaredName.Mid(1) + TEXT("_OnPoints");
	TestEqual(TEXT("Independent type"), Field->Type, Independent);
	TestTrue(TEXT("Only the selected dispatcher changes"), Text.Contains(Independent + TEXT(" /* type */ OnPoints;")) &&
		Text.Contains(TEXT("FScoreUpdate OnOther;")) && Text.Contains(TEXT("FScoreUpdate, int32, Score); // shared")) &&
		Text.Contains(Independent + TEXT(", int32, Points);")) && Text.Contains(TEXT("OnOther.Broadcast(7);")));
	TestTrue(TEXT("Preserves other specifiers and metadata"), (Field->Property.Flags & CPF_Transient) != 0 &&
		Field->Property.Metadata.FindRef(TEXT("ToolTip")) == TEXT("x, y") && Text.Contains(TEXT("/* retain */")));
	TestFalse(TEXT("No LF-only lines introduced"), Text.Replace(TEXT("\r\n"), TEXT("")).Contains(TEXT("\n")));
	Edit.Category.Empty();
	Edit.Flags = 0;
	if (!Check(Edit.Write(*BP, Doc, Text, Error))) return false;
	TestFalse(TEXT("Category removed without disturbing nested metadata"), Text.Contains(TEXT("Category=")));
	Edit.Inputs.Add(FClingDispatcherEdit::FInput(Edit.Inputs[0])); // duplicate, case insensitive in K2
	Edit.Inputs[1].Name = TEXT("points");
	TestFalse(TEXT("Duplicate pin refused"), Edit.Write(*BP, Doc, Text, Error));
	TestTrue(TEXT("Actionable duplicate error"), Error.Contains(TEXT("unique dispatcher input")));

	if (!TestTrue(TEXT("Container field"), Edit.Load(*BP, Doc, TEXT("Labels")))) return false;
	if (!Check(Edit.Write(*BP, Doc, Text, Error))) return false;
	TestEqual(TEXT("K2 const reference does not alter a by-value C++ declaration"), Text, Original);
	Edit.Inputs[0].bConstReference = true;
	if (!Check(Edit.Write(*BP, Doc, Text, Error))) return false;
	TestTrue(TEXT("Explicit const reference supported"), Text.Contains(TEXT("FLabels, const TArray<FString>&, Names")));
	FClingDispatcherEdit New;
	New.Name = TEXT("OnSignal");
	New.ExistingType = TEXT("FUnbound");
	if (!Check(New.Write(*BP, Doc, Text, Error))) return false;
	TestTrue(TEXT("Use an existing macro without another declaration"), Text.Contains(TEXT("FUnbound OnSignal;")) &&
		Text.Find(TEXT("DELEGATE(FUnbound)")) == Text.Find(TEXT("DELEGATE(FUnbound)"), ESearchCase::CaseSensitive, ESearchDir::FromEnd));
	New.ExistingType.Empty();
	for (int32 I = 0; I != 9; ++I) New.Inputs.Add({FString::Printf(TEXT("Arg%d"), I), TEXT("int32"), {}});
	if (!Check(New.Write(*BP, Doc, Text, Error))) return false;
	TestTrue(TEXT("Maximum arity"), Text.Contains(TEXT("DELEGATE_NineParams(") + New.TypeName(Doc) + TEXT(",")));
	TestTrue(TEXT("Keep class documentation with UCLASS and trailing comments with the previous delegate"),
		Text.Contains(TEXT("DELEGATE(FUnbound) // no semicolon\r\nDECLARE_DYNAMIC_MULTICAST_DELEGATE_NineParams")) &&
		Text.Contains(TEXT("/** Class documentation */\r\nUCLASS()")));
	New.Inputs.Add({TEXT("Extra"), TEXT("int32"), {}});
	TestFalse(TEXT("No tenth argument"), New.Write(*BP, Doc, Text, Error));
	TestEqual(TEXT("Staging never mutates the draft"), BP->MethodDraft, Original);
	const FString WithComments = Original.Replace(TEXT("FLabels, TArray"), TEXT("FLabels, /* label list */ TArray"));
	FClingScriptDocument::SetDraft(*BP, WithComments);
	if (!Check(FClingScriptDocument::Parse(*BP, WithComments, Doc, Error))) return false;
	if (!TestTrue(TEXT("Commented source"), Edit.Load(*BP, Doc, TEXT("Labels")))) return false;
	Edit.Flags |= CPF_BlueprintCallable;
	if (!Check(Edit.Write(*BP, Doc, Text, Error))) return false;
	TestTrue(TEXT("Access edits preserve signature comments"), Text.Contains(TEXT("/* label list */")));
	Edit.Inputs[0].Name = TEXT("Changed");
	TestFalse(TEXT("Do not lose inline signature comments"), Edit.Write(*BP, Doc, Text, Error));
	TestTrue(TEXT("Explain comment protection"), Error.Contains(TEXT("comments")));
	FClingScriptDocument::SetDraft(*BP, Original + TEXT("\n"));
	TestFalse(TEXT("Stale form rejected"), Edit.Write(*BP, Doc, Text, Error));
	TestTrue(TEXT("Stale diagnostic"), Error.Contains(TEXT("source changed")));
	const FString Bare = FClingScriptDocument::EmptyClass(*BP).Replace(TEXT("UCLASS()"),
		TEXT("// This class owns the score.\nUCLASS()")).Replace(TEXT("\n"), TEXT("\r\n"));
	FClingScriptDocument::SetDraft(*BP, Bare);
	FClingDispatcherEdit First;
	First.Name = TEXT("OnBegin");
	First.Inputs.Add({TEXT("Curve"), TEXT("UCurveFloat*"), {}});
	if (!Check(FClingScriptDocument::Parse(*BP, Bare, Doc, Error) && First.Write(*BP, Doc, Text, Error))) return false;
	TestTrue(TEXT("First macro precedes class documentation and adds the pin header"),
		Text.Contains(TEXT(";\r\n\r\n// This class owns the score.\r\nUCLASS()")) &&
		Text.Contains(TEXT("#include \"Curves/CurveFloat.h\"\r\n")));
	TestFalse(TEXT("Pin headers retain CRLF"), Text.Replace(TEXT("\r\n"), TEXT("")).Contains(TEXT("\n")));
	return true;
}
#endif
