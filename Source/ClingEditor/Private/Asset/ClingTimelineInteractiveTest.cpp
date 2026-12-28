#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/SClingScriptViews.h"
#include "ClingScriptBlueprint.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "UObject/StrongObjectPtr.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingTimelineInteractiveTest, "UECling.Compile.Interactive",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingTimelineInteractiveTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	auto* Factory = UClingScriptBlueprintFactory::ForInlineDocument();
	const FName Name = MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), TEXT("BP_Timeline"));
	TStrongObjectPtr<UClingScriptBlueprint> BP(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), GetTransientPackage(), Name, RF_Transient | RF_Transactional, nullptr, GWarn)));
	if (!TestNotNull(TEXT("Test asset"), BP.Get())) return false;
	auto View = SNew(SClingScriptViews, BP.Get());
	const FString Draft = FClingScriptDocument::EmptyClass(*BP).Replace(TEXT("};"), TEXT(
		"    UFUNCTION(BlueprintCallable)\n    int32 Score(int32 Value) { return Value + 1; }\n};"));
	FClingScriptDocument::SetDraft(*BP, Draft);
	if (!TestTrue(TEXT("Compile returns before publication"), View->StartDocumentCompile(true) &&
		View->PendingCompile.IsValid() && BP->bHasMethodDraft)) return false;
	AddCommand(new FFunctionLatentCommand([this, View, BP, Draft, Cancel = false, Frames = 0,
		Deadline = FPlatformTime::Seconds() + 150.]() mutable
	{
		if (FPlatformTime::Seconds() > Deadline)
		{
			AddError(TEXT("Timed out waiting for the interactive compile."));
			return true;
		}
		if (View->PendingCompile)
		{
			++Frames;
			return false;
		}
		int32 Value = 0;
		if (!TestTrue(TEXT("Published method stays callable"), BP->GeneratedClass &&
			BP->InvokeNamedMethod(BP->GeneratedClass->GetDefaultObject(), TEXT("Score"), 7, Value) && Value == 8))
		{
			AddError(View->Status.ToString());
			return true;
		}
		if (Cancel)
		{
			TestTrue(TEXT("Stale work cannot overwrite a new edit"), BP->bHasMethodDraft &&
				BP->MethodDraft.Contains(TEXT("Value + 3")) && BP->MethodDocument == Draft);
			return true;
		}
		TestTrue(TEXT("Editor advanced during compilation"), Frames > 0);
		TestTrue(TEXT("First draft published"), !BP->bHasMethodDraft && BP->MethodDocument == Draft);
		FClingScriptDocument::SetDraft(*BP, Draft.Replace(TEXT("Value + 1"), TEXT("Value + 2")));
		if (!TestTrue(TEXT("Second compile submitted"), View->StartDocumentCompile(true) && View->PendingCompile.IsValid()))
			return true;
		FClingScriptDocument::SetDraft(*BP, Draft.Replace(TEXT("Value + 1"), TEXT("Value + 3")));
		Cancel = true;
		return false;
	}));
	return true;
}
#endif
