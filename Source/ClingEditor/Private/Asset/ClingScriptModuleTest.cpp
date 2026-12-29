// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptBaseSource.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptDocument.h"
#include "ClingMethodBuild.h"
#include "ClingPcmPreparation.h"
#include "ClingScriptBlueprint.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "UObject/StrongObjectPtr.h"

namespace ClingModuleTest
{
static bool Enabled()
{
	return FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")) ||
		FParse::Param(FCommandLine::Get(), TEXT("UEClingTestUnified"));
}

static UClingScriptBlueprint* Create(UClass* Parent, const TCHAR* Name)
{
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	Factory->ParentClass = Parent;
	return Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
		GetTransientPackage(), MakeUniqueObjectName(GetTransientPackage(), UClingScriptBlueprint::StaticClass(), Name),
		RF_Transactional | RF_Transient, nullptr, GWarn));
}

static bool Publish(FAutomationTestBase& Test, UClingScriptBlueprint& BP, const FString& Text)
{
	FClingScriptDocument::SetDraft(BP, Text);
	FString Error;
	if (FClingScriptDocument::Compile(BP, Error)) return true;
	Test.AddError(Error);
	return false;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingNativeWidgetHostTest, "UECling.ScriptBlueprint.NativeWidgetHost",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingNativeWidgetHostTest::RunTest(const FString&)
{
	if (!ClingModuleTest::Enabled()) return true;
	using namespace ClingModuleTest;
	auto* Parent = LoadClass<UObject>(nullptr, TEXT("/Script/UMG.NativeWidgetHost"));
	if (!TestTrue(TEXT("Native UMG parent available"), UClingScriptBlueprintFactory::IsSupportedParent(Parent))) return false;
	TStrongObjectPtr<UClingScriptBlueprint> BP(Create(Parent, TEXT("BP_ClingHost")));
	if (!BP) return false;
	FClingScriptBaseSource Native;
	Native.Read(*Parent);
	const auto* Rebuild = Native.Methods.FindByPredicate([](const auto& M) { return M.Signature.Name == TEXT("RebuildWidget"); });
	if (!TestNotNull(TEXT("Protected native method on the Base Class page"), Rebuild)) return false;
	auto Override = Rebuild->Signature;
	Override.bCppOverride = true;
	FString Error;
	FClingScriptDocument Doc, Added;
	if (!FClingScriptDocument::Parse(*BP, FClingScriptDocument::Read(*BP), Doc, Error) ||
		!FClingScriptDocument::Parse(*BP, Doc.WriteMethod(nullptr, Override), Added, Error))
	{
		AddError(Error);
		return false;
	}
	const auto* M = Added.Find(Override.Name);
	if (!TestTrue(TEXT("C++ override created"), M && M->bCppOverride)) return false;
	const FString Draft = Added.WithTypeIncludes(*M);
	AddInfo(TEXT("Widget draft: ") + Draft);
	if (!TestTrue(TEXT("Super call"), Draft.Contains(TEXT("return Super::RebuildWidget();"))) ||
		!Publish(*this, *BP, Draft)) return false;
	FString Probe = Draft;
	int32 End = INDEX_NONE;
	if (!Probe.FindLastChar('}', End)) return false;
	Probe.InsertAt(End, TEXT(
		"\n    UFUNCTION(BlueprintCallable)\n    int32 CheckWidget() { return TakeWidget()->GetType() == FName(TEXT(\"SBox\")) ? 42 : 0; }\n"
		"    UFUNCTION(BlueprintCallable)\n    int32 Evaluate(int32 Value) { return RebuildWidget()->GetType() == FName(TEXT(\"SBox\")) ? Value : 0; }\n"));
	if (!Publish(*this, *BP, Probe)) return false;
	TStrongObjectPtr<UObject> Instance(NewObject<UObject>(GetTransientPackage(), BP->GeneratedClass));
	auto* Function = Instance->FindFunction(TEXT("CheckWidget"));
	if (!TestNotNull(TEXT("Probe callable"), Function)) return false;
	int32 Value = 0;
	Instance->ProcessEvent(Function, &Value);
	AddInfo(FString::Printf(TEXT("NativeWidgetHost TakeWidget -> RebuildWidget -> Super = %d"), Value));
	if (!TestEqual(TEXT("UMG returns parent Slate widget"), Value, 42)) return false;
	FString Edited = TEXT("#include \"Widgets/Text/STextBlock.h\"\n") + Probe;
	Edited.ReplaceInline(TEXT("return Super::RebuildWidget();"), TEXT("return SNew(STextBlock).Text(FText::FromString(TEXT(\"SBP\")));"));
	Edited.ReplaceInline(TEXT("TakeWidget()->GetType() == FName(TEXT(\"SBox\"))"),
		TEXT("TakeWidget()->GetType() == FName(TEXT(\"STextBlock\"))"));
	if (!Publish(*this, *BP, Edited)) return false;
	if (!TestTrue(TEXT("A method-only edit keeps the live host"), Instance->GetClass() == BP->GeneratedClass)) return false;
	Value = 0;
	Instance->ProcessEvent(Instance->FindFunctionChecked(TEXT("CheckWidget")), &Value);
	AddInfo(FString::Printf(TEXT("NativeWidgetHost custom Slate = %d"), Value));
	if (!TestEqual(TEXT("Edited implementation provides the actual Slate widget"), Value, 42)) return false;

	// Force the real stale-generation guard on this transient class. Its body
	// deliberately never calls Super. The inherited implementation returns an
	// SBox, so this also distinguishes it from a fabricated empty widget.
	{
		auto* Class = Instance->GetClass();
		TGuardValue<EClassFlags> Retired(Class->ClassFlags, Class->ClassFlags | CLASS_NewerVersionExists);
		Value = 0;
		// ProcessEvent rejects retired classes before entering the vtable.
		if (!TestTrue(TEXT("Native entry on retired instance"), BP->InvokeMethod(Instance.Get(), 41, Value))) return false;
		AddInfo(FString::Printf(TEXT("NativeWidgetHost retired generation uses parent = %d"), Value));
		if (!TestEqual(TEXT("Missing binding preserves the parent contract"), Value, 41)) return false;
	}

	// NativeWidgetHost::SetContent expects the cached root to be the parent's
	// SBox. Exercise the documented, replaceable-content variant separately.
	FString Hosted = TEXT("#include \"Widgets/Text/STextBlock.h\"\n") + Probe;
	Hosted.ReplaceInline(TEXT("return Super::RebuildWidget();"),
		TEXT("SetContent(SNew(STextBlock).Text(FText::FromString(TEXT(\"SBP\")))); return Super::RebuildWidget();"));
	Hosted.ReplaceInline(TEXT(" ? 42 : 0;"), TEXT(" && GetContent().IsValid() && GetContent()->GetType() == FName(TEXT(\"STextBlock\")) ? 43 : 0;"));
	if (!Publish(*this, *BP, Hosted)) return false;
	Value = 0;
	Instance->ProcessEvent(Instance->FindFunctionChecked(TEXT("CheckWidget")), &Value);
	AddInfo(FString::Printf(TEXT("NativeWidgetHost parent box with custom content = %d"), Value));
	return TestEqual(TEXT("Native host retains its box and supplies the scripted content"), Value, 43);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptEnginePluginTest, "UECling.ScriptBlueprint.EnginePlugin",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptEnginePluginTest::RunTest(const FString&)
{
	if (!ClingModuleTest::Enabled()) return true;
	using namespace ClingModuleTest;
	auto* Parent = FindObject<UClass>(nullptr, TEXT("/Script/EnhancedInput.InputModifier"));
	if (!Parent)
	{
		AddInfo(TEXT("EnhancedInput is not loaded by this target."));
		return !FParse::Param(FCommandLine::Get(), TEXT("ClingRequireEnhancedInput"));
	}
	TStrongObjectPtr<UClingScriptBlueprint> BP(Create(Parent, TEXT("BP_ClingModifier")));
	if (!BP) return false;
	const FString Draft = TEXT("#include \"InputAction.h\"\n") + FClingScriptDocument::Read(*BP);
	FString Probe = Draft;
	int32 End = INDEX_NONE;
	if (!Probe.FindLastChar('}', End)) return false;
	Probe.InsertAt(End, TEXT("\n    UFUNCTION(BlueprintCallable)\n    int32 CheckPlugin() { (void)GetDefault<UInputAction>()->GetSupportedTriggerEvents(); return IsA(UInputModifier::StaticClass()) ? 61 : 0; }\n"));
	if (!Publish(*this, *BP, Probe)) return false;
	TStrongObjectPtr<UObject> Instance(NewObject<UObject>(GetTransientPackage(), BP->GeneratedClass));
	int32 Value = 0;
	Instance->ProcessEvent(Instance->FindFunctionChecked(TEXT("CheckPlugin")), &Value);
	AddInfo(FString::Printf(TEXT("EnhancedInput method and parent = %d"), Value));
	if (!TestEqual(TEXT("EnhancedInput module available"), Value, 61)) return false;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingCheckAutoPCM"))) return true;
	// This is the only wait. Normal editing keeps using text while the PCM is prepared.
	AddCommand(new FFunctionLatentCommand([this, BP, Instance, Probe, Start = FPlatformTime::Seconds()]()
	{
		const auto Status = ClingPcm::GetActivity(ClingPcm::EQueue::Imports);
		if (Status.IsActive() && FPlatformTime::Seconds() - Start < 80.) return false;
		if (!TestTrue(TEXT("Optional PCM producer completed or was already warm"),
			Status.Phase == ClingPcm::EPhase::Idle || Status.Phase == ClingPcm::EPhase::Ready)) return true;
		const bool bNoImports = FParse::Param(FCommandLine::Get(), TEXT("UEClingNoScriptPCM"));
		const int32 Last = FParse::Param(FCommandLine::Get(), TEXT("ClingRepeatAutoPCM")) ? 65 : 62;
		for (int32 Expected = 62; Expected <= Last; ++Expected)
		{
			const FString Edit = Probe.Replace(TEXT("? 61 :"), *FString::Printf(TEXT("? %d :"), Expected));
			const double Begin = FPlatformTime::Seconds();
			if (!ClingModuleTest::Publish(*this, *BP, Edit)) return true;
			TestEqual(TEXT("Expected PCM policy on body edit"),
				BP->GetCompilerDetail().Contains(TEXT("SBP PCM hit (EnhancedInput)")), !bNoImports);
			if (!TestEqual(TEXT("Body edit keeps the original class"), Instance->GetClass(), BP->GeneratedClass.Get())) return true;
			int32 Edited = 0;
			Instance->ProcessEvent(Instance->FindFunctionChecked(TEXT("CheckPlugin")), &Edited);
			AddInfo(FString::Printf(TEXT("EnhancedInput edited on original instance = %d imports=%d elapsed_ms=%.2f"),
				Edited, !bNoImports, (FPlatformTime::Seconds() - Begin) * 1000.));
			TestEqual(TEXT("Edited implementation executed"), Edited, Expected);
		}
		return true;
	}));
	return true;
}

// Optional PlainGame lab target. Keep the editor module independent of user modules.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptProjectModulesTest, "UECling.ScriptBlueprint.ProjectModules",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptProjectModulesTest::RunTest(const FString&)
{
	if (!ClingModuleTest::Enabled() || !FParse::Param(FCommandLine::Get(), TEXT("ClingModuleFixture"))) return true;
	using namespace ClingModuleTest;
	auto* Game = FindObject<UClass>(nullptr, TEXT("/Script/PlainGame.ClingGameBase"));
	auto* Panel = FindObject<UClass>(nullptr, TEXT("/Script/ClingWidgetLab.ClingPanelBase"));
	auto* Legacy = FindObject<UClass>(nullptr, TEXT("/Script/PlainGame.ClingLegacyBase"));
	if (!TestNotNull(TEXT("Project class"), Game) || !TestNotNull(TEXT("Project plugin"), Panel) ||
		!TestNotNull(TEXT("Project root class"), Legacy)) return false;
	auto Check = [this](UClass* Parent, const TCHAR* Name, const TCHAR* Includes, const TCHAR* Expression, int32 Expected)
	{
		TStrongObjectPtr<UClingScriptBlueprint> BP(Create(Parent, Name));
		if (!BP) return false;
		FString Probe = Includes + FClingScriptDocument::Read(*BP);
		int32 End = INDEX_NONE;
		if (!Probe.FindLastChar('}', End)) return false;
		Probe.InsertAt(End, FString::Printf(TEXT("\n    UFUNCTION(BlueprintCallable)\n    int32 CheckModule() { return %s; }\n"), Expression));
		if (!Publish(*this, *BP, Probe)) return false;
		TStrongObjectPtr<UObject> Instance(NewObject<UObject>(GetTransientPackage(), BP->GeneratedClass));
		auto* Function = Instance->FindFunction(TEXT("CheckModule"));
		if (!TestNotNull(TEXT("Published method"), Function)) return false;
		int32 Value = 0;
		Instance->ProcessEvent(Function, &Value);
		AddInfo(FString::Printf(TEXT("Project probe %s = %d"), Name, Value));
		return TestEqual(Name, Value, Expected);
	};
	bool Ok = Check(Game, TEXT("BP_Game"), TEXT(""), TEXT("FromGame()"), 19);
	Ok &= Check(Panel, TEXT("BP_Panel"), TEXT(""), TEXT("FromPanel()"), 23);
	Ok &= Check(Game, TEXT("BP_GamePanel"), TEXT("#include \"Lab/ClingPanelLogic.h\"\n"),
		TEXT("FromGame() + FClingPanelLogic::Value()"), 42);
	Ok &= Check(Panel, TEXT("BP_PanelGame"), TEXT("#include \"Lab/ClingGameBase.h\"\n"),
		TEXT("FromPanel() + GetDefault<UClingGameBase>()->FromGame()"), 42);
	Ok &= Check(Legacy, TEXT("BP_Legacy"), TEXT(""), TEXT("RootValue()"), 37);
	if (!Ok) return false;

	// Exercise the interactive compiler as well. There is no reflected dependency
	// here. The only clue to the plugin is a plain, non-UHT public header.
	TStrongObjectPtr<UClingScriptBlueprint> BP(Create(UObject::StaticClass(), TEXT("BP_AsyncPanel")));
	if (!BP) return false;
	FString Draft = TEXT("#include \"Lab/ClingPanelLogic.h\"\n") + FClingScriptDocument::Read(*BP);
	int32 End = INDEX_NONE;
	if (!Draft.FindLastChar('}', End)) return false;
	Draft.InsertAt(End, TEXT("\n    UFUNCTION(BlueprintCallable)\n    int32 CheckAsync() { return FClingPanelLogic::Value(); }\n"));
	FClingScriptDocument::SetDraft(*BP, Draft);
	auto Build = MakeShared<FClingMethodBuild>(BP->GetPathName());
	FString Error;
	if (!FClingScriptDocument::Compile(*BP, Error, &Build.Get()))
	{
		AddError(Error);
		return false;
	}
	if (!TestTrue(TEXT("Interactive Worker launched"), Build->HasStarted())) return false;
	AddCommand(new FFunctionLatentCommand([this, BP, Build]()
	{
		if (!Build->Poll(false)) return false;
		FString Reason;
		if (!FClingScriptDocument::Compile(*BP, Reason, &Build.Get()))
		{
			AddError(Reason);
			return true;
		}
		TStrongObjectPtr<UObject> Instance(NewObject<UObject>(GetTransientPackage(), BP->GeneratedClass));
		auto* Function = Instance->FindFunction(TEXT("CheckAsync"));
		if (!TestNotNull(TEXT("Published interactive method"), Function)) return true;
		int32 Value = 0;
		Instance->ProcessEvent(Function, &Value);
		AddInfo(FString::Printf(TEXT("Project probe BP_AsyncPanel = %d"), Value));
		TestEqual(TEXT("Asynchronous include-only plugin"), Value, 23);
		return true;
	}));
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingCheckAutoPCM")))
	{
		AddCommand(new FFunctionLatentCommand([this, Start = FPlatformTime::Seconds()]()
		{
			const auto Status = ClingPcm::GetActivity(ClingPcm::EQueue::Imports);
			if (Status.IsActive() && FPlatformTime::Seconds() - Start < 100.) return false;
			TestTrue(*FString::Printf(TEXT("Project PCM generation completed or already warm (%s)"), *Status.Error),
				Status.Phase == ClingPcm::EPhase::Idle || Status.Phase == ClingPcm::EPhase::Ready);
			return true;
		}));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptTextRecoveryTest, "UECling.ScriptBlueprint.TextualRecovery",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptTextRecoveryTest::RunTest(const FString&)
{
	using namespace ClingModuleTest;
	// The isolated project installs tests/fixtures/SbpTextOnly.h under
	// ClingWidgetLab/Public/Lab. Never write into a real user's modules.
	if (!Enabled() || !FParse::Param(FCommandLine::Get(), TEXT("ClingTextRecoveryFixture"))) return true;
	TStrongObjectPtr<UClingScriptBlueprint> BP(Create(UObject::StaticClass(), TEXT("BP_TextRecovery")));
	if (!BP) return false;
	FString Probe = TEXT("#include \"Lab/SbpTextOnly.h\"\n") + FClingScriptDocument::Read(*BP);
	int32 End = INDEX_NONE;
	if (!Probe.FindLastChar('}', End)) return false;
	Probe.InsertAt(End, TEXT("\n    UFUNCTION(BlueprintCallable)\n    int32 CheckRecovery() { return 71; }\n"));
	if (!Publish(*this, *BP, Probe)) return false;
	TStrongObjectPtr<UObject> Instance(NewObject<UObject>(GetTransientPackage(), BP->GeneratedClass));
	AddCommand(new FFunctionLatentCommand([this, BP, Instance, Probe, Start = FPlatformTime::Seconds()]()
	{
		if (ClingPcm::GetActivity(ClingPcm::EQueue::Imports).IsActive() && FPlatformTime::Seconds() - Start < 80.) return false;
		for (const int32 Expected : {72, 73})
		{
			const FString Edit = Probe.Replace(TEXT("return 71;"),
				*FString::Printf(TEXT("return FClingTextOnly::Value() + %d;"), Expected - 72));
			if (!ClingModuleTest::Publish(*this, *BP, Edit)) return true;
			const FString Detail = BP->GetCompilerDetail();
			TestTrue(TEXT("Retry then bypass this generation"), Detail.Contains(
				Expected == 72 ? TEXT("Retried optional module headers as text") : TEXT("SBP PCM rejected")));
			int32 Value = 0;
			Instance->ProcessEvent(Instance->FindFunctionChecked(TEXT("CheckRecovery")), &Value);
			TestEqual(TEXT("Text-only symbol works on original instance"), Value, Expected);
			AddInfo(FString::Printf(TEXT("Text recovery = %d. %s"), Value, *Detail));
		}
		return true;
	}));
	return true;
}

#endif
