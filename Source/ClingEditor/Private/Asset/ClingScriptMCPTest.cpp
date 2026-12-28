// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Asset/SClingScriptViews.h"
#include "Asset/ClingScriptMCP.h"
#include "ClingScriptBlueprint.h"
#include "ClingFileScriptWorkspace.h"
#include "Editor.h"
#include "UObject/Script.h"
#include "UObject/UnrealType.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "UObject/StrongObjectPtr.h"
#include "Widgets/Text/SMultiLineEditableText.h"

// The external test driver talks to the actual stdio server. This test only
// observes UE state. No commands, filenames or source are read from the driver.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptMCPTest, "UECling.ScriptBlueprint.MCP",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FClingScriptMCPTest::RunTest(const FString&)
{
	FString Token;
	FGuid Id;
	const bool bNative = FParse::Param(FCommandLine::Get(), TEXT("ClingMCPNative"));
	if (!FApp::IsUnattended() || (bNative ? !ClingFileScripts::SourceDirectory().StartsWith(TEXT("NativeMcp")) :
		!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) ||
		!FParse::Value(FCommandLine::Get(), TEXT("ClingMCPProbe="), Token) || !FGuid::ParseExact(Token, EGuidFormats::Digits, Id))
	{
		AddInfo(TEXT("Use a fresh -ClingMCPProbe=<GUID> with the Script Blueprint MCP client test."));
		return true;
	}
	const bool bReopen = FParse::Param(FCommandLine::Get(), TEXT("ClingMCPReopen"));
	const FString Signal = FPaths::ProjectSavedDir() / TEXT("Automation/UEClingMCP") / Token;
	const FString Path = TEXT("/Game/ClingMCP_") + Token + TEXT("/BP_Consumer.BP_Consumer");
	UE_LOG(LogTemp, Display, TEXT("ClingMCPProbe ready %s"), *Token);
	AddCommand(new FFunctionLatentCommand([this, Signal, Path, bReopen, bNative, Token, bChecked = false, View = TSharedPtr<SClingScriptViews>(),
		Instance = TStrongObjectPtr<UObject>(), Timeout = FPlatformTime::Seconds() + 160.]() mutable
	{
		if (FPlatformTime::Seconds() > Timeout || FPaths::FileExists(Signal + TEXT(".abort")))
		{
			AddError(TEXT("External Script Blueprint client failed or timed out."));
			return true;
		}
		if (IsGarbageCollecting() || UE::IsSavingPackage()) return false;
		const bool bDone = FPaths::FileExists(Signal + TEXT(".done"));
		auto* BP = FindObject<UClingScriptBlueprint>(nullptr, *Path);
		if (!BP)
		{
			if (bDone) AddError(TEXT("The client did not address the requested asset."));
			return bDone;
		}
		if (!View && (!bReopen || bDone))
		{
			View = SNew(SClingScriptViews, BP);
			View->ShowText();
			View->Adding = 1;
			TestFalse(TEXT("A pending form blocks external edits"), SClingScriptViews::CanApplyExternalEdit(*BP));
			View->Adding = 0;
		}
		// Exercise an edit in the actual widget between launch and publication.
		if (View && BP->bHasMethodDraft && BP->MethodDraft.Contains(TEXT("Value + 88")) && ClingScriptMCP::IsCompiling(*BP))
		{
			View->Code->GetTextWidget()->SetText(FText::FromString(BP->MethodDraft.Replace(TEXT("Value + 88"), TEXT("Value + 89"))));
			TestTrue(TEXT("The draft changed during compilation"), BP->MethodDraft.Contains(TEXT("Value + 89")));
		}
		const bool bVerifyOld = !bChecked && !bReopen && FPaths::FileExists(Signal + TEXT(".failed"));
		if (!bVerifyOld && !bDone) return false;
		if (!Instance) Instance.Reset(NewObject<UObject>(GetTransientPackage(), BP->GeneratedClass));
		int32 Value = 0;
		TestTrue(TEXT("Callable binding in this actual editor"), BP->InvokeMethod(Instance.Get(), 40, Value));
		TestEqual(TEXT("Published implementation"), Value, bVerifyOld ? 41 : 42);
		TestTrue(TEXT("Already-open source editor sees the same C++"),
			View->Code && View->Code->GetText().ToString().Replace(TEXT("\r\n"), TEXT("\n")).Equals(
				FClingScriptDocument::Read(*BP), ESearchCase::CaseSensitive));
		if (bVerifyOld)
		{
			TestTrue(TEXT("Failed draft and prior implementation coexist"), BP->bHasMethodDraft && BP->HasCompiledMethod());
			bChecked = true;
			UE_LOG(LogTemp, Display, TEXT("ClingMCPProbe old=%d"), Value);
			return false;
		}
		TestTrue(TEXT("Saved accepted document and finished the failure check"),
			(bChecked || bReopen) && !BP->bHasMethodDraft && !BP->GetOutermost()->IsDirty());
		if (bNative)
		{
			const FString Name = TEXT("BP_Native_") + Token.Left(10);
			const FString NativePath = (TEXT("/Game/ClingMCP_") + Token) / (Name + TEXT(".") + Name);
			auto* Native = FindObject<UClingScriptBlueprint>(nullptr, *NativePath);
			if (!TestTrue(TEXT("MCP created a native class"), Native && !Native->bNativeMethod &&
				!Native->NativeScriptHeader.IsEmpty() && Native->ParentClass && Native->ParentClass->HasAnyClassFlags(CLASS_Native) &&
				Native->GeneratedClass && Native->GeneratedClass->GetSuperClass() == Native->ParentClass.Get())) return true;
			auto* Object = NewObject<UObject>(GetTransientPackage(), Native->GeneratedClass);
			auto* Method = Object->FindFunction(TEXT("Probe"));
			if (!TestTrue(TEXT("UHT published the MCP method"), Method && Method->NumParms == 1 &&
				Method->HasAnyFunctionFlags(FUNC_Native) && CastField<FIntProperty>(Method->GetReturnProperty()))) return true;
			FEditorScriptExecutionGuard Guard;
			int32 Result = 0;
			Object->ProcessEvent(Method, &Result);
			TestEqual(TEXT("MCP native result"), Result, 43);
			UE_LOG(LogTemp, Display, TEXT("ClingMCPProbe native=%d reopened=%d"), Result, bReopen);
		}
		UE_LOG(LogTemp, Display, TEXT("ClingMCPProbe final=%d reopened=%d class=%s"), Value, bReopen, *GetPathNameSafe(BP->GeneratedClass.Get()));
		return true;
	}));
	return true;
}
#endif
