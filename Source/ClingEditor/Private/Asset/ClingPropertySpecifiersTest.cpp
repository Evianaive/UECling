#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingMethodDeclarationReader.h"
#include "Asset/ClingScriptBlueprintFactory.h"
#include "ClingScriptBlueprint.h"
#include "EdGraphSchema_K2.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "UObject/UnrealType.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingPropertySyntaxTest, "UECling.ScriptBlueprint.PropertySyntax",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingPropertySyntaxTest::RunTest(const FString&)
{
	using EOwner = FClingPropertySpecifiers::EOwner;
	auto Parse = [&](const FString& Text, FClingPropertySpecifiers& Result, FString& Error,
		EOwner Owner = EOwner::ScriptBlueprint)
	{
		FClingMethodDeclarationReader Reader(Text, Error);
		return Result.Read(Reader, Owner) && Reader.Expect(TEXT("int32"));
	};
	for (const auto& Pair : TMap<FString, uint64>{
		{TEXT("()"), 0},
		{TEXT("(BlueprintReadWrite)"), CPF_BlueprintVisible},
		{TEXT("(BlueprintReadOnly, VisibleInstanceOnly)"), CPF_BlueprintVisible | CPF_BlueprintReadOnly |
			CPF_Edit | CPF_EditConst | CPF_DisableEditOnTemplate},
		{TEXT("(editanywhere, // note\n BlueprintReadWrite)"), CPF_Edit | CPF_BlueprintVisible},
		{TEXT("(NonTransactional, SaveGame, SkipSerialization)"), CPF_NonTransactional | CPF_SaveGame | CPF_SkipSerialization},
		{TEXT("(NoClear, SimpleDisplay, Interp)"), CPF_NoClear | CPF_SimpleDisplay | CPF_Interp | CPF_Edit | CPF_BlueprintVisible},
		{TEXT("(Transient, DuplicateTransient, TextExportTransient)"), CPF_Transient | CPF_DuplicateTransient | CPF_TextExportTransient}})
	{
		FClingPropertySpecifiers Result;
		FString Error;
		if (!Parse(Pair.Key + TEXT(" int32"), Result, Error)) { AddError(Error); return false; }
		TestEqual(*Pair.Key, Result.Flags, Pair.Value);
	}
	{
		FClingPropertySpecifiers Result;
		FString Error;
		if (!Parse(TEXT("(meta=(CustomFlag, ToolTip=\"Damage, (final) \\\"A\\\"\", ClampMin=-1.25, Toggle=true),")
			TEXT(" Category = \"Combat|Stats\", BlueprintReadOnly, EditDefaultsOnly) int32"), Result, Error))
		{
			AddError(Error);
			return false;
		}
		TestTrue(TEXT("Bare metadata key"), Result.Metadata.Contains(TEXT("CustomFlag")) &&
			Result.Metadata.FindRef(TEXT("CustomFlag")).IsEmpty());
		TestEqual(TEXT("Quoted punctuation"), Result.Metadata.FindRef(TEXT("ToolTip")), FString(TEXT("Damage, (final) \"A\"")));
		TestEqual(TEXT("Signed value"), Result.Metadata.FindRef(TEXT("ClampMin")), FString(TEXT("-1.25")));
		TestEqual(TEXT("Unquoted boolean"), Result.Metadata.FindRef(TEXT("Toggle")), FString(TEXT("TRUE")));
	}
	for (const auto& Pair : TMap<FString, FString>{
		{TEXT("(BlueprintAssignable, BlueprintAssignable)"), TEXT("Duplicate")},
		{TEXT("(BlueprintAssignable=true)"), TEXT("takes no value")},
		{TEXT("(EditAnywhere, VisibleDefaultsOnly)"), TEXT("VisibleDefaultsOnly")},
		{TEXT("(BlueprintReadOnly, BlueprintReadWrite)"), TEXT("BlueprintReadWrite")},
		{TEXT("(SaveGame, savegame)"), TEXT("Duplicate")},
		{TEXT("(meta=(ToolTip=\"A\", tooltip=\"B\"))"), TEXT("Duplicate")},
		{TEXT("(Category=\"UI\", meta=(Category=Other))"), TEXT("Category")},
		{TEXT("(EditAnywhere=true)"), TEXT("takes no value")},
		{TEXT("(Category)"), TEXT("Category")},
		{TEXT("(meta=(DisplayName=))"), TEXT("value")},
		{TEXT("(meta=(ToolTip=\"oops)"), TEXT("Expected")},
		{TEXT("(EditAnyway)"), TEXT("EditAnyway")},
		{TEXT("(ReplicatedUsing=OnRep_Score)"), TEXT("ReplicatedUsing")},
		{TEXT("(meta=(BlueprintGetter=GetScore))"), TEXT("BlueprintGetter")},
		{TEXT("(EditAnywhere,)"), TEXT("specifier")}})
	{
		FClingPropertySpecifiers Result;
		FString Error;
		const bool bOk = Parse(TEXT("\n") + Pair.Key + TEXT(" int32"), Result, Error);
		TestTrue(*(Pair.Key + TEXT(" -> ") + Error), !bOk && Error.StartsWith(TEXT("Line 2:")) && Error.Contains(Pair.Value));
	}
	for (const TCHAR* Option : {TEXT("BlueprintAssignable"), TEXT("BlueprintCallable"), TEXT("BlueprintAuthorityOnly")})
	{
		FClingPropertySpecifiers Result;
		FString Error;
		TestFalse(Option, Parse(FString::Printf(TEXT("(%s) int32"), Option), Result, Error, EOwner::ScriptStruct));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingPropertySpecifiersTest, "UECling.ScriptBlueprint.PropertySpecifiers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingPropertySpecifiersTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Use -ClingScriptMethodTest to compile properties and verify K2 and the Worker."));
		return true;
	}
	auto* Factory = NewObject<UClingScriptBlueprintFactory>();
	const FName Name(*(TEXT("BP_Properties_") + FGuid::NewGuid().ToString(EGuidFormats::Digits)));
	TStrongObjectPtr<UClingScriptBlueprint> BP(Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(
		UClingScriptBlueprint::StaticClass(), GetTransientPackage(), Name, RF_Transient | RF_Transactional, nullptr, GWarn)));
	if (!TestNotNull(TEXT("Blueprint fixture"), BP.Get())) return false;
	const FString ScoreOptions = TEXT("BlueprintReadOnly, /* intentionally reordered */\n")
		TEXT(" Category = \"Tuning|Stats\", SaveGame, EditDefaultsOnly,\n")
		TEXT(" meta=(DisplayName=\"Player score\", ToolTip=\"Points, before bonus (max 50)\", ClampMin=\"0\", UIMax=50)");
	const FString Source = FClingScriptDocument::EmptyClass(*BP).Replace(TEXT("};"), TEXT("")) +
		TEXT("UPROPERTY(") + ScoreOptions + TEXT(") int32 Score{ 7 /* base */ };\n")
		TEXT("UPROPERTY() int32 NativeOnlyCounter = {3};\n")
		TEXT("UPROPERTY(VisibleInstanceOnly, Category=Session, Transient) int32 LastTick{};\n")
		TEXT("UPROPERTY(VisibleAnywhere, BlueprintReadOnly, Category=\"Tuning\") bool bArmed = true;\n")
		TEXT("UPROPERTY(EditInstanceOnly, Category=Session, BlueprintReadWrite, AdvancedDisplay,\n")
		TEXT(" meta=(EditCondition=\"bArmed\", EditConditionHides, ExposeOnSpawn=true)) int32 Ammo = 5;\n")
		TEXT("UPROPERTY(BlueprintReadWrite, VisibleDefaultsOnly, Category=\"Misc\") FString Title;\n")
		TEXT("UPROPERTY(EditAnywhere, Category=Inventory, EditFixedSize) TArray<int32> Indices;\n")
		TEXT("UFUNCTION(BlueprintCallable) int32 Award(int32 Points) { Score += Points; return Score + ++NativeOnlyCounter; }\n};\n");
	FString Error;
	auto Compile = [&](const FString& Text)
	{
		FClingScriptDocument::SetDraft(*BP, Text);
		if (FClingScriptDocument::Compile(*BP, Error)) return true;
		AddError(Error);
		return false;
	};
	FClingScriptDocument Doc;
	if (!FClingScriptDocument::Parse(*BP, Source, Doc, Error)) { AddError(Error); return false; }
	TestTrue(TEXT("Edit within braces keeps comments"), Doc.Replace(*Doc.Find(TEXT("Score")), TEXT("12"))
		.Contains(TEXT("Score{ 12 /* base */ };")));
	TestTrue(TEXT("Insert into empty braces"), Doc.Replace(*Doc.Find(TEXT("LastTick")), TEXT("2")).Contains(TEXT("LastTick{2};")));
	TestFalse(TEXT("An empty assignment is not an initializer"), FClingScriptDocument::Parse(*BP,
		Source.Replace(TEXT("LastTick{}"), TEXT("LastTick = ")), Doc, Error));
	if (!Compile(Source) || !TestEqual(TEXT("Seven declared properties"), BP->NewVariables.Num(), 7)) return false;
	const uint64 Mask = CPF_Edit | CPF_EditConst | CPF_DisableEditOnTemplate | CPF_DisableEditOnInstance |
		CPF_BlueprintVisible | CPF_BlueprintReadOnly | CPF_SaveGame | CPF_Transient | CPF_AdvancedDisplay |
		CPF_ExposeOnSpawn | CPF_EditFixedSize;
	const TMap<FName, uint64> Expected = {
		{TEXT("Score"), CPF_BlueprintVisible | CPF_BlueprintReadOnly | CPF_SaveGame | CPF_Edit | CPF_DisableEditOnInstance},
		{TEXT("NativeOnlyCounter"), 0},
		{TEXT("LastTick"), CPF_Edit | CPF_EditConst | CPF_DisableEditOnTemplate | CPF_Transient},
		{TEXT("bArmed"), CPF_Edit | CPF_EditConst | CPF_BlueprintVisible | CPF_BlueprintReadOnly},
		{TEXT("Ammo"), CPF_Edit | CPF_DisableEditOnTemplate | CPF_BlueprintVisible | CPF_AdvancedDisplay | CPF_ExposeOnSpawn},
		{TEXT("Title"), CPF_BlueprintVisible | CPF_Edit | CPF_EditConst | CPF_DisableEditOnInstance},
		{TEXT("Indices"), CPF_Edit | CPF_EditFixedSize}};
	UClass* Reference = nullptr;
	FString ReferencePath;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingPropertyReference="), ReferencePath))
	{
		Reference = FindObject<UClass>(nullptr, *ReferencePath);
		if (!TestNotNull(TEXT("Loaded native UHT reference"), Reference)) return false;
	}
	for (UClass* Class : {BP->GeneratedClass.Get(), BP->SkeletonGeneratedClass.Get()})
	{
		if (!TestNotNull(TEXT("K2 class"), Class)) return false;
		for (const auto& Pair : Expected)
		{
			const auto* Property = FindFProperty<FProperty>(Class, Pair.Key);
			if (!TestNotNull(*Pair.Key.ToString(), Property)) return false;
			TestEqual(*(Class->GetName() + TEXT(".") + Pair.Key.ToString()), uint64(Property->GetPropertyFlags()) & Mask, Pair.Value);
			if (Reference)
			{
				const auto* Native = FindFProperty<FProperty>(Reference, Pair.Key);
				if (!TestNotNull(*Pair.Key.ToString(), Native)) return false;
				TestEqual(TEXT("UHT flags"), uint64(Property->GetPropertyFlags()) & Mask, uint64(Native->GetPropertyFlags()) & Mask);
				for (const FName Key : {FName(TEXT("Category")), FName(TEXT("DisplayName")), FName(TEXT("ToolTip")),
					FName(TEXT("ClampMin")), FName(TEXT("UIMax")), FName(TEXT("EditCondition")), FName(TEXT("EditConditionHides")),
					FName(TEXT("ExposeOnSpawn"))})
				{
					if (!Native->HasMetaData(Key)) continue;
					const FString Label = Pair.Key.ToString() + TEXT(".") + Key.ToString();
					TestTrue(*Label, Property->HasMetaData(Key));
					TestEqual(*Label, Property->GetMetaData(Key), Native->GetMetaData(Key));
				}
			}
		}
		const auto* Score = FindFProperty<FProperty>(Class, TEXT("Score"));
		TestEqual(TEXT("Category"), Score->GetMetaData(TEXT("Category")), FString(TEXT("Tuning|Stats")));
		TestEqual(TEXT("Display name"), Score->GetMetaData(TEXT("DisplayName")), FString(TEXT("Player score")));
		TestEqual(TEXT("Tooltip"), Score->GetMetaData(TEXT("ToolTip")), FString(TEXT("Points, before bonus (max 50)")));
		TestEqual(TEXT("Numeric metadata"), Score->GetMetaData(TEXT("UIMax")), FString(TEXT("50")));
	}
	auto Invoke = [&]()
	{
		UObject* Instance = NewObject<UObject>(GetTransientPackage(), BP->GeneratedClass);
		int32 Result = 0;
		return BP->InvokeNamedMethod(Instance, TEXT("Award"), 2, Result) && Result == 13;
	};
	TestTrue(TEXT("C++ writes BlueprintReadOnly and graph-hidden fields"), Invoke());
	const FGuid Guid = BP->NewVariables[0].VarGuid;
	BP->NewVariables[0].SetMetaData(TEXT("ExtraEditorKey"), TEXT("keep"));
	const FString Updated = Source.Replace(*ScoreOptions, TEXT("BlueprintReadWrite, EditAnywhere"));
	if (!Compile(Updated)) return false;
	TestTrue(TEXT("Preserve field identity"), Guid == BP->NewVariables[0].VarGuid);
	for (UClass* Class : {BP->GeneratedClass.Get(), BP->SkeletonGeneratedClass.Get()})
	{
		const auto* Score = FindFProperty<FProperty>(Class, TEXT("Score"));
		if (!TestNotNull(TEXT("Updated property"), Score)) return false;
		TestEqual(TEXT("Specifier-only update"), uint64(Score->GetPropertyFlags()) & Mask, uint64(CPF_Edit | CPF_BlueprintVisible));
		TestTrue(TEXT("Removed only metadata owned by the source"), !Score->HasMetaData(TEXT("ClampMin")) &&
			!Score->HasMetaData(TEXT("UIMax")) && !Score->HasMetaData(TEXT("ToolTip")) &&
			Score->GetMetaData(TEXT("ExtraEditorKey")) == TEXT("keep") &&
			Score->GetMetaData(TEXT("Category")) == UEdGraphSchema_K2::VR_DefaultCategory.ToString() &&
			Score->GetMetaData(TEXT("DisplayName")) == TEXT("Score"));
	}
	const FGuid Revision = BP->MethodRevision;
	FClingScriptDocument::SetDraft(*BP, Updated.Replace(TEXT("BlueprintReadWrite, EditAnywhere"), TEXT("EditAnywhere, VisibleAnywhere")));
	TestFalse(TEXT("Conflicting draft fails"), FClingScriptDocument::Compile(*BP, Error));
	TestTrue(TEXT("Last good revision survives"), BP->MethodRevision == Revision && BP->MethodDocument == Updated &&
		!BP->NewVariables[0].HasMetaData(TEXT("ClampMin")) && Invoke());
	const FString WithObject = Updated.Replace(TEXT("public:"), TEXT("public:\nUPROPERTY() TObjectPtr<UObject> Focus = nullptr;\n")
		TEXT("UPROPERTY() FName Label = NAME_None;\nUPROPERTY() FVector Point = FVector::ZeroVector;"));
	if (!Compile(WithObject)) return false;
	auto* Ref = FindFProperty<FObjectPropertyBase>(BP->GeneratedClass, TEXT("Focus"));
	if (!TestNotNull(TEXT("Object reference field"), Ref)) return false;
	Ref->SetObjectPropertyValue_InContainer(BP->GeneratedClass->GetDefaultObject(), UObject::StaticClass());
	if (!Compile(WithObject)) return false;
	Ref = FindFProperty<FObjectPropertyBase>(BP->GeneratedClass, TEXT("Focus"));
	TestTrue(TEXT("Explicit nullptr clears the CDO reference"), Ref &&
		Ref->GetObjectPropertyValue_InContainer(BP->GeneratedClass->GetDefaultObject()) == nullptr);
	AddInfo(FString::Printf(TEXT("Verified seven properties on both K2 classes, native reference=%s"), *GetNameSafe(Reference)));
	return true;
}

#endif
