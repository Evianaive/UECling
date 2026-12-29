#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS

#include "Asset/ClingScriptStruct.h"
#include "Asset/ClingScriptStructFactory.h"
#include "AssetToolsModule.h"
#include "Asset/ClingStructDocument.h"
#include "Asset/ClingStructLibrary.h"
#include "Asset/ClingStructEditor.h"
#include "Asset/ClingViewTestUtils.h"
#include "SlateWidgets/ClingCodeEditor.h"
#include "Widgets/Docking/SDockTab.h"
#include "Widgets/Input/SSearchBox.h"
#include "Widgets/Text/SMultiLineEditableText.h"
#include "Misc/ScopeExit.h"
#include "Asset/ClingScriptIncludes.h"
#include "ClingFileScriptWorkspace.h"
#include "EdGraphSchema_K2.h"
#include "Editor.h"
#include "Engine/Blueprint.h"
#include "Engine/DataTable.h"
#include "Engine/World.h"
#include "K2Node_CallFunction.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "K2Node_VariableGet.h"
#include "Kismet/BlueprintFunctionLibrary.h"
#include "Factories/DataAssetFactory.h"
#include "GameFramework/Actor.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/App.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/DataValidation.h"
#include "Misc/FileHelper.h"
#include "Misc/PackageName.h"
#include "PropertyCustomizationHelpers.h"
#include "StructUtils/UserDefinedStruct.h"
#include "Subsystems/AssetEditorSubsystem.h"
#include "UObject/SavePackage.h"
#include "UObject/StructOnScope.h"
#include "UObject/UObjectIterator.h"
#include "UObject/UnrealType.h"

namespace ClingStructTest
{
static UClingScriptStruct* Make(const TCHAR* Package)
{
	if (FPackageName::DoesPackageExist(Package)) return nullptr;
	UDataAssetFactory* Factory = NewObject<UDataAssetFactory>();
	Factory->DataAssetClass = UClingScriptStruct::StaticClass();
	return Cast<UClingScriptStruct>(Factory->FactoryCreateNew(UClingScriptStruct::StaticClass(), CreatePackage(Package),
		FName(*FPackageName::GetLongPackageAssetName(Package)), RF_Public | RF_Standalone | RF_Transactional, nullptr, nullptr));
}

static FClingStructField& Add(UClingScriptStruct& Asset, const TCHAR* Name, EClingStructField Kind)
{
	auto& Member = Asset.Fields.AddDefaulted_GetRef();
	Member.Name = Name;
	Member.Type = Kind;
	return Member;
}

static bool Save(UObject* Asset)
{
	FSavePackageArgs Args;
	Args.TopLevelFlags = RF_Public | RF_Standalone;
	const FString Path = FPackageName::LongPackageNameToFilename(Asset->GetPackage()->GetName(), FPackageName::GetAssetPackageExtension());
	return UPackage::SavePackage(Asset->GetPackage(), Asset, *Path, Args);
}

static bool TestMove(FAutomationTestBase& T)
{
	auto* Original = LoadObject<UClingScriptStruct>(nullptr, TEXT("/Game/Combat/Damage.Damage"));
	if (!T.TestNotNull(TEXT("Load previous definition"), Original)) return false;
	FText Error;
	auto* Copy = DuplicateObject<UClingScriptStruct>(Original, CreatePackage(TEXT("/Game/Inventory/ItemDamage")), TEXT("ItemDamage"));
	if (!T.TestTrue(TEXT("A duplicate gets independent authoring metadata"), Copy && Copy->CppType.IsEmpty()
		&& Copy->IncludePath.IsEmpty() && Copy->Fields.Num() == 2)) return false;
	Copy->CppType = Original->CppType;
	if (!T.TestFalse(TEXT("A copied asset cannot overwrite the original type"), Copy->GenerateHeaders(Error))) return false;
	Copy->CppType.Reset();
	Add(*Copy, TEXT("Wide"), EClingStructField::Int64);
	Add(*Copy, TEXT("Ratio"), EClingStructField::Float);
	Add(*Copy, TEXT("Weight"), EClingStructField::Double);
	Add(*Copy, TEXT("bSelected"), EClingStructField::Bool);
	Add(*Copy, TEXT("Item"), EClingStructField::Name);
	Add(*Copy, TEXT("Hint"), EClingStructField::Text);
	Add(*Copy, TEXT("Offset"), EClingStructField::Vector);
	Add(*Copy, TEXT("Orientation"), EClingStructField::Rotator);
	Add(*Copy, TEXT("Tint"), EClingStructField::LinearColor);
	if (!Copy->GenerateHeaders(Error)) { T.AddError(Error.ToString()); return false; }
	const FString Before = Copy->CppType;
	if (!T.TestEqual(TEXT("Duplicate type"), Before, FString(TEXT("FInventoryItemDamage")))) return false;
	if (!T.TestTrue(TEXT("Move in memory before saving"), Copy->Rename(TEXT("Hit"), CreatePackage(TEXT("/Game/Items/Hit")),
		REN_DontCreateRedirectors | REN_NonTransactional))) return false;
	if (!Copy->GenerateHeaders(Error)) { T.AddError(Error.ToString()); return false; }
	T.TestEqual(TEXT("Native name survives an asset move"), Copy->CppType, Before);
	T.TestEqual(TEXT("Public include follows the new path"), Copy->IncludePath, FString(TEXT("Game/Items/Hit.h")));
	const FString Scripts = FPaths::ProjectDir() / ClingFileScripts::SourceDirectory();
	FString Old, New;
	T.TestTrue(TEXT("The previous include only forwards to the new declaration"),
		FFileHelper::LoadFileToString(Old, *(Scripts / TEXT("Game/Inventory/ItemDamage.h"))) &&
		FFileHelper::LoadFileToString(New, *(Scripts / TEXT("Game/Items/Hit.h"))) &&
		Old.Contains(TEXT("#include \"Game/Items/Hit.h\"")) && !Old.Contains(TEXT(".generated.h")) &&
		New.Contains(TEXT("#include \"Hit.generated.h\"")) && New.Contains(TEXT("struct FInventoryItemDamage")));
	if (!T.TestTrue(TEXT("Save moved definition"), Save(Copy))) return false;
	T.AddInfo(TEXT("Moved /Game/Inventory/ItemDamage to /Game/Items/Hit. FInventoryItemDamage kept both includes."));
	return true;
}

static bool TestConflict(FAutomationTestBase& T, UClingScriptStruct* Asset, const TCHAR* Expected)
{
	if (!T.TestNotNull(TEXT("Conflicting definition"), Asset)) return false;
	FText Error;
	FDataValidationContext Context;
	T.TestTrue(TEXT("UE asset validation reports the conflict"),
		Asset->IsDataValid(Context) == EDataValidationResult::Invalid && Context.GetNumErrors() > 0);
	if (!T.TestFalse(TEXT("Cannot compile a conflicting definition"), Asset->GenerateHeaders(Error))) return false;
	T.AddInfo(Error.ToString());
	return T.TestTrue(TEXT("Diagnostic identifies the existing owner"), Error.ToString().Contains(Expected));
}

static void TestAutoInclude(FAutomationTestBase& T)
{
	using namespace ClingTypedScriptAssets;
	FScriptHeaderIndex Index;
	Index.Scan(FPaths::ProjectDir() / ClingFileScripts::SourceDirectory());
	TArray<FSource> Files;
	Files.AddDefaulted_GetRef().RelativePath = ClingFileScripts::SourceDirectory() / TEXT("Rules/Deep/Extra.cpp");
	const FString Use = TEXT("FCombatDamage Value;");
	const FString Expected = TEXT("#include \"Game/Combat/Damage.h\"\n");
	T.TestEqual(TEXT("An unopened Script Struct suggests its mirrored include"), FindIncludes(Files, 0, TEXT(""), Use, &Index).Insert, Expected);
	const FString Existing = TEXT("#include \"../../Game/Combat/Damage.h\"\n");
	T.TestEqual(TEXT("An existing relative include is not duplicated"), FindIncludes(Files, 0, Existing, Existing + Use, &Index).Count, 0);
	FText Error;
	if (!T.TestTrue(TEXT("Open the generated header"), LoadSource(ClingFileScripts::SourceDirectory() / TEXT("Game/Combat/Damage.h"), Files.AddDefaulted_GetRef(), Error))) return;
	T.TestEqual(TEXT("The open editor buffer suggests the same include"), FindIncludes(Files, 0, TEXT(""), Use).Insert, Expected);
	T.TestEqual(TEXT("The canonical include is not duplicated"), FindIncludes(Files, 0, Expected, Expected + Use, &Index).Count, 0);
	T.AddInfo(TEXT("Script editor auto-include uses Game/Combat/Damage.h for both disk and open buffers."));
}

static bool TestBlocked(FAutomationTestBase& T)
{
	const FString Scripts = FPaths::ProjectDir() / ClingFileScripts::SourceDirectory();
	const FString Occupied = Scripts / TEXT("Game/Blocked/Clash.h");
	FString Text;
	if (!T.TestTrue(TEXT("Handwritten fixture exists"), FFileHelper::LoadFileToString(Text, *Occupied)
		&& Text == TEXT("// UECling manual test file\n"))) return false;
	auto* Asset = Make(TEXT("/Game/Blocked/Clash"));
	if (!T.TestNotNull(TEXT("New conflicting asset"), Asset)) return false;
	Add(*Asset, TEXT("Number"), EClingStructField::Int32);
	FText Error;
	T.TestFalse(TEXT("Preserve the manual file"), Asset->GenerateHeaders(Error));
	FString After;
	T.TestTrue(TEXT("No partial output after a collision"), FFileHelper::LoadFileToString(After, *Occupied) && Text == After);
	T.AddInfo(Error.ToString());
	auto Check = [&](const TCHAR* Package, const TCHAR* Owner, const TCHAR* Type = TEXT(""))
	{
		auto* Other = Make(Package);
		if (!Other) return false;
		Other->CppType = Type;
		Add(*Other, TEXT("TestNumber"), EClingStructField::Int32);
		return TestConflict(T, Other, Owner);
	};
	if (!Check(TEXT("/Game/Blocked/Actor"), TEXT("GameFramework/Actor.h")) ||
		!Check(TEXT("/Game/Blocked/StructMirrorProbe"), TEXT("Probe/StructMirrorProbe.h"))) return false;
	if (FPackageName::DoesPackageExist(TEXT("/Game/Reserved/SkillCost")))
	{
		T.TestNull(TEXT("The reserved asset is not loaded"), FindObject<UClingScriptStruct>(nullptr, TEXT("/Game/Reserved/SkillCost.SkillCost")));
		if (!Check(TEXT("/Game/Blocked/SkillCost"), TEXT("/Game/Reserved/SkillCost")) ||
			!Check(TEXT("/Game/Blocked/OtherCost"), TEXT("/Game/Reserved/SkillCost"), TEXT("FReservedSkillPrice"))) return false;
		T.TestNull(TEXT("Name lookup did not load the reserved asset"), FindObject<UClingScriptStruct>(nullptr, TEXT("/Game/Reserved/SkillCost.SkillCost")));
		T.AddInfo(TEXT("Unloaded asset reserved both the filename and its explicit C++ type without any generated header."));
	}
	auto* Published = LoadObject<UClingScriptStruct>(nullptr, TEXT("/Game/Combat/Damage.Damage"));
	if (!T.TestTrue(TEXT("Original field for protection tests"), Published && Published->Fields.Num() == 2 &&
		Published->Fields[1].Name == TEXT("Label"))) return false;
	const FString Native = Scripts / TEXT("Game/Combat/Damage.h");
	if (!T.TestTrue(TEXT("Original native header is readable"), FFileHelper::LoadFileToString(Text, *Native))) return false;
	const auto Original = Published->Fields;
	Published->Fields[1].Name = TEXT("Description");
	T.TestFalse(TEXT("Block unredirected rename"), Published->GenerateHeaders(Error));
	T.TestTrue(TEXT("Identify the missing redirect"), Error.ToString().Contains(TEXT("PropertyRedirects")));
	T.AddInfo(Error.ToString());
	Published->Fields = Original;
	Published->Fields[1].bArray = true;
	T.TestFalse(TEXT("Block incompatible property type"), Published->GenerateHeaders(Error));
	Published->Fields.Pop();
	T.TestFalse(TEXT("Block silent deletion"), Published->GenerateHeaders(Error));
	Published->Fields = Original;
	T.TestTrue(TEXT("No saved data or header changes on rejection"), FFileHelper::LoadFileToString(After, *Native) && Text == After);
	T.AddInfo(TEXT("Rejected missing redirect, array conversion and deletion before replacing the header."));
	return true;
}

// A disposable Editor makes one change at a time. Never install a session type on a saved asset.
static UScriptStruct* FindSessionType(FName Name)
{
	for (TObjectIterator<UScriptStruct> It; It; ++It)
	{
		if (It->GetFName() == Name && It->GetPackage()->GetName().StartsWith(TEXT("/Script/UEClingSession_"))) return *It;
	}
	return nullptr;
}

static bool ChangeLayout(FAutomationTestBase& T, bool bRestore)
{
	auto* A = LoadObject<UClingScriptStruct>(nullptr, TEXT("/Game/Combat/Damage.Damage"));
	if (!T.TestTrue(TEXT("Only change the dedicated two-field fixture"), A && A->CppType == TEXT("FCombatDamage")
		&& A->Fields.Num() == (bRestore ? 3 : 2) && A->Fields[0].Name == TEXT("Amount") && A->Fields[1].Name == TEXT("Label"))) return false;
	if (!bRestore && FParse::Param(FCommandLine::Get(), TEXT("ClingStructRename")))
	{
		A->Fields[1].Name = TEXT("Description");
	}
	else if (bRestore)
	{
		if (!T.TestEqual(TEXT("Restore only the field we added"), A->Fields.Last().Name, FString(TEXT("Revision")))) return false;
		A->Fields.Pop();
	}
	else
	{
		Add(*A, TEXT("Revision"), EClingStructField::String).InitialString = TEXT("new layout");
	}
	FText Error;
	if (!A->GenerateHeaders(Error)) { T.AddError(Error.ToString()); return false; }
	return true;
}

static void TestOldValue(FAutomationTestBase& T)
{
	auto* BP = FindObject<UBlueprint>(nullptr, TEXT("/Game/Proof/BP_StructHolder.BP_StructHolder"));
	const auto* Prop = BP && BP->GeneratedClass ? FindFProperty<FStructProperty>(BP->GeneratedClass, TEXT("Payload")) : nullptr;
	UScriptStruct* Old = Prop ? Prop->Struct.Get() : nullptr;
	UScriptStruct* Candidate = FindSessionType(TEXT("CombatDamage"));
	const bool bRename = FParse::Param(FCommandLine::Get(), TEXT("ClingStructRename"));
	if (!T.TestTrue(TEXT("Blueprint still uses its old layout"), Old && Candidate && Candidate != Old
		&& Old->GetPackage()->GetName() == FString::Printf(TEXT("/Script/%sScripts"), FApp::GetProjectName())
		&& (bRename ? Candidate->GetStructureSize() == Old->GetStructureSize() : Candidate->GetStructureSize() > Old->GetStructureSize())
		&& !FindFProperty<FStrProperty>(Old, TEXT("Revision")))) return;
	const auto* Amount = FindFProperty<FIntProperty>(Old, TEXT("Amount"));
	const auto* Label = FindFProperty<FStrProperty>(Old, TEXT("Label"));
	const auto* Revision = FindFProperty<FStrProperty>(Candidate, bRename ? TEXT("Description") : TEXT("Revision"));
	if (!T.TestTrue(TEXT("Old and new fields found"), Amount && Label && Revision)) return;
	const uint8* OldValue = Prop->ContainerPtrToValuePtr<uint8>(BP->GeneratedClass->GetDefaultObject());
	T.TestEqual(TEXT("Old Blueprint still has its override"), Amount->GetPropertyValue_InContainer(OldValue), 91);
	T.TestEqual(TEXT("Old Blueprint string intact"), Label->GetPropertyValue_InContainer(OldValue), FString(TEXT("saved override")));
	FStructOnScope Updated(Candidate);
	if (bRename)
	{
		T.AddInfo(FString::Printf(TEXT("Renamed Label to Description in a session type, both %d bytes. Old Blueprint keeps its override."),
			Candidate->GetStructureSize()));
		return;
	}
	T.TestEqual(TEXT("New instance has new default"), Revision->GetPropertyValue_InContainer(Updated.GetStructMemory()), FString(TEXT("new layout")));
	T.AddInfo(FString::Printf(TEXT("Layout edit: %d -> %d bytes. Old Blueprint=91, saved override. New Revision=new layout."),
		Old->GetStructureSize(), Candidate->GetStructureSize()));
}

static bool TestRegistered(FAutomationTestBase& T, bool bConsumer, bool bReload)
{
	const FString Root = FString::Printf(TEXT("/Script/%sScripts."), FApp::GetProjectName());
	auto* Combat = FindObject<UScriptStruct>(nullptr, *(Root + TEXT("CombatDamage")));
	auto* UI = FindObject<UScriptStruct>(nullptr, *(Root + TEXT("UIDamageView")));
	auto* Packet = FindObject<UScriptStruct>(nullptr, *(Root + TEXT("SharedPacket")));
	if (!T.TestNotNull(TEXT("Combat struct"), Combat) || !T.TestNotNull(TEXT("UI struct"), UI)
		|| !T.TestNotNull(TEXT("Nested struct"), Packet)) return false;
	auto* Ordinary = LoadObject<UUserDefinedStruct>(nullptr, TEXT("/UECling/TestBPStruct.TestBPStruct"));
	if (!T.TestNotNull(TEXT("Ordinary Blueprint struct"), Ordinary)) return false;
	T.TestNull(TEXT("Standard Blueprint struct has no C++ ops"), Ordinary->GetCppStructOps());
	T.TestTrue(TEXT("Distinct native types with C++ ops"), Combat != UI && Combat->GetCppStructOps() && UI->GetCppStructOps()
		&& Packet->GetCppStructOps() && !Combat->IsA<UUserDefinedStruct>());
	T.TestTrue(TEXT("Can select native type as a Blueprint variable"), UEdGraphSchema_K2::IsAllowableBlueprintVariableType(Combat));
	auto* Hit = FindFProperty<FStructProperty>(Packet, TEXT("Hit"));
	auto* Items = FindFProperty<FArrayProperty>(Packet, TEXT("Items"));
	auto* Element = Items ? CastField<FStructProperty>(Items->Inner) : nullptr;
	auto* Amount = FindFProperty<FIntProperty>(Combat, TEXT("Amount"));
	const bool bReadRename = FParse::Param(FCommandLine::Get(), TEXT("ClingStructReadRenamed"));
	auto* Label = FindFProperty<FStrProperty>(Combat, bReadRename ? TEXT("Description") : TEXT("Label"));
	if (!T.TestTrue(TEXT("Nested by value and array use the same reflected types"), Hit && Hit->Struct == Combat
		&& Element && Element->Struct == UI && Amount && Label)) return false;
	FStructOnScope Original(Combat);
	FStructOnScope Copy(Combat);
	auto* Src = Original.GetStructMemory();
	auto* Dst = Copy.GetStructMemory();
	T.TestEqual(TEXT("Integer default"), Amount->GetPropertyValue_InContainer(Src), 37);
	T.TestEqual(TEXT("Escaped default"), Label->GetPropertyValue_InContainer(Src), FString(TEXT("A\"B\\C\nD")));
	Combat->CopyScriptStruct(Dst, Src);
	Label->SetPropertyValue_InContainer(Src, TEXT("changed"));
	T.TestEqual(TEXT("Independent copy of string"), Label->GetPropertyValue_InContainer(Dst), FString(TEXT("A\"B\\C\nD")));
	T.AddInfo(FString::Printf(TEXT("Ordinary=%s ops=0, native=%s ops=1, bytes=%d, array=%s"),
		*Ordinary->GetPathName(), *Combat->GetPathName(), Combat->GetStructureSize(), *UI->GetPathName()));
	if (FPackageName::DoesPackageExist(TEXT("/Game/Items/Hit")))
	{
		auto* Moved = FindObject<UScriptStruct>(nullptr, *(Root + TEXT("InventoryItemDamage")));
		if (!Moved && FParse::Param(FCommandLine::Get(), TEXT("ClingStructMove"))) Moved = FindSessionType(TEXT("InventoryItemDamage"));
		auto* Definition = LoadObject<UClingScriptStruct>(nullptr, TEXT("/Game/Items/Hit.Hit"));
		if (!T.TestTrue(TEXT("Moved asset keeps stable native path and all supported scalar fields"), Moved &&
			Moved->GetCppStructOps() && Definition && Definition->CppType == TEXT("FInventoryItemDamage") &&
			FindFProperty<FInt64Property>(Moved, TEXT("Wide")) && FindFProperty<FFloatProperty>(Moved, TEXT("Ratio")) &&
			FindFProperty<FDoubleProperty>(Moved, TEXT("Weight")) && FindFProperty<FBoolProperty>(Moved, TEXT("bSelected")) &&
			FindFProperty<FNameProperty>(Moved, TEXT("Item")) && FindFProperty<FTextProperty>(Moved, TEXT("Hint")) &&
			FindFProperty<FStructProperty>(Moved, TEXT("Offset")) && FindFProperty<FStructProperty>(Moved, TEXT("Orientation")) &&
			FindFProperty<FStructProperty>(Moved, TEXT("Tint")))) return false;
	}

	if (bConsumer)
	{
		auto* User = FindObject<UClass>(nullptr, *(Root + TEXT("StructMirrorProbe")));
		if (!T.TestNotNull(TEXT("Consumer script"), User)) return false;
		UFunction* Func = User->FindFunctionByName(TEXT("Evaluate"));
		UFunction* Pass = User->FindFunctionByName(TEXT("EchoDamage"));
		if (!T.TestTrue(TEXT("Test functions are reflected"), Func && Pass)) return false;
		const auto* Input = FindFProperty<FStructProperty>(Pass, TEXT("Value"));
		const auto* Output = CastField<FStructProperty>(Pass->GetReturnProperty());
		if (!T.TestTrue(TEXT("Script argument and return type match the native struct"), Input && Output
			&& Input->Struct == Combat && Output->Struct == Combat)) return false;
		UObject* Obj = NewObject<UObject>(GetTransientPackage(), User);
		FStructOnScope Params(Func);
		Obj->ProcessEvent(Func, Params.GetStructMemory());
		const auto* Return = CastField<FIntProperty>(Func->GetReturnProperty());
		if (!T.TestNotNull(TEXT("Evaluate returns int32"), Return)) return false;
		T.TestEqual(TEXT("Direct call between .cpp files"), Return->GetPropertyValue_InContainer(Params.GetStructMemory()), 84);
		FStructOnScope Call(Pass);
		uint8* InputValue = Input->ContainerPtrToValuePtr<uint8>(Call.GetStructMemory());
		Amount->SetPropertyValue_InContainer(InputValue, 83);
		Label->SetPropertyValue_InContainer(InputValue, TEXT("from Blueprint"));
		Obj->ProcessEvent(Pass, Call.GetStructMemory());
		uint8* OutputValue = Output->ContainerPtrToValuePtr<uint8>(Call.GetStructMemory());
		T.TestEqual(TEXT("Reflected call returns a modified copy"), Amount->GetPropertyValue_InContainer(OutputValue), 84);
		T.TestEqual(TEXT("Reflected call preserves the input"), Amount->GetPropertyValue_InContainer(InputValue), 83);
		T.TestEqual(TEXT("String crosses the reflection boundary"), Label->GetPropertyValue_InContainer(OutputValue), FString(TEXT("from Blueprint")));
		T.AddInfo(TEXT("Cross-file native call and ProcessEvent both returned 84."));
	}

	const TCHAR* BPPath = TEXT("/Game/Proof/BP_StructHolder");
	UBlueprint* BP = nullptr;
	if (bReload)
	{
		BP = LoadObject<UBlueprint>(nullptr, TEXT("/Game/Proof/BP_StructHolder.BP_StructHolder"));
	}
	else if (!FPackageName::DoesPackageExist(BPPath))
	{
		BP = FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), CreatePackage(BPPath), TEXT("BP_StructHolder"), BPTYPE_Normal);
		if (!T.TestNotNull(TEXT("Create Blueprint"), BP)) return false;
		FEdGraphPinType Pin;
		Pin.PinCategory = UEdGraphSchema_K2::PC_Struct;
		Pin.PinSubCategoryObject = Combat;
		if (!T.TestTrue(TEXT("Add native struct variable to Blueprint"), FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("Payload"), Pin))) return false;
	}
	if (!T.TestNotNull(TEXT("Blueprint asset"), BP)) return false;
	if (bReadRename)
	{
		const auto* Saved = BP->GeneratedClass ? FindFProperty<FStructProperty>(BP->GeneratedClass, TEXT("Payload")) : nullptr;
		if (!T.TestTrue(TEXT("Load against the renamed field"), Saved && Saved->Struct == Combat && !FindFProperty<FStrProperty>(Combat, TEXT("Label")))) return false;
		const uint8* Stored = Saved->ContainerPtrToValuePtr<uint8>(BP->GeneratedClass->GetDefaultObject());
		const FString Loaded = Label->GetPropertyValue_InContainer(Stored);
		T.TestEqual(TEXT("Unchanged int after rename"), Amount->GetPropertyValue_InContainer(Stored), 91);
		T.AddInfo(FString::Printf(TEXT("Rename on restart: bytes=%d Amount=91 kept_override=%d used_default=%d native_property_guids=%d"),
			Combat->GetStructureSize(), Loaded == TEXT("saved override"), Loaded == TEXT("A\"B\\C\nD"), Combat->ArePropertyGuidsAvailable()));
	}
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingStructReadExtended")))
	{
		const auto* Saved = BP->GeneratedClass ? FindFProperty<FStructProperty>(BP->GeneratedClass, TEXT("Payload")) : nullptr;
		const auto* Revision = FindFProperty<FStrProperty>(Combat, TEXT("Revision"));
		if (!T.TestTrue(TEXT("Load the old Blueprint against the extended canonical type"), Saved && Saved->Struct == Combat
			&& Revision && !Combat->GetPackage()->GetName().Contains(TEXT("UEClingSession_")))) return false;
		const uint8* Stored = Saved->ContainerPtrToValuePtr<uint8>(BP->GeneratedClass->GetDefaultObject());
		T.TestEqual(TEXT("Saved int after additive change"), Amount->GetPropertyValue_InContainer(Stored), 91);
		T.TestEqual(TEXT("Saved string after additive change"), Label->GetPropertyValue_InContainer(Stored), FString(TEXT("saved override")));
		T.AddInfo(FString::Printf(TEXT("After restart before explicit BP compilation: bytes=%d Amount=%d Label='%s' Revision='%s'"),
			Combat->GetStructureSize(), Amount->GetPropertyValue_InContainer(Stored), *Label->GetPropertyValue_InContainer(Stored),
			*Revision->GetPropertyValue_InContainer(Stored)));
	}
	FKismetEditorUtilities::CompileBlueprint(BP);
	if (!T.TestTrue(TEXT("Blueprint compiles"), BP->GeneratedClass && BP->Status != BS_Error)) return false;
	const auto* Prop = FindFProperty<FStructProperty>(BP->GeneratedClass, TEXT("Payload"));
	if (!T.TestTrue(TEXT("Blueprint and native function share a single type"), Prop && Prop->Struct == Combat)) return false;
	UObject* CDO = BP->GeneratedClass->GetDefaultObject();
	uint8* Value = Prop->ContainerPtrToValuePtr<uint8>(CDO);
	if (bReload)
	{
		T.TestEqual(TEXT("Blueprint saved override"), Amount->GetPropertyValue_InContainer(Value), 91);
		if (bReadRename)
		{
			const FString Loaded = Label->GetPropertyValue_InContainer(Value);
			T.AddInfo(FString::Printf(TEXT("Rename after explicit Blueprint compilation: kept_override=%d used_default=%d"),
				Loaded == TEXT("saved override"), Loaded == TEXT("A\"B\\C\nD")));
		}
		else T.TestEqual(TEXT("Blueprint saved string"), Label->GetPropertyValue_InContainer(Value), FString(TEXT("saved override")));
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingStructReadExtended")))
		{
			const auto* Revision = FindFProperty<FStrProperty>(Combat, TEXT("Revision"));
			if (!T.TestNotNull(TEXT("Extended field after Blueprint compilation"), Revision)) return false;
			T.AddInfo(TEXT("After explicit Blueprint compilation, Revision='") + Revision->GetPropertyValue_InContainer(Value) + TEXT("'"));
		}
	}
	else
	{
		CDO->Modify();
		Amount->SetPropertyValue_InContainer(Value, 91);
		Label->SetPropertyValue_InContainer(Value, TEXT("saved override"));
		T.TestTrue(TEXT("Save Blueprint using the native script struct"), Save(BP));
	}
	if (!bReadRename) T.AddInfo(FString::Printf(TEXT("Blueprint %s, Amount=%d, Label=%s"), bReload ? TEXT("reloaded") : TEXT("saved"),
		Amount->GetPropertyValue_InContainer(Value), *Label->GetPropertyValue_InContainer(Value)));
	return true;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingStructAppendTest, "UECling.ScriptStruct.Append",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingStructAppendTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingAppendStruct")))
	{
		AddInfo(TEXT("Requires -ClingAppendStruct in an isolated project with active file scripts. Creates two assets and headers."));
		return true;
	}
	const double Deadline = FPlatformTime::Seconds() + 100.;
	AddCommand(new FFunctionLatentCommand([this, Deadline, Before = ClingFileScripts::FReflection(),
		Identities = TArray<TWeakObjectPtr<UObject>>(), ValuePath = FString(), BoxPath = FString(),
		Definition = TWeakObjectPtr<UClingScriptStruct>(), OpenBox = TWeakObjectPtr<UClingScriptStruct>(),
		OldType = TWeakObjectPtr<UScriptStruct>(),
		Active = FString(), NewPath = FString()]() mutable
	{
		using namespace ClingStructTest;
		const auto State = ClingFileScripts::GetStatus();
		if (!Active.IsEmpty() && State.Phase == TEXT("migration_required"))
		{
			auto* Old = FindObject<UScriptStruct>(nullptr, *ValuePath);
			auto* Candidate = ClingFileScripts::FindLatestStruct(ValuePath);
			TestTrue(TEXT("Mixed edit preserves active generation and prior layout"),
				State.ActiveGeneration == Active && Old && OldType.Get() == Old && !FindFProperty<FStrProperty>(Old, TEXT("Extra")));
			TestTrue(TEXT("New layout and additional type remain in the session package"),
				Candidate && Candidate != Old && FindFProperty<FStrProperty>(Candidate, TEXT("Extra"))
				&& !FindObject<UObject>(nullptr, *NewPath) && ClingFileScripts::FindLatestStruct(NewPath));
			AddInfo(TEXT("Rejected mixed layout edit and type addition. Previous generation retained."));
			return true;
		}
		if (State.Phase.EndsWith(TEXT("_failed")) || State.Phase == TEXT("migration_required")
			|| State.Phase == TEXT("registration_incomplete") || FPlatformTime::Seconds() >= Deadline)
		{
			AddError(State.Phase + TEXT(" ") + State.Message);
			return true;
		}
		if (State.Phase != TEXT("active") || State.ActiveGeneration == Before.Generation) return false;
		if (!Active.IsEmpty())
		{
			if (State.ActiveGeneration == Active) return false;
			AddError(TEXT("A mixed layout edit must not be treated as a pure append."));
			return true;
		}
		const auto& Now = ClingFileScripts::GetLatestReflection();
		if (!TestTrue(TEXT("Canonical generation"), Now.Generation == State.ActiveGeneration && Now.SessionPackage.IsEmpty())) return true;
		if (Before.Generation.IsEmpty())
		{
			Before = Now;
			for (const auto& Item : Before.Classes)
			{
				UClass* Class = FindObject<UClass>(nullptr, *Item.ClassPath);
				if (!TestNotNull(TEXT("Active class"), Class)) return true;
				Identities.Add(Class);
				Identities.Add(Class->GetDefaultObject());
			}
			for (const auto& Item : Before.Structs)
			{
				Identities.Add(FindObject<UScriptStruct>(nullptr, *Item.ClassPath));
			}
			if (!TestFalse(TEXT("Already have registered types"), Identities.IsEmpty())) return true;
			FString Package, Name;
			const auto& First = Before.Classes.IsEmpty() ? Before.Structs[0] : Before.Classes[0];
			if (!TestTrue(TEXT("Fully qualified native path"), First.ClassPath.Split(TEXT("."), &Package, &Name))) return true;
			const FString Suffix = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8);
			auto* Value = Make(*(TEXT("/Game/Combat/Extra") + Suffix));
			auto* Box = Make(*(TEXT("/Game/Combat/Box") + Suffix));
			if (!TestTrue(TEXT("Fresh assets"), Value && Box)) return true;
			Add(*Value, TEXT("Amount"), EClingStructField::Int32).InitialInteger = 37;
			Add(*Box, TEXT("Hit"), EClingStructField::ScriptStruct).Struct = Value;
			Definition = Value;
			if (FParse::Param(FCommandLine::Get(), TEXT("ClingAppendEditor")))
			{
				auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
				if (!TestTrue(TEXT("Open fresh structure"), Editors->OpenEditorForAsset(Box))) return true;
				auto* Toolkit = Editors->FindEditorForAsset(Box, false);
				if (!TestTrue(TEXT("Dedicated editor"), Toolkit && Toolkit->GetEditorName() == TEXT("ClingScriptStructEditor"))) return true;
				auto* Editor = static_cast<FClingStructEditor*>(Toolkit);
				OpenBox = Box;
				Editor->Compile();
				if (!TestTrue(TEXT("Compile directly in Fields"), !Editor->bText && Editor->Error.IsEmpty()
					&& !Editor->RequestStatus.IsEmpty())) return true;
			}
			else Box->CompileScriptStruct();
			if (!TestTrue(TEXT("Compiled two new declarations"), !Value->CppType.IsEmpty() && !Box->CppType.IsEmpty()
				&& Save(Value) && Save(Box))) return true;
			ValuePath = Package + TEXT(".") + Value->CppType.Mid(1);
			BoxPath = Package + TEXT(".") + Box->CppType.Mid(1);
			return false;
		}
		int32 Index = 0;
		for (const auto& Item : Before.Classes)
		{
			UClass* Class = FindObject<UClass>(nullptr, *Item.ClassPath);
			TestTrue(TEXT("Unchanged class"), Class && Class == Identities[Index].Get());
			TestTrue(TEXT("Unchanged default object"), Class && Class->GetDefaultObject() == Identities[Index + 1].Get());
			Index += 2;
		}
		for (const auto& Item : Before.Structs)
		{
			UScriptStruct* Struct = FindObject<UScriptStruct>(nullptr, *Item.ClassPath);
			TestTrue(TEXT("Unchanged struct"), Struct && Struct == Identities[Index].Get());
			++Index;
		}
		UScriptStruct* Value = FindObject<UScriptStruct>(nullptr, *ValuePath);
		UScriptStruct* Box = FindObject<UScriptStruct>(nullptr, *BoxPath);
		if (!TestTrue(TEXT("Added two canonical types"), Now.Structs.Num() == Before.Structs.Num() + 2 && Value && Box)) return true;
		if (OpenBox.IsValid())
		{
			auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
			auto* Toolkit = Editors->FindEditorForAsset(OpenBox.Get(), false);
			auto* Editor = Toolkit && Toolkit->GetEditorName() == TEXT("ClingScriptStructEditor")
				? static_cast<FClingStructEditor*>(Toolkit) : nullptr;
			TestTrue(TEXT("Fields received native registration path"), Editor && Editor->BuildDetail.ToString().Contains(BoxPath));
			Editors->CloseAllEditorsForAsset(OpenBox.Get());
		}
		const auto* Hit = FindFProperty<FStructProperty>(Box, TEXT("Hit"));
		const auto* Amount = FindFProperty<FIntProperty>(Value, TEXT("Amount"));
		if (!TestTrue(TEXT("Nested type resolved to new canonical struct"), Hit && Hit->Struct == Value && Amount)) return true;
		FStructOnScope Instance(Box);
		TestEqual(TEXT("New struct ops initialized nested defaults"),
			Amount->GetPropertyValue_InContainer(Hit->ContainerPtrToValuePtr<void>(Instance.GetStructMemory())), 37);
		AddInfo(FString::Printf(TEXT("Existing classes=%d structs=%d unchanged. In-process registration %s -> %s.Amount=37"),
			Before.Classes.Num(), Before.Structs.Num(), *BoxPath, *ValuePath));
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingAppendGuard")))
		{
			auto* Extra = Make(*(TEXT("/Game/Combat/Guard") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(8)));
			if (!TestTrue(TEXT("Dedicated mixed edit fixture"), Extra && Definition.IsValid())) return true;
			OldType = Value;
			Active = State.ActiveGeneration;
			Add(*Definition.Get(), TEXT("Extra"), EClingStructField::String);
			Add(*Extra, TEXT("Hit"), EClingStructField::ScriptStruct).Struct = Definition.Get();
			Extra->CompileScriptStruct();
			if (!TestTrue(TEXT("Export dedicated mixed edit"), !Extra->CppType.IsEmpty() && Save(Definition.Get()) && Save(Extra))) return true;
			NewPath = Value->GetPackage()->GetName() + TEXT(".") + Extra->CppType.Mid(1);
			return false;
		}
		return true;
	}));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingStructMirrorTest, "UECling.ScriptStruct.Mirror",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingStructMirrorTest::RunTest(const FString&)
{
	using namespace ClingStructTest;
	const bool bReload = FParse::Param(FCommandLine::Get(), TEXT("ClingStructReload"));
	const bool bConsumer = FParse::Param(FCommandLine::Get(), TEXT("ClingStructConsumer"));
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingStructMirrorTest")))
	{
		AddInfo(TEXT("Requires -ClingStructMirrorTest and an isolated project. This test creates assets and script headers."));
		return true;
	}
	FText Error;
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingStructLegacy")))
	{
		auto* Old = LoadObject<UClingScriptStruct>(nullptr, TEXT("/Game/Shared/Packet.Packet"));
		return TestConflict(*this, Old, TEXT("/Game/Combat/Damage"));
	}
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingStructUpgrade")))
	{
		auto* Old = LoadObject<UClingScriptStruct>(nullptr, TEXT("/Game/Items/Hit.Hit"));
		if (!TestTrue(TEXT("Old two-layer definition"), Old && Old->CppType == TEXT("FInventoryDamage"))) return false;
		if (!Old->GenerateHeaders(Error)) { AddError(Error.ToString()); return false; }
		const FString Scripts = FPaths::ProjectDir() / ClingFileScripts::SourceDirectory();
		FString Alias, Native;
		if (!TestTrue(TEXT("An owned legacy declaration now forwards to one mirrored UHT input"),
			FFileHelper::LoadFileToString(Alias, *(Scripts / TEXT("UEClingStructs/Cling_FInventoryDamage.h"))) &&
			FFileHelper::LoadFileToString(Native, *(Scripts / TEXT("Game/Items/Hit.h"))) &&
			!Alias.Contains(TEXT(".generated.h")) && Alias.Contains(TEXT("Game/Items/Hit.h")) &&
			Native.Contains(TEXT("Hit.generated.h")) && Native.Contains(TEXT("struct FInventoryDamage")))) return false;
		const double End = FPlatformTime::Seconds() + 300.;
		AddCommand(new FFunctionLatentCommand([this, End]()
		{
			const auto State = ClingFileScripts::GetStatus();
			if (State.Phase == TEXT("active") || State.Phase == TEXT("migration_required"))
			{
				const FString Path = FString::Printf(TEXT("/Script/%sScripts.InventoryDamage"), FApp::GetProjectName());
				auto* Registered = FindObject<UScriptStruct>(nullptr, *Path);
				TestTrue(TEXT("Legacy type has native operations after upgrading"), Registered && Registered->GetCppStructOps()
					&& FindFProperty<FIntProperty>(Registered, TEXT("Amount")) && FindFProperty<FStrProperty>(Registered, TEXT("Label")));
				AddInfo(TEXT("Legacy mirror now uses Hit.h. Retained ") + Path);
				return true;
			}
			if (FPlatformTime::Seconds() < End && !State.Phase.EndsWith(TEXT("_failed")) && State.Phase != TEXT("configuration_required")) return false;
			AddError(State.Phase + TEXT(" ") + State.Message);
			return true;
		}));
		return true;
	}
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingStructReserve")))
	{
		auto* Reserved = Make(TEXT("/Game/Reserved/SkillCost"));
		if (!TestNotNull(TEXT("Create an uncompiled asset"), Reserved)) return false;
		Add(*Reserved, TEXT("Count"), EClingStructField::Int32);
		Reserved->CppType = TEXT("FReservedSkillPrice");
		return TestTrue(TEXT("Reserve a name without compiling or opening dependencies"), Save(Reserved));
	}
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingStructNegative")) && !TestBlocked(*this)) return false;
	const bool bMove = FParse::Param(FCommandLine::Get(), TEXT("ClingStructMove"));
	const bool bLayout = FParse::Param(FCommandLine::Get(), TEXT("ClingStructLayout"));
	if (FParse::Param(FCommandLine::Get(), TEXT("ClingStructRename")) &&
		(!bLayout || !FParse::Param(FCommandLine::Get(), TEXT("ClingStructSaveExtended"))))
	{
		AddError(TEXT("The rename trial requires the disposable save/restart harness."));
		return false;
	}
	if (bMove && bLayout) { AddError(TEXT("Use a separate process for each change.")); return false; }
	if (!bReload)
	{
		auto* A = Make(TEXT("/Game/Combat/Damage"));
		auto* B = Make(TEXT("/Game/UI/damage"));
		auto* C = Make(TEXT("/Game/Shared/Packet"));
		if (!TestTrue(TEXT("Fresh fixture paths"), A && B && C)) return false;
		Add(*A, TEXT("Amount"), EClingStructField::Int32).InitialInteger = 37;
		Add(*A, TEXT("Label"), EClingStructField::String).InitialString = TEXT("A\"B\\C\nD");
		Add(*B, TEXT("Count"), EClingStructField::Int32).InitialInteger = 5;
		if (!TestConflict(*this, B, TEXT("/Game/Combat/Damage"))) return false;
		if (!TestTrue(TEXT("Choose a distinct asset name"), B->Rename(TEXT("DamageView"), CreatePackage(TEXT("/Game/UI/DamageView")),
			REN_DontCreateRedirectors | REN_NonTransactional))) return false;
		Add(*C, TEXT("Hit"), EClingStructField::ScriptStruct).Struct = A;
		auto& Items = Add(*C, TEXT("Items"), EClingStructField::ScriptStruct);
		Items.Struct = B;
		Items.bArray = true;
		Add(*B, TEXT("count"), EClingStructField::Float);
		TestFalse(TEXT("Reject duplicate fields before writing"), C->GenerateHeaders(Error));
		B->Fields.Pop();
		Add(*A, TEXT("Recursive"), EClingStructField::ScriptStruct).Struct = C;
		TestFalse(TEXT("Reject a cycle before writing"), C->GenerateHeaders(Error));
		A->Fields.Pop();
		B->CppType = TEXT("FCombatDamage");
		TestFalse(TEXT("Different paths cannot reuse the same native name"), C->GenerateHeaders(Error));
		B->CppType.Reset();
		TestFalse(TEXT("No partial header on validation failure"), FPaths::FileExists(FPaths::ProjectDir() /
			ClingFileScripts::SourceDirectory() / TEXT("Game/Combat/Damage.h")));
		UFunction* Button = C->FindFunction(TEXT("CompileScriptStruct"));
		if (!TestTrue(TEXT("Editor command exists"), Button && Button->HasMetaData(TEXT("CallInEditor")))) return false;
		C->ProcessEvent(Button, nullptr);
		if (!TestEqual(TEXT("Stable native name"), A->CppType, FString(TEXT("FCombatDamage"))))
		{
			AddError(C->LastRequest);
			return false;
		}
		TestEqual(TEXT("Combat header"), A->IncludePath, FString(TEXT("Game/Combat/Damage.h")));
		TestEqual(TEXT("UI header"), B->IncludePath, FString(TEXT("Game/UI/DamageView.h")));
		const FString Scripts = FPaths::ProjectDir() / ClingFileScripts::SourceDirectory();
		FString Packet, Damage;
		TestTrue(TEXT("Mirrored headers contain the real declarations and use project-relative includes"),
			FFileHelper::LoadFileToString(Packet, *(Scripts / C->IncludePath)) &&
			FFileHelper::LoadFileToString(Damage, *(Scripts / A->IncludePath)) &&
			Packet.Contains(TEXT("#include \"Game/Combat/Damage.h\"")) && Packet.Contains(TEXT("#include \"Game/UI/DamageView.h\"")) &&
			Packet.Contains(TEXT("#include \"Packet.generated.h\"")) && Damage.Contains(TEXT("#include \"Damage.generated.h\"")) &&
			Damage.Contains(TEXT("struct FCombatDamage")) && !FPaths::DirectoryExists(Scripts / TEXT("UEClingStructs")));
		AddInfo(TEXT("Three mirrored UHT inputs, no generated forwarding directory."));
		if (!TestTrue(TEXT("Save three definition assets"), Save(A) && Save(B) && Save(C))) return false;
	}
	else
	{
		auto* C = LoadObject<UClingScriptStruct>(nullptr, TEXT("/Game/Shared/Packet.Packet"));
		if (!TestTrue(TEXT("Reopen definition with its references"), C && C->Fields.Num() == 2 && C->Fields[0].Struct.LoadSynchronous())) return false;
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingStructEditor")))
		{
			TestAutoInclude(*this);
			TArray<UFunction*> Buttons;
			PropertyCustomizationHelpers::GetCallInEditorFunctionsForClass(C->GetClass(), Buttons);
			TestTrue(TEXT("Details panel exposes the compile button"), Buttons.Contains(C->FindFunction(TEXT("CompileScriptStruct"))));
			auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
			if (!TestTrue(TEXT("Open the script struct data asset"), Editors->OpenEditorForAsset(C))) return false;
			Editors->CloseAllEditorsForAsset(C);
			AddInfo(TEXT("Opened and closed the Data Asset editor and enumerated the compile button."));
		}
		if (!C->GenerateHeaders(Error))
		{
			AddError(Error.ToString());
			return false;
		}
	}
	const double Deadline = FPlatformTime::Seconds() + 300.;
	AddCommand(new FFunctionLatentCommand([this, Deadline, bConsumer, bReload, bMove, bLayout, Step = 0]() mutable
	{
		const auto State = ClingFileScripts::GetStatus();
		const bool bSeparate = State.Phase == TEXT("migration_required");
		if (Step == 1 && bLayout && (bSeparate || State.Phase == TEXT("active")))
		{
			TestTrue(TEXT("Layout change requires migration"), bSeparate);
			if (bSeparate) ClingStructTest::TestOldValue(*this);
			if (bSeparate && FParse::Param(FCommandLine::Get(), TEXT("ClingStructSaveExtended")))
			{
				auto* A = FindObject<UClingScriptStruct>(nullptr, TEXT("/Game/Combat/Damage.Damage"));
				TestTrue(TEXT("Save the extended definition without resaving the Blueprint"), A && ClingStructTest::Save(A));
				return true;
			}
			Step = 2;
			return !ClingStructTest::ChangeLayout(*this, true);
		}
		if (State.Phase == TEXT("active") || (bSeparate && Step == 1 && bMove))
		{
			if (!ClingStructTest::TestRegistered(*this, bConsumer, bReload))
			{
				AddError(TEXT("Script struct validation failed."));
				return true;
			}
			if (!Step && (bMove || bLayout))
			{
				Step = 1;
				return bMove ? !ClingStructTest::TestMove(*this) : !ClingStructTest::ChangeLayout(*this, false);
			}
			return true;
		}
		if (bSeparate || State.Phase.EndsWith(TEXT("_failed")) || State.Phase == TEXT("configuration_required")
			|| FPlatformTime::Seconds() >= Deadline)
		{
			AddError(State.Phase + TEXT(" ") + State.Message);
			return true;
		}
		return false;
	}));
	return true;
}

namespace ClingStructTest
{
static bool CallStructFunctions(FAutomationTestBase& Test, TWeakObjectPtr<AActor>* KeepAlive)
{
	using K2 = UEdGraphSchema_K2;
	const FString Package = FString::Printf(TEXT("/Script/%sScripts."), FApp::GetProjectName());
	auto* Library = FindObject<UClass>(nullptr, *(Package + FClingStructLibrary::Stem));
	auto* Stats = FindObject<UScriptStruct>(nullptr, *(Package + TEXT("ClingDamageStats")));
	auto* Base = FindObject<UScriptStruct>(nullptr, *(Package + TEXT("ClingDamageInput")));
	if (!Test.TestTrue(TEXT("One native function library and two native structs"), Library &&
		Library->IsChildOf(UBlueprintFunctionLibrary::StaticClass()) && Stats && Base && Stats->GetSuperStruct() == Base)) return false;
	auto* Read = Library->FindFunctionByName(TEXT("FClingDamageInput_Read"));
	auto* Score = Library->FindFunctionByName(TEXT("FClingDamageStats_Score"));
	auto* Add = Library->FindFunctionByName(TEXT("FClingDamageStats_Add"));
	if (!Test.TestTrue(TEXT("Only opted-in methods become static functions"), Read && Score && Add &&
		!Library->FindFunctionByName(TEXT("FClingDamageStats_Adjusted")) &&
		Score->HasAllFunctionFlags(FUNC_Native | FUNC_Static | FUNC_BlueprintPure) &&
		Add->HasAllFunctionFlags(FUNC_Native | FUNC_Static | FUNC_BlueprintCallable) && !Add->HasAnyFunctionFlags(FUNC_BlueprintPure))) return false;
	auto* Points = FindFProperty<FIntProperty>(Stats, TEXT("Points"));
	auto* Bonus = FindFProperty<FIntProperty>(Stats, TEXT("Bonus"));
	auto* Ratio = FindFProperty<FFloatProperty>(Stats, TEXT("Ratio"));
	auto* Radius = FindFProperty<FDoubleProperty>(Stats, TEXT("Radius"));
	auto* ReadOnly = FindFProperty<FStructProperty>(Score, TEXT("Target"));
	auto* Mutable = FindFProperty<FStructProperty>(Add, TEXT("Target"));
	auto* Scale = FindFProperty<FIntProperty>(Score, TEXT("Scale"));
	auto* Result = CastField<FIntProperty>(Score->GetReturnProperty());
	if (!Test.TestTrue(TEXT("Real UHT metadata, precision and receiver direction"), Points && Bonus && Ratio && Radius &&
		Result && Scale && ReadOnly && Mutable && ReadOnly->Struct == Stats && Mutable->Struct == Stats &&
		ReadOnly->HasAllPropertyFlags(CPF_ConstParm | CPF_ReferenceParm) &&
		Mutable->HasAllPropertyFlags(CPF_ReferenceParm | CPF_OutParm) && !Mutable->HasAnyPropertyFlags(CPF_ConstParm) &&
		Score->GetMetaData(TEXT("DisplayName")) == TEXT("Total score") &&
		Scale->GetMetaData(TEXT("DisplayName")) == TEXT("Multiplier"))) return false;
	FStructOnScope Value(Stats), Call(Score);
	if (!Test.TestTrue(TEXT("Nonzero native default literals survive UHT and registration"),
		Ratio->GetPropertyValue_InContainer(Value.GetStructMemory()) == 0.1f &&
		Radius->GetPropertyValue_InContainer(Value.GetStructMemory()) == 1.0000000000000002)) return false;
	ReadOnly->CopyCompleteValue(ReadOnly->ContainerPtrToValuePtr<uint8>(Call.GetStructMemory()), Value.GetStructMemory());
	Scale->SetPropertyValue_InContainer(Call.GetStructMemory(), 2);
	Library->GetDefaultObject()->ProcessEvent(Score, Call.GetStructMemory());
	if (!Test.TestEqual(TEXT("C++ helper and inherited method via UHT thunk"), Result->GetPropertyValue_InContainer(Call.GetStructMemory()), 18)) return false;
	auto* DeltaField = FindFProperty<FIntProperty>(Add, TEXT("Delta"));
	if (!Test.TestNotNull(TEXT("Mutation parameter"), DeltaField)) return false;
	FStructOnScope Direct(Add);
	auto* DirectValue = Mutable->ContainerPtrToValuePtr<uint8>(Direct.GetStructMemory());
	Mutable->CopyCompleteValue(DirectValue, Value.GetStructMemory());
	DeltaField->SetPropertyValue_InContainer(Direct.GetStructMemory(), 5);
	Library->GetDefaultObject()->ProcessEvent(Add, Direct.GetStructMemory());
	if (!Test.TestEqual(TEXT("Native exec thunk writes back to the reference"), Bonus->GetPropertyValue_InContainer(DirectValue), 8)) return false;

	// Compile a normal K2 graph. Add must modify the actual variable and the
	// pure node must read it after the call, including on the next invocation.
	const FName Id(*(TEXT("BP_ClingDamage_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12)));
	auto* BP = FKismetEditorUtilities::CreateBlueprint(AActor::StaticClass(), GetTransientPackage(), Id,
		BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), TEXT("UEClingStructTest"));
	FEdGraphPinType Type;
	Type.PinCategory = K2::PC_Struct;
	Type.PinSubCategoryObject = Stats;
	if (!Test.TestTrue(TEXT("Ordinary Blueprint with native struct member"), BP &&
		FBlueprintEditorUtils::AddMemberVariable(BP, TEXT("DamageStats"), Type))) return false;
	UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(BP, TEXT("IncreaseAndRead"), UEdGraph::StaticClass(), K2::StaticClass());
	FBlueprintEditorUtils::CreateFunctionGraph<UClass>(BP, Graph, true, nullptr);
	TArray<UK2Node_FunctionEntry*> Entries;
	Graph->GetNodesOfClass(Entries);
	if (Entries.Num() != 1) return false;
	auto* Entry = Entries[0];
	auto* Exit = FBlueprintEditorUtils::FindOrCreateFunctionResultNode(Entry);
	if (!Exit) return false;
	FEdGraphPinType Integer;
	Integer.PinCategory = K2::PC_Int;
	auto* Output = Exit->CreateUserDefinedPin(K2::PN_ReturnValue, Integer, EGPD_Input);
	auto GetValue = [&]()
	{
		FGraphNodeCreator<UK2Node_VariableGet> Creator(*Graph);
		auto* Node = Creator.CreateNode();
		Node->VariableReference.SetSelfMember(TEXT("DamageStats"));
		Creator.Finalize();
		return Node->FindPin(TEXT("DamageStats"));
	};
	auto Invoke = [&](UFunction* Function)
	{
		FGraphNodeCreator<UK2Node_CallFunction> Creator(*Graph);
		auto* Node = Creator.CreateNode();
		Node->SetFromFunction(Function);
		Creator.Finalize();
		return Node;
	};
	auto* Update = Invoke(Add);
	auto* Query = Invoke(Score);
	auto* Multiplier = Query->FindPin(TEXT("Scale"));
	auto* Delta = Update->FindPin(TEXT("Delta"));
	if (!Test.TestTrue(TEXT("Normal K2 call nodes expose the correct defaults and parameter labels"), Query->IsNodePure() &&
		!Update->IsNodePure() && Multiplier && Delta && Multiplier->DefaultValue == TEXT("2") &&
		Multiplier->PinFriendlyName.ToString() == TEXT("Multiplier"))) return false;
	const auto* Schema = GetDefault<K2>();
	Schema->TrySetDefaultValue(*Delta, TEXT("5"));
	auto Link = [&](UEdGraphPin* From, UEdGraphPin* To)
	{
		return From && To && Schema->TryCreateConnection(From, To);
	};
	if (!Test.TestTrue(TEXT("Connect both nodes to the actual struct variable"),
		Link(GetValue(), Update->FindPin(TEXT("Target"))) && Link(GetValue(), Query->FindPin(TEXT("Target"))) &&
		Link(Entry->FindPin(K2::PN_Then), Update->FindPin(K2::PN_Execute)) &&
		Link(Update->FindPin(K2::PN_Then), Exit->FindPin(K2::PN_Execute)) && Link(Query->GetReturnValuePin(), Output))) return false;
	BP->FunctionGraphs.Add(Graph);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP);
	FKismetEditorUtilities::CompileBlueprint(BP);
	if (!Test.TestTrue(TEXT("Kismet compiled vanilla Blueprint caller"), BP->Status != BS_Error && BP->GeneratedClass)) return false;
	FActorSpawnParameters Params;
	Params.ObjectFlags = RF_Transient;
	Params.SpawnCollisionHandlingOverride = ESpawnActorCollisionHandlingMethod::AlwaysSpawn;
	auto* Actor = GEditor->GetEditorWorldContext().World()->SpawnActor<AActor>(BP->GeneratedClass, Params);
	if (!Actor) return false;
	ON_SCOPE_EXIT { if (!KeepAlive || KeepAlive->Get() != Actor) Actor->Destroy(); };
	auto* Fn = Actor->FindFunction(TEXT("IncreaseAndRead"));
	auto* Member = FindFProperty<FStructProperty>(Actor->GetClass(), TEXT("DamageStats"));
	auto* Return = Fn ? CastField<FIntProperty>(Fn->GetReturnProperty()) : nullptr;
	if (!Test.TestTrue(TEXT("Generated function and variable exist"), Member && Member->Struct == Stats && Return)) return false;
	uint8* Data = Member->ContainerPtrToValuePtr<uint8>(Actor);
	Stats->CopyScriptStruct(Data, Value.GetStructMemory());
	for (int32 Expected : {8, 13})
	{
		FStructOnScope Frame(Fn);
		// AActor skips regular Blueprint functions in an uninitialized editor
		// world. Limit editor script execution to this test invocation.
		{
			FEditorScriptExecutionGuard Guard;
			Actor->ProcessEvent(Fn, Frame.GetStructMemory());
		}
		Test.AddInfo(FString::Printf(TEXT("IncreaseAndRead: Bonus=%d Score=%d"),
			Bonus->GetPropertyValue_InContainer(Data), Return->GetPropertyValue_InContainer(Frame.GetStructMemory())));
		if (!Test.TestEqual(TEXT("Mutation persisted in the original member"), Bonus->GetPropertyValue_InContainer(Data), Expected) ||
			!Test.TestEqual(TEXT("Inherited field unchanged"), Points->GetPropertyValue_InContainer(Data), 6) ||
			!Test.TestEqual(TEXT("K2 returned the new score"), Return->GetPropertyValue_InContainer(Frame.GetStructMemory()), 2 * (6 + Expected))) return false;
	}
	Test.AddInfo(TEXT("UHT call=18. K2 Add(5) twice, Bonus 3 -> 8 -> 13 and Score 18 -> 28 -> 38."));
	if (KeepAlive) *KeepAlive = Actor;
	return true;
}

static bool CheckCompiledActor(FAutomationTestBase& Test, AActor* Actor, int32 Before, int32 Extra)
{
	FEditorScriptExecutionGuard Guard;
	auto* Member = Actor ? FindFProperty<FStructProperty>(Actor->GetClass(), TEXT("DamageStats")) : nullptr;
	auto* Bonus = Member ? FindFProperty<FIntProperty>(Member->Struct, TEXT("Bonus")) : nullptr;
	auto* Function = Actor ? Actor->FindFunction(TEXT("IncreaseAndRead")) : nullptr;
	auto* Return = Function ? CastField<FIntProperty>(Function->GetReturnProperty()) : nullptr;
	if (!Test.TestTrue(TEXT("Retained the same compiled Blueprint caller"), Bonus && Return)) return false;
	const uint8* Data = Member->ContainerPtrToValuePtr<uint8>(Actor);
	if (!Test.TestEqual(TEXT("Retained the previous value"), Bonus->GetPropertyValue_InContainer(Data), Before)) return false;
	FStructOnScope Params(Function);
	Actor->ProcessEvent(Function, Params.GetStructMemory());
	Test.AddInfo(FString::Printf(TEXT("Reused %s after build: Bonus=%d, Score=%d"), *Actor->GetName(),
		Bonus->GetPropertyValue_InContainer(Data), Return->GetPropertyValue_InContainer(Params.GetStructMemory())));
	return Test.TestEqual(TEXT("K2 calls through the currently installed body"),
		Return->GetPropertyValue_InContainer(Params.GetStructMemory()), 2 * (Before + 5 + 6) + Extra);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingStructLibraryTest, "UECling.ScriptStruct.BlueprintMethods",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingStructLibraryTest::RunTest(const FString&)
{
	using namespace ClingStructTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	const bool bSave = FParse::Param(FCommandLine::Get(), TEXT("ClingStructLibrarySave"));
	const bool bReload = FParse::Param(FCommandLine::Get(), TEXT("ClingStructLibraryReload"));
	const FString Suffix = bSave || bReload ? FString() : FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(10);
	auto Definition = [&](const FString& Name)
	{
		const FString Package = TEXT("/Game/StructAPI/") + Name + Suffix;
		return bReload ? LoadObject<UClingScriptStruct>(nullptr, *(Package + TEXT(".") + Name + Suffix)) : Make(*Package);
	};
	auto* Parent = Definition(TEXT("ClingDamageInput"));
	auto* Child = Definition(TEXT("ClingDamageStats"));
	if (!TestTrue(TEXT("Two Script Struct definitions"), Parent && Child)) return false;
	const FString ParentName = TEXT("FClingDamageInput") + Suffix;
	const FString ChildName = TEXT("FClingDamageStats") + Suffix;
	const FString Base = TEXT("USTRUCT(BlueprintType)\nstruct ") + ParentName +
		TEXT("\n{\n    GENERATED_BODY()\n    UPROPERTY(EditAnywhere, BlueprintReadWrite)\n    int32 Points = 6;\n")
		TEXT("    UPROPERTY(EditAnywhere, BlueprintReadWrite)\n    float Ratio = 0.1f;\n")
		TEXT("    UFUNCTION(BlueprintPure)\n    int32 Read() const { return Points; }\n};\n");
	const FString Derived = TEXT("USTRUCT(BlueprintType)\nstruct ") + ChildName + TEXT(" : public ") + ParentName +
		TEXT("\n{\n    GENERATED_BODY()\n    UPROPERTY(EditAnywhere, BlueprintReadWrite)\n    int32 Bonus = 3;\n")
		TEXT("    UPROPERTY(EditAnywhere, BlueprintReadWrite)\n    double Radius = 1.0000000000000002;\n")
		TEXT("    int32 Adjusted() const { return Read() + Bonus; }\n")
		TEXT("    UFUNCTION(BlueprintPure, Category=\"Combat\", meta=(DisplayName=\"Total score\"))\n")
		TEXT("    int32 Score(UPARAM(meta=(DisplayName=\"Multiplier\")) int32 Scale = 2) const { return Adjusted() * Scale; }\n")
		TEXT("    UFUNCTION(BlueprintCallable)\n    void Add(int32 Delta) { Bonus += Delta; }\n};\n");
	FString Error, Document;
	auto Apply = [&](UClingScriptStruct& Asset, const FString& Text)
	{
		if (!bReload)
		{
			FClingStructDocument::Edit(Asset, Text);
			if (!FClingStructDocument::Apply(Asset, Error)) { AddError(Error); return false; }
		}
		return FClingStructDocument::Read(Asset, Document, Error) && TestEqual(TEXT("Lossless reflected method source"), Document, Text);
	};
	if (!Apply(*Parent, Base) || !Apply(*Child, Derived)) return false;
	FString CaptureDir;
	if (bReload && FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), CaptureDir))
	{
		auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
		if (!TestTrue(TEXT("Open the published derived struct"), Editors->OpenEditorForAsset(Child))) return false;
		ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(Child); };
		auto* Toolkit = Editors->FindEditorForAsset(Child, false);
		if (!Toolkit || Toolkit->GetEditorName() != TEXT("ClingScriptStructEditor")) return false;
		auto* View = static_cast<FClingStructEditor*>(Toolkit);
		View->Switch(true);
		const auto Tab = View->ActiveTab.Pin();
		if (!TestTrue(TEXT("Real derived struct with callable methods"), Tab.IsValid() && View->Code &&
			ClingViewTest::Capture(Tab->GetContent(), CaptureDir, TEXT("struct-library.png")))) return false;
	}
	for (const auto& Bad : {
		Derived.Replace(TEXT("const { return Adjusted"), TEXT("{ return Adjusted")),
		Derived.Replace(TEXT("void Add("), TEXT("void Score(")),
		Derived.Replace(TEXT("BlueprintCallable)"), TEXT("BlueprintCallable, Exec)"))})
	{
		FClingStructDocument::Edit(*Child, Bad);
		if (!TestFalse(TEXT("Reject unsupported or ambiguous method"), FClingStructDocument::Apply(*Child, Error))) return false;
		FClingStructDocument::Discard(*Child);
	}
	FText Message;
	TArray<FString> Files;
	if (!Child->PreviewHeadersForTest(Files, Message)) { AddError(Message.ToString()); return false; }
	if (!TestTrue(TEXT("Two native header/implementation pairs and one shared function library"), Files.Num() == 6 &&
		!Files[0].Contains(TEXT("UFUNCTION")) && !Files[2].Contains(TEXT("UFUNCTION")) && !Files[2].Contains(TEXT("UPARAM")) &&
		Files[2].Contains(TEXT("int32 Score(int32 Scale = 2) const;")) && !Files[2].Contains(TEXT("return Adjusted() * Scale;")) &&
		Files[3].Contains(ChildName + TEXT("::Score(int32 Scale) const")) && Files[3].Contains(TEXT("return Adjusted() * Scale;")) &&
		Files[3].Contains(ChildName + TEXT("::Adjusted() const")) && Files[4].Contains(TEXT("public UBlueprintFunctionLibrary")) &&
		Files[4].Contains(ParentName + TEXT("_Read(")) && Files[4].Contains(ChildName + TEXT("_Score(const ") + ChildName + TEXT("& Target,")) &&
		Files[4].Contains(TEXT("UPARAM(ref) ") + ChildName + TEXT("& Target")) && !Files[4].Contains(ChildName + TEXT("_Adjusted")) &&
		Files[5].Contains(TEXT("#include \"ClingScriptStructLibrary.h\"")))) return false;
	FString Marker, Body;
	FClingStructLibrary Check;
	if (!TestTrue(TEXT("Shared library restores losslessly"), Files[4].Split(TEXT("\n"), &Marker, &Body) &&
		Check.Restore(Body) && Check.Sections.Num() >= 2 && !Check.Restore(Body + TEXT("changed\n")))) return false;
	if (!bSave && !bReload) return true;
	if (!Child->GenerateHeaders(Message)) { AddError(Message.ToString()); return false; }
	if (bSave && (!Save(Parent) || !Save(Child))) return false;
	TArray<FString> ParentFiles;
	if (!Parent->PreviewHeadersForTest(ParentFiles, Message)) { AddError(Message.ToString()); return false; }
	if (!TestTrue(TEXT("Recompiling only the base preserves other published functions"),
		ParentFiles.Num() == 4 && ParentFiles[2].Equals(Files[4], ESearchCase::CaseSensitive))) return false;
	const bool bBroken = FParse::Param(FCommandLine::Get(), TEXT("ClingStructBrokenBody"));
	const bool bHot = bBroken || FParse::Param(FCommandLine::Get(), TEXT("ClingStructLibraryHot"));
	int32 Pairs = 1;
	FParse::Value(FCommandLine::Get(), TEXT("ClingStructHotPairs="), Pairs);
	const double Deadline = FPlatformTime::Seconds() + 300.;
	AddCommand(new FFunctionLatentCommand([this, Deadline, bHot, bBroken, Derived, Files, Pairs,
		Asset = TStrongObjectPtr<UClingScriptStruct>(Child), Instance = TWeakObjectPtr<AActor>(),
		Generation = FString(), Step = 0, Before = 13, Round = 0, Started = 0.]() mutable
	{
		auto Edit = [&](const FString& Source)
		{
			Started = FPlatformTime::Seconds();
			FClingStructDocument::Edit(*Asset, Source);
			FString Reason;
			if (!FClingStructDocument::Apply(*Asset, Reason)) { AddError(Reason); return false; }
			FText Issue;
			TArray<FString> Updated;
			if (!Asset->PreviewHeadersForTest(Updated, Issue) || Updated.Num() != Files.Num()) { AddError(Issue.ToString()); return false; }
			for (int32 I = 0; I < Updated.Num(); ++I)
				if (I != 3 && !TestEqual(TEXT("Stable registration and other type sources"), Updated[I], Files[I])) return false;
			if (!Asset->GenerateHeaders(Issue)) { AddError(Issue.ToString()); return false; }
			return true;
		};
		const auto State = ClingFileScripts::GetStatus();
		auto RunActor = [&](const TCHAR* Action, int32 Extra)
		{
			CheckCompiledActor(*this, Instance.Get(), Before, Extra);
			const double Ms = (FPlatformTime::Seconds() - Started) * 1000.;
			AddInfo(FString::Printf(TEXT("ScriptStructEditToActor action=%s pair=%d ms=%.3f active=%s"),
				Action, Round + 1, Ms, *State.ActiveGeneration));
			Before += 5;
		};
		auto ChangeBody = [&]()
		{
			Step = 1;
			Generation = State.ActiveGeneration;
			const FString Replacement = FString::Printf(TEXT("Adjusted() * Scale + %d;"), 100 + Round);
			return Edit(Derived.Replace(TEXT("Adjusted() * Scale;"), *Replacement));
		};
		if (Step == 2 && State.Phase == TEXT("build_failed"))
		{
			TestTrue(TEXT("Diagnosed the deliberately broken method"), State.Message.Contains(TEXT("ClingMissingInput")));
			TestEqual(TEXT("Failed compilation kept the previous generation"), State.ActiveGeneration, Generation);
			RunActor(TEXT("failed"), 100 + Round);
			Step = 3;
			if (Edit(Derived)) return false;
		}
		if (State.Phase == TEXT("active"))
		{
			if (!Step)
			{
				if (!CallStructFunctions(*this, bHot ? &Instance : nullptr)) { AddError(TEXT("Ordinary Blueprint struct call failed.")); return true; }
				if (!bHot) return true;
				if (ChangeBody()) return false;
			}
			else if (Step == 1)
			{
				TestNotEqual(TEXT("Changed only the method body"), State.ActiveGeneration, Generation);
				RunActor(TEXT("change"), 100 + Round);
				Generation = State.ActiveGeneration;
				Step = bBroken && Round == 0 ? 2 : 3;
				if (Edit(Step == 2 ? Derived.Replace(TEXT("Adjusted() * Scale;"), TEXT("Adjusted() * Scale + ClingMissingInput;")) : Derived)) return false;
			}
			else if (Step == 2)
			{
				AddError(TEXT("Compilation of a broken method unexpectedly succeeded."));
				Edit(Derived);
			}
			else
			{
				TestNotEqual(TEXT("Restored the original method body"), State.ActiveGeneration, Generation);
				RunActor(TEXT("restore"), 0);
				if (++Round < Pairs && ChangeBody()) return false;
			}
			if (Instance.IsValid()) Instance->Destroy();
			return true;
		}
		if (FPlatformTime::Seconds() < Deadline && !State.Phase.EndsWith(TEXT("_failed")) &&
			State.Phase != TEXT("configuration_required") && State.Phase != TEXT("restart_required")) return false;
		if (Instance.IsValid()) Instance->Destroy();
		if (Step == 1 || Step == 2) Edit(Derived);
		AddError(State.Phase + TEXT(" ") + State.Message);
		return true;
	}));
	return true;
}

namespace ClingStructTest
{
static bool CheckSignatureTypes(FAutomationTestBase& Test)
{
	const FString Package = FString::Printf(TEXT("/Script/%sScripts."), FApp::GetProjectName());
	auto* Library = FindObject<UClass>(nullptr, *(Package + FClingStructLibrary::Stem));
	auto* Left = FindObject<UScriptStruct>(nullptr, *(Package + TEXT("ClingLeft")));
	auto* Right = FindObject<UScriptStruct>(nullptr, *(Package + TEXT("ClingRight")));
	auto* Point = FindObject<UScriptStruct>(nullptr, *(Package + TEXT("ClingPoint")));
	if (!Test.TestTrue(TEXT("All signature dependencies registered in one batch"), Library && Left && Right && Point)) return false;
	auto* Combine = Library->FindFunctionByName(TEXT("FClingLeft_Combine"));
	auto* Sum = Library->FindFunctionByName(TEXT("FClingLeft_Sum"));
	auto* Lookup = Library->FindFunctionByName(TEXT("FClingLeft_Lookup"));
	auto* Offset = Library->FindFunctionByName(TEXT("FClingRight_Offset"));
	if (!Test.TestTrue(TEXT("The two method owners have their own wrappers"), Combine && Sum && Lookup && Offset)) return false;

	auto* Receiver = FindFProperty<FStructProperty>(Combine, TEXT("Target"));
	auto* Peer = FindFProperty<FStructProperty>(Combine, TEXT("Other"));
	auto* Output = CastField<FStructProperty>(Combine->GetReturnProperty());
	auto* Score = FindFProperty<FIntProperty>(Left, TEXT("Score"));
	auto* Value = FindFProperty<FIntProperty>(Right, TEXT("Value"));
	auto* Reverse = FindFProperty<FStructProperty>(Offset, TEXT("Input"));
	if (!Test.TestTrue(TEXT("Typed receiver, peer, reverse reference and self result"), Receiver && Receiver->Struct == Left &&
		Peer && Peer->Struct == Right && Peer->HasAllPropertyFlags(CPF_ConstParm | CPF_ReferenceParm) &&
		Reverse && Reverse->Struct == Left && Output && Output->Struct == Left && Score && Value)) return false;
	FStructOnScope Call(Combine);
	uint8* Target = Receiver->ContainerPtrToValuePtr<uint8>(Call.GetStructMemory());
	Score->SetPropertyValue_InContainer(Target, 5);
	Value->SetPropertyValue_InContainer(Peer->ContainerPtrToValuePtr<uint8>(Call.GetStructMemory()), 7);
	Library->GetDefaultObject()->ProcessEvent(Combine, Call.GetStructMemory());
	if (!Test.TestEqual(TEXT("Direct C++ calls Left -> Right -> Left return a copy"), Score->GetPropertyValue_InContainer(
		Output->ContainerPtrToValuePtr<uint8>(Call.GetStructMemory())), 17) ||
		!Test.TestEqual(TEXT("const receiver is unchanged"), Score->GetPropertyValue_InContainer(Target), 5)) return false;

	auto* Array = FindFProperty<FArrayProperty>(Sum, TEXT("Items"));
	auto* Map = FindFProperty<FMapProperty>(Lookup, TEXT("Items"));
	auto* Element = Array ? CastField<FStructProperty>(Array->Inner) : nullptr;
	auto* Mapped = Map ? CastField<FStructProperty>(Map->ValueProp) : nullptr;
	auto* Amount = FindFProperty<FIntProperty>(Point, TEXT("Amount"));
	auto* Result = CastField<FIntProperty>(Sum->GetReturnProperty());
	if (!Test.TestTrue(TEXT("Data-only struct is reflected in the array and map"), Amount && Result &&
		Element && Element->Struct == Point && Mapped && Mapped->Struct == Point)) return false;
	FStructOnScope Params(Sum);
	FScriptArrayHelper Values(Array, Array->ContainerPtrToValuePtr<uint8>(Params.GetStructMemory()));
	Values.Resize(2);
	Amount->SetPropertyValue_InContainer(Values.GetRawPtr(0), 3);
	Amount->SetPropertyValue_InContainer(Values.GetRawPtr(1), 9);
	Library->GetDefaultObject()->ProcessEvent(Sum, Params.GetStructMemory());
	const int32 Total = Result->GetPropertyValue_InContainer(Params.GetStructMemory());
	Test.AddInfo(FString::Printf(TEXT("ScriptStructTypes Left=5 Right=7 Combined=17 Items=[3,9] Sum=%d"), Total));
	return Test.TestEqual(TEXT("Read native array through const reference"), Total, 12);
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingStructSignatureTypesTest, "UECling.ScriptStruct.SignatureTypes",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingStructSignatureTypesTest::RunTest(const FString&)
{
	using namespace ClingStructTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	const bool bSave = FParse::Param(FCommandLine::Get(), TEXT("ClingStructSignatureSave"));
	const bool bReload = FParse::Param(FCommandLine::Get(), TEXT("ClingStructSignatureReload"));
	const FString Suffix = bSave || bReload ? FString() : TEXT("_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(10);
	auto MakeAsset = [&](const FString& Name)
	{
		const FString Package = TEXT("/Game/SignatureTypes/") + Name + Suffix;
		auto* Asset = bReload ? LoadObject<UClingScriptStruct>(nullptr, *(Package + TEXT(".") + Name + Suffix)) : Make(*Package);
		if (Asset && !bReload) Asset->CppType = TEXT("F") + Name + Suffix;
		return Asset;
	};
	auto* Left = MakeAsset(TEXT("ClingLeft"));
	auto* Right = MakeAsset(TEXT("ClingRight"));
	auto* Point = MakeAsset(TEXT("ClingPoint"));
	if (!TestTrue(TEXT("Three Script Struct assets"), Left && Right && Point)) return false;
	FString Reason;
	auto Apply = [&](UClingScriptStruct& Asset, const FString& Body)
	{
		FString Text = TEXT("USTRUCT(BlueprintType)\nstruct ") + Asset.CppType +
			TEXT("\n{\n    GENERATED_BODY()\n    UPROPERTY(EditAnywhere, BlueprintReadWrite)\n    ") + Body + TEXT("\n};\n");
		if (!bReload)
		{
			FClingStructDocument::Edit(Asset, Text);
			if (!FClingStructDocument::Apply(Asset, Reason)) { AddError(Reason); return false; }
		}
		FString Actual;
		return FClingStructDocument::Read(Asset, Actual, Reason) && TestEqual(TEXT("Signature text round-trip"), Actual, Text);
	};
	// Start with the caller. The other assets have names but no registered UScriptStruct objects yet.
	if (!Apply(*Left, FString(TEXT("int32 Score = 5;\n    int32 Read() const { return Score; }\n    UFUNCTION(BlueprintPure)\n    ")) +
		Left->CppType + TEXT(" Combine(const ") + Right->CppType +
		TEXT("& Other) const { auto Copy = *this; Copy.Score += Other.Offset(*this); return Copy; }\n")
		TEXT("    UFUNCTION(BlueprintPure)\n    int32 Sum(const TArray<") + Point->CppType +
		TEXT(">& Items) const { int32 Total = 0; for (const auto& Item : Items) Total += Item.Amount; return Total; }\n")
		TEXT("    UFUNCTION(BlueprintPure)\n    int32 Lookup(const TMap<FName, ") + Point->CppType +
		TEXT(">& Items) const { return Items.Num(); }")) ||
		!Apply(*Right, FString(TEXT("int32 Value = 7;\n    UFUNCTION(BlueprintPure)\n    int32 Offset(const ")) + Left->CppType +
			TEXT("& Input) const { return Value + Input.Read(); }")) ||
		!Apply(*Point, TEXT("int32 Amount = 3;"))) return false;

	TArray<FString> Files;
	FText Error;
	if (!Left->PreviewHeadersForTest(Files, Error)) { AddError(Error.ToString()); return false; }
	const FString Other = TEXT("#include \"Game/SignatureTypes/ClingRight") + Suffix + TEXT(".h\"");
	const FString Data = TEXT("#include \"Game/SignatureTypes/ClingPoint") + Suffix + TEXT(".h\"");
	if (!TestTrue(TEXT("No include cycle, complete definitions in both translation unit and wrapper"),
		Files.Num() == 7 && Files[0].Contains(TEXT("struct ") + Right->CppType + TEXT(";")) &&
		!Files[0].Contains(Other) && Files[1].Contains(Other) && Files[1].Contains(Data) &&
		Files[5].Contains(Data) && Files[5].Contains(Other) && Files[5].Contains(Right->CppType + TEXT("_Offset(")))) return false;
	FClingStructLibrary Check;
	FString Marker, Body;
	if (!TestTrue(TEXT("A signature-only dependency survives a library update"),
		Files[5].Split(TEXT("\n"), &Marker, &Body) && Check.Restore(Body))) return false;

	FString Original;
	if (!FClingStructDocument::Read(*Left, Original, Reason)) return false;
	FClingStructDocument::Edit(*Left, Original.Replace(*Right->CppType, TEXT("FClingUnknownSignatureType")));
	if (!TestFalse(TEXT("Unknown peer rejected before UHT"), FClingStructDocument::Apply(*Left, Reason))) return false;
	FClingStructDocument::Discard(*Left);
	if (!bSave && !bReload) return true;
	if (!Left->GenerateHeaders(Error)) { AddError(Error.ToString()); return false; }
	if (bSave && (!Save(Left) || !Save(Right) || !Save(Point))) return false;
	const double Deadline = FPlatformTime::Seconds() + 300.;
	AddCommand(new FFunctionLatentCommand([this, Deadline]()
	{
		const auto State = ClingFileScripts::GetStatus();
		if (State.Phase == TEXT("active"))
		{
			if (!CheckSignatureTypes(*this)) AddError(TEXT("Failed to invoke the registered struct signatures."));
			return true;
		}
		if (FPlatformTime::Seconds() < Deadline && !State.Phase.EndsWith(TEXT("_failed")) &&
			State.Phase != TEXT("configuration_required") && State.Phase != TEXT("restart_required")) return false;
		AddError(State.Phase + TEXT(" ") + State.Message);
		return true;
	}));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingStructPropertySyntaxTest, "UECling.ScriptStruct.PropertySpecifiers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingStructPropertySyntaxTest::RunTest(const FString&)
{
	const FString Key = TEXT("ClingProps") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12);
	auto* Asset = ClingStructTest::Make(*(TEXT("/Game/Ability/") + Key));
	if (!TestNotNull(TEXT("Struct fixture"), Asset)) return false;
	const FString Macro = TEXT("UPROPERTY(BlueprintReadOnly, Category=\"Stats|Combat\",\n")
		TEXT("        EditDefaultsOnly, meta=(ToolTip=\"Points, (base)\", ClampMin=\"0\"))");
	const FString Input = TEXT("USTRUCT(BlueprintType)\nstruct F") + Key + TEXT("\n{\n    GENERATED_BODY()\n    ") +
		Macro + TEXT("\n    int32 Points{7};\n    UPROPERTY()\n    float Ratio = {0.5f};\n};\n");
	FString Error, Projected;
	FClingStructDocument::Edit(*Asset, Input);
	if (!FClingStructDocument::Apply(*Asset, Error)) { AddError(Error); return false; }
	Asset->Fields.Swap(0, 1);
	if (!FClingStructDocument::Read(*Asset, Projected, Error)) { AddError(Error); return false; }
	TestTrue(TEXT("Details reorder preserves the two macros"), Projected.Contains(Macro + TEXT("\n    int32 Points")) &&
		Projected.Contains(TEXT("UPROPERTY()\n    float Ratio")));
	TArray<FString> Files;
	FText Issue;
	if (!Asset->PreviewHeadersForTest(Files, Issue)) { AddError(Issue.ToString()); return false; }
	TestTrue(TEXT("The UHT mirror preserves both declarations"), Files.ContainsByPredicate([&](const FString& Text)
	{
		return Text.Contains(Macro + TEXT("\n    int32 Points")) && Text.Contains(TEXT("UPROPERTY()\n    float Ratio"));
	}));
	Asset->Fields.Swap(0, 1);
	Asset->Fields[0].Name = TEXT("BasePoints");
	Files.Reset();
	if (!Asset->PreviewHeadersForTest(Files, Issue)) { AddError(Issue.ToString()); return false; }
	TestTrue(TEXT("A Details rename preserves its macro in the UHT mirror"),
		Files.ContainsByPredicate([&](const FString& Text) { return Text.Contains(Macro + TEXT("\n    int32 BasePoints")); }));
	FClingStructDocument::Edit(*Asset, Input.Replace(TEXT("UPROPERTY()"), TEXT("UPROPERTY(DuplicateTransient)")));
	TestTrue(TEXT("A class-only specifier cannot be published on a struct"),
		!FClingStructDocument::Apply(*Asset, Error) && Error.Contains(TEXT("DuplicateTransient")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingStructLiteralTest, "UECling.ScriptStruct.FieldDefaults",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingStructLiteralTest::RunTest(const FString&)
{
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	const FString Key = TEXT("ClingScalar") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12);
	auto* Asset = ClingStructTest::Make(*(TEXT("/Game/Ability/") + Key));
	if (!TestNotNull(TEXT("Default fixture"), Asset)) return false;
	FString Input = TEXT("USTRUCT(BlueprintType)\nstruct F") + Key + TEXT("\n{\n    GENERATED_BODY()\n");
	for (const TCHAR* Declaration : {
		TEXT("float Ratio = 0.1f;"), TEXT("double Radius = 1.0000000000000002;"),
		TEXT("int64 Count = 9007199254740993LL;"), TEXT("bool bReady = true;"),
		TEXT("FName Label = FName(TEXT(\"Alpha\"));"), TEXT("FText Caption = FText::FromString(TEXT(\"Hello\"));"),
		TEXT("FVector Offset = FVector(1.0, 2, -3.0);"), TEXT("FRotator Heading = FRotator(5, 45, -5);"),
		TEXT("FLinearColor Tint = FLinearColor(0.1f, 0.2f, 0.3f, 1.f);"), TEXT("float Unset;"),
		TEXT("TArray<float> Samples;"), TEXT("TArray<double> Spectrum;"), TEXT("float Maximum = 3.40282347e+38f;")})
	{
		Input += FString(TEXT("    UPROPERTY(EditAnywhere, BlueprintReadWrite)\n    ")) + Declaration + TEXT("\n");
	}
	Input += TEXT("};\n");
	FString Actual, Error;
	auto Apply = [&](const FString& Draft)
	{
		FClingStructDocument::Edit(*Asset, Draft);
		if (FClingStructDocument::Apply(*Asset, Error)) return true;
		AddError(Error);
		return false;
	};
	if (!Apply(Input) || !TestEqual(TEXT("Literal count"), Asset->Fields.Num(), 13)) return false;
	auto& Fields = Asset->Fields;
	if (!TestTrue(TEXT("Defaults retain precision and value"),
		Fields[0].InitialFloat == 0.1f && Fields[1].InitialDouble == 1.0000000000000002 &&
		Fields[2].InitialInt64 == 9007199254740993LL && Fields[3].bInitialBool && Fields[4].InitialName == TEXT("Alpha") &&
		Fields[5].InitialText == TEXT("Hello") && Fields[6].InitialVector == FVector(1., 2., -3.) &&
		Fields[7].InitialRotator == FRotator(5., 45., -5.) && Fields[8].InitialColor == FLinearColor(.1f, .2f, .3f, 1.f) &&
		Fields[9].InitialFloat == 0.f && Fields[10].bArray && Fields[10].Type == EClingStructField::Float &&
		Fields[11].bArray && Fields[11].Type == EClingStructField::Double && Fields[12].InitialFloat == MAX_flt)) return false;
	if (!FClingStructDocument::Read(*Asset, Actual, Error) || !TestEqual(TEXT("Kept exact initializer spelling"), Actual, Input)) return false;
	Fields[9].InitialFloat = -0.125f;
	Fields[2].InitialInt64 = MIN_int64;
	Fields[7].InitialRotator = FRotator::ZeroRotator;
	if (!FClingStructDocument::Read(*Asset, Actual, Error) || !TestTrue(TEXT("Details project changed values only"),
		Actual.Contains(TEXT("Unset = -0.125f;")) && Actual.Contains(TEXT("Count = MIN_int64;")) &&
		Actual.Contains(TEXT("FRotator::ZeroRotator")) && Actual.Contains(TEXT("Ratio = 0.1f;"))) ||
		!Apply(Actual) || Fields[2].InitialInt64 != MIN_int64) return false;
	for (const TCHAR* Bad : { TEXT("1e100f"), TEXT("1e-100f"), TEXT("NAN"), TEXT("Compute()") })
	{
		FClingStructDocument::Edit(*Asset, Actual.Replace(TEXT("0.1f;"), *(FString(Bad) + TEXT(";"))));
		if (!TestFalse(TEXT("Invalid literal stays a draft"), FClingStructDocument::Apply(*Asset, Error))) return false;
		FClingStructDocument::Discard(*Asset);
	}
	return TestTrue(TEXT("Rejected defaults keep the last applied field values"), Fields[0].InitialFloat == 0.1f);
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingStructMethodsTest, "UECling.ScriptStruct.InheritanceAndMethods",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingStructMethodsTest::RunTest(const FString&)
{
	using namespace ClingStructTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest"))) return true;
	const bool bSave = FParse::Param(FCommandLine::Get(), TEXT("ClingStructMethodsSave"));
	const bool bReload = FParse::Param(FCommandLine::Get(), TEXT("ClingStructMethodsReload"));
	const FString Suffix = bSave || bReload ? FString() : TEXT("_") + FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(10);
	auto Definition = [&](const FString& Name)
	{
		const FString Package = TEXT("/Game/Ability/") + Name + Suffix;
		return bReload ? LoadObject<UClingScriptStruct>(nullptr, *(Package + TEXT(".") + Name + Suffix)) : Make(*Package);
	};
	auto* Base = Definition(TEXT("ClingAbilityBase"));
	auto* Stats = Definition(TEXT("ClingAbilityStats"));
	if (!Base || !Stats) return false;
	FString Error, Text;
	FText Message;
	auto Apply = [&](UClingScriptStruct& Asset, const FString& Draft)
	{
		FClingStructDocument::Edit(Asset, Draft);
		if (FClingStructDocument::Apply(Asset, Error)) return true;
		AddError(Error);
		return false;
	};
	auto Reject = [&](UClingScriptStruct& Asset, const FString& Draft, const TCHAR* Reason)
	{
		FClingStructDocument::Edit(Asset, Draft);
		const bool bRejected = !FClingStructDocument::Apply(Asset, Error) && !Error.IsEmpty() &&
			FClingStructDocument::HasDraft(Asset);
		FClingStructDocument::Discard(Asset);
		return TestTrue(Reason, bRejected);
	};
	const FString BaseName = TEXT("FClingAbilityBase") + Suffix;
	const FString StatsName = TEXT("FClingAbilityStats") + Suffix;
	const FString Start = TEXT("USTRUCT(BlueprintType)\nstruct ");
	const FString Head = TEXT("\n{\n    GENERATED_BODY()\n\n    UPROPERTY(EditAnywhere, BlueprintReadWrite)\n    int32 ");
	const FString Parent = Start + BaseName + TEXT(" : public FTableRowBase") + Head + TEXT("Points = 6;\n")
		TEXT("    int32 Read() const { return Points; }\n};\n");
	const FString Child = TEXT("#include \"Math/UnrealMathUtility.h\"\n") + Start + StatsName + TEXT(" : public ") + BaseName +
		Head + TEXT("Bonus = 3;\n\n    // Preserve nested braces and literals.\n")
		TEXT("    int32 Score(int32 Scale) const { auto Twice = [](int32 X) { return X * 2; }; return Twice(Read() + Bonus) * Scale; }\n")
		TEXT("    UPROPERTY(EditAnywhere, BlueprintReadWrite)\n    float Weight = 0.f;\n")
		TEXT("    void Add(int32 Delta) { Bonus += Delta; }\n};\n");
	if (!bReload && (!Apply(*Base, Parent) || !Apply(*Stats, Child))) return false;
	if (!TestTrue(TEXT("Native and asset parents"), Base->ParentStruct.Kind == EClingStructParent::NativeStruct &&
		Base->ParentStruct.NativeType == TEXT("FTableRowBase") && Stats->ParentStruct.Script.LoadSynchronous() == Base &&
		Stats->Fields.Num() == 2 && Stats->Fields[0].InitialInteger == 3)) return false;
	if (!FClingStructDocument::Read(*Stats, Text, Error) || !TestEqual(TEXT("Lossless methods between fields"), Text, Child)) return false;
	Stats->Fields[0].InitialInteger = 4;
	if (!FClingStructDocument::Read(*Stats, Text, Error) ||
		!TestEqual(TEXT("Details changes only a literal"), Text, Child.Replace(TEXT("Bonus = 3;"), TEXT("Bonus = 4;")))) return false;
	Stats->Fields[0].InitialInteger = 3;
	if (!Reject(*Stats, Child.Replace(*BaseName, *StatsName), TEXT("No self inheritance")) ||
		!Reject(*Stats, Child.Replace(*BaseName, TEXT("FNoSuchClingBase")), TEXT("No unresolved base")) ||
		!Reject(*Stats, Child.Replace(TEXT("Bonus ="), TEXT("Points =")), TEXT("No shadowed base field")) ||
		!Reject(*Stats, Child.Replace(TEXT("Bonus ="), TEXT("Score =")), TEXT("No property and method collision")) ||
		!Reject(*Stats, Child.Replace(TEXT("void Add("), TEXT("TSharedPtr<int32> State;\n    void Add(")), TEXT("No unreflected state")) ||
		!Reject(*Stats, Child.Replace(TEXT(" : public "), TEXT(" : private ")), TEXT("No private base")) ||
		!Reject(*Stats, Child.Replace(*BaseName, *(BaseName + TEXT(", public FTableRowBase"))), TEXT("No multiple inheritance")) ||
		!Reject(*Base, Parent.Replace(TEXT("FTableRowBase"), *StatsName), TEXT("No inheritance cycle"))) return false;
	TArray<FString> Headers;
	if (!Stats->PreviewHeadersForTest(Headers, Message)) { AddError(Message.ToString()); return false; }
	if (!TestTrue(TEXT("Mirrors use native and Script Struct include paths with complete methods"),
		Headers.Num() == 2 && Headers[0].Contains(TEXT("#include \"Engine/DataTable.h\"")) && Headers[0].Contains(TEXT(" : public FTableRowBase")) &&
		Headers[1].Contains(TEXT("#include \"Game/Ability/") + BaseName.Mid(1) + TEXT(".h\"")) &&
		Headers[1].Contains(TEXT(" : public ") + BaseName) && Headers[1].Contains(TEXT("Twice(Read() + Bonus)")) &&
		Headers[1].Contains(TEXT("void Add(int32 Delta)")) && Headers[1].Contains(TEXT("Math/UnrealMathUtility.h")))) return false;
	if (bSave)
	{
		if (!Stats->GenerateHeaders(Message)) { AddError(Message.ToString()); return false; }
		if (!Save(Base) || !Save(Stats)) return false;
	}
	if ((bSave || bReload) && !Reject(*Stats, Child.Replace(*BaseName, TEXT("FTableRowBase")), TEXT("Published base is stable"))) return false;
	if (bSave || bReload)
	{
		if (bReload && !Stats->GenerateHeaders(Message)) { AddError(Message.ToString()); return false; }
		const double Deadline = FPlatformTime::Seconds() + 300.;
		AddCommand(new FFunctionLatentCommand([this, Deadline]()
		{
			const auto State = ClingFileScripts::GetStatus();
			if (State.Phase != TEXT("active"))
			{
				if (FPlatformTime::Seconds() < Deadline && !State.Phase.EndsWith(TEXT("_failed"))
					&& State.Phase != TEXT("configuration_required") && State.Phase != TEXT("restart_required")) return false;
				AddError(State.Phase + TEXT(" ") + State.Message);
				return true;
			}
			const FString Package = FString::Printf(TEXT("/Script/%sScripts."), FApp::GetProjectName());
			auto* ParentType = FindObject<UScriptStruct>(nullptr, *(Package + TEXT("ClingAbilityBase")));
			auto* ChildType = FindObject<UScriptStruct>(nullptr, *(Package + TEXT("ClingAbilityStats")));
			if (!TestTrue(TEXT("Registered native and script base types"), ParentType && ChildType &&
				ParentType->GetCppStructOps() && ChildType->GetCppStructOps() &&
				ChildType->GetSuperStruct() == ParentType && ParentType->GetSuperStruct() == FTableRowBase::StaticStruct())) return true;
			auto* Points = FindFProperty<FIntProperty>(ChildType, TEXT("Points"));
			auto* Bonus = FindFProperty<FIntProperty>(ChildType, TEXT("Bonus"));
			auto* Weight = FindFProperty<FFloatProperty>(ChildType, TEXT("Weight"));
			FStructOnScope Instance(ChildType);
			TestTrue(TEXT("Native defaults and exact inherited property types"), Points && Bonus && Weight &&
				Points->GetOwnerStruct() == ParentType && Bonus->GetOwnerStruct() == ChildType &&
				Points->GetPropertyValue_InContainer(Instance.GetStructMemory()) == 6 &&
				Bonus->GetPropertyValue_InContainer(Instance.GetStructMemory()) == 3 &&
				Weight->GetPropertyValue_InContainer(Instance.GetStructMemory()) == 0.f);
			AddInfo(TEXT("Registered ") + ChildType->GetPathName() + TEXT(" : ") + ParentType->GetPathName() + TEXT(" : FTableRowBase"));
			return true;
		}));
	}
	UE_LOG(LogTemp, Display, TEXT("ClingStructMethods save=%d reload=%d parent=FTableRowBase script=%s headers=%d"), bSave, bReload, *StatsName, Headers.Num());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingStructViewsTest, "UECling.ScriptStruct.Views",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingStructViewsTest::RunTest(const FString&)
{
	using namespace ClingStructTest;
	if (!FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Requires an isolated editor and -ClingScriptMethodTest."));
		return true;
	}
	FString Reload, ScreenshotDir;
	const bool bReload = FParse::Value(FCommandLine::Get(), TEXT("ClingStructViewReload="), Reload);
	const bool bExample = !bReload && FParse::Param(FCommandLine::Get(), TEXT("ClingStructViewExample"));
	const bool bScreenshot = FParse::Value(FCommandLine::Get(), TEXT("ClingViewScreenshots="), ScreenshotDir);
	const FString Id = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(10);
	const FString Package = TEXT("/Game/Combat/Damage_") + Id;
	UClingScriptStruct* Asset = nullptr;
	if (bReload) Asset = LoadObject<UClingScriptStruct>(nullptr, *Reload);
	else
	{
		const auto Factories = FModuleManager::LoadModuleChecked<FAssetToolsModule>("AssetTools").Get().GetNewAssetFactories();
		const auto* Found = Factories.FindByPredicate([](const UFactory* Factory)
		{
			return Factory && Factory->IsA<UClingScriptStructFactory>() && Factory->ShouldShowInNewMenu()
				&& (Factory->GetMenuCategories() & EAssetTypeCategories::Misc);
		});
		if (!TestNotNull(TEXT("Content Browser lists Cling Script Struct"), Found)) return false;
		auto* Factory = NewObject<UClingScriptStructFactory>();
		Asset = Cast<UClingScriptStruct>(Factory->FactoryCreateNew(UClingScriptStruct::StaticClass(), CreatePackage(*Package),
			FName(*FPackageName::GetLongPackageAssetName(Package)), RF_Public | RF_Standalone, nullptr, GWarn));
	}
	if (!TestNotNull(TEXT("Script Struct asset"), Asset)) return false;
	UClingScriptStruct* Child = nullptr;
	if (!bReload)
	{
		Child = Make(*(TEXT("/Game/Combat/Hit_") + Id));
		if (!TestNotNull(TEXT("Script Struct dependency"), Child)) return false;
		Add(*Child, TEXT("Position"), EClingStructField::Vector);
		Add(*Asset, TEXT("Amount"), EClingStructField::Int32).InitialInteger = 5;
		Add(*Asset, TEXT("Label"), EClingStructField::String).InitialString = TEXT("Hit");
		auto& Hits = Add(*Asset, TEXT("Hits"), EClingStructField::ScriptStruct);
		Hits.Struct = Child;
		Hits.bArray = true;
	}
	else
	{
		if (!TestEqual(TEXT("Reload added property"), Asset->Fields.Num(), 4)) return false;
		Child = Asset->Fields[2].Struct.LoadSynchronous();
		if (!TestNotNull(TEXT("Restored child asset"), Child)) return false;
	}
	const FString File = FPaths::ProjectDir() / ClingFileScripts::SourceDirectory() / (Asset->GetPackage()->GetName().Mid(1) + TEXT(".h"));
	const FDateTime OriginalStamp = IFileManager::Get().GetTimeStamp(*File);
	const FString InitialType = Asset->CppType;
	const auto* Registry = Asset->GetClass();
	auto* Editors = GEditor->GetEditorSubsystem<UAssetEditorSubsystem>();
	if (!TestTrue(TEXT("Open existing struct asset type"), Editors->OpenEditorForAsset(Asset))) return false;
	ON_SCOPE_EXIT { Editors->CloseAllEditorsForAsset(Asset); };
	auto* Instance = Editors->FindEditorForAsset(Asset, false);
	if (!TestTrue(TEXT("Open specialized editor"), Instance && Instance->GetEditorName() == TEXT("ClingScriptStructEditor"))) return false;
	auto* Editor = static_cast<FClingStructEditor*>(Instance);
	const auto Check = [&](const TCHAR* Label, bool bCondition)
	{
		if (TestTrue(Label, bCondition)) return true;
		if (!Editor->Error.IsEmpty()) AddError(Editor->Error);
		return false;
	};
	auto Capture = [&](const TCHAR* Name)
	{
		return !bScreenshot || ClingViewTest::Capture(Editor->ActiveTab.Pin()->GetContent(), ScreenshotDir, Name);
	};
	if (!Check(TEXT("Original Details view"), Editor->Details && !Editor->bText)) return false;
	Editor->Switch(true);
	if (!Check(TEXT("Switch to USTRUCT source"), Editor->bText && Editor->Code)) return false;
	FString ExpectedView;
	if (FParse::Value(FCommandLine::Get(), TEXT("ClingExpectedCodeView="), ExpectedView) && Editor->Code)
	{
		const bool bHosted = Editor->Code->GetHosted().IsValid();
		AddInfo(bHosted ? TEXT("Structure text editor uses UECppEditor.Fragment.v1") : TEXT("Structure text editor uses basic Slate"));
		if (!TestEqual(TEXT("Structure text editor provider"), bHosted, ExpectedView == TEXT("hosted"))) return false;
	}
	const FString Initial = Editor->Code->GetText().ToString();
	if (!Check(TEXT("Mirrored type and dependency names"), Initial.Contains(TEXT("USTRUCT(BlueprintType)")) &&
		Initial.Contains(TEXT("TArray<FCombatHit_")) && Initial.Contains(TEXT("> Hits;")))) return false;
	Editor->Search->SetText(FText::FromString(TEXT("FCombatHit_")));
	if (!Check(TEXT("Find the nested type in source"), Editor->Code->GetTextWidget()->GetNumSearchResults() == 1)) return false;
	Editor->Switch(false);
	if (!Check(TEXT("Inspecting does not change generated type or create a draft"),
		!FClingStructDocument::HasDraft(*Asset) && Asset->CppType == InitialType && !Editor->bText)) return false;
	if (!bReload)
	{
		Editor->AddMethod(EClingStructMethod::Callable);
		Editor->AddMethod(EClingStructMethod::Pure);
		Editor->AddMethod(EClingStructMethod::Cpp);
		Editor->AddMethod(EClingStructMethod::Cpp);
		TArray<FClingStructDocument::FLocation> Entries;
		FString Reason;
		if (!Check(TEXT("Methods enter the shared editor as a draft"), Editor->bText && Editor->Code &&
			FClingStructDocument::HasDraft(*Asset) && FClingStructDocument::ListMethods(Editor->Code->GetText().ToString(), Entries, Reason) &&
			Entries.Num() == 4 && Entries[0].Kind == EClingStructMethod::Callable && Entries[1].Kind == EClingStructMethod::Pure &&
			Entries[2].Kind == EClingStructMethod::Cpp && Entries[3].Signature == TEXT("void Helper2()"))) return false;
		auto Menu = Editor->MethodMenu();
		Editor->JumpToMethod(Entries[1].Line);
		if (!Check(TEXT("Jump to the reflected signature"), Editor->Code->GetCursorLocation().GetLineIndex() == Entries[1].Line) ||
			!Check(TEXT("Method draft screenshot"), Capture(TEXT("struct-methods.png")))) return false;
		Editor->Discard();
		if (!Check(TEXT("Discarding method draft restores source and fields"), Editor->Code &&
			Editor->Code->GetText().ToString() == Initial && !FClingStructDocument::HasDraft(*Asset))) return false;
		Editor->Switch(false);
	}
	if (bReload)
	{
		TestTrue(TEXT("Restore field formatting and comments"), Initial.Contains(TEXT("/* damage */")) && Initial.Contains(TEXT("// 命中信息")));
		TestEqual(TEXT("Restored numeric default"), Asset->Fields[0].InitialInteger, 23);
		TestTrue(TEXT("Restore array kind and typed reference"), Asset->Fields[2].bArray && Asset->Fields[2].Struct.Get() == Child);
		if (!InitialType.IsEmpty() && !Asset->IncludePath.IsEmpty())
		{
			Editor->Switch(true);
			const auto Protected = [&](const FString& Candidate, const TCHAR* Expected)
			{
				Editor->Code->SetText(FText::FromString(Candidate));
				Editor->Switch(false);
				return Check(Expected, Editor->bText && Editor->Error.Contains(Expected) &&
					Editor->Code->GetText().ToString() == Candidate && Asset->CppType == InitialType &&
					Asset->Fields.Num() == 4 && Asset->Fields[0].Name == TEXT("Amount") &&
					Asset->Fields[0].InitialInteger == 23 && Asset->Fields[2].Struct.Get() == Child);
			};
			if (!Protected(Initial.Replace(*InitialType, TEXT("FNewIdentity")), TEXT("Keep the published type")) ||
				!Protected(Initial.Replace(TEXT(" Amount ="), TEXT(" Total =")), TEXT("Saved Blueprints may lose")) ||
				!Protected(Initial.Replace(TEXT("FString> Tags"), TEXT("int32> Tags")), TEXT("requires a data migration"))) return false;
			Editor->Discard();
			if (!Check(TEXT("Discard unsafe edit restores original declaration"), Editor->Code->GetText().ToString() == Initial)) return false;
			Editor->Switch(false);
			UE_LOG(LogTemp, Display, TEXT("ClingStructViews protected=identity,rename,type_change restored=1"));
		}
	}
	else
	{
		Editor->Switch(true);
		const FString Source = Initial.Replace(TEXT("int32 Amount = 5;"), TEXT("int32   Amount = 17 /* damage */;"))
			.Replace(TEXT("TArray<"), TEXT("// 命中信息\n    TArray<"))
			.Replace(TEXT("};"), TEXT("\n    UPROPERTY(EditAnywhere, BlueprintReadWrite)\n    TArray<FString> Tags;\n};"));
		Editor->Code->SetText(FText::FromString(Source));
		Editor->Switch(false);
		if (!Check(TEXT("Apply text to the same definition"), !Editor->bText && Asset->GetClass() == Registry &&
			Asset->Fields.Num() == 4 && Asset->Fields[0].InitialInteger == 17 &&
			Asset->Fields[2].Struct.Get() == Child && Asset->Fields[2].bArray &&
			Asset->Fields[3].Type == EClingStructField::String && Asset->Fields[3].bArray)) return false;
		if (FParse::Param(FCommandLine::Get(), TEXT("ClingViewTestUndo")) && !bExample && FApp::IsUnattended())
		{
			if (!Check(TEXT("Undo conversion restores the exact draft"), GEditor->UndoTransaction() &&
				Editor->bText && Editor->Code && Editor->Code->GetText().ToString() == Source &&
				Asset->Fields.Num() == 3 && Asset->Fields[0].InitialInteger == 5)) return false;
			if (!Check(TEXT("Redo conversion restores Details and nested reference"), GEditor->RedoTransaction() &&
				!Editor->bText && !FClingStructDocument::HasDraft(*Asset) && Asset->Fields.Num() == 4 &&
				Asset->Fields[0].InitialInteger == 17 && Asset->Fields[2].Struct.Get() == Child)) return false;
			UE_LOG(LogTemp, Display, TEXT("ClingStructViews undo=5 redo=17 child=restored"));
		}
		Editor->Switch(true);
		TestEqual(TEXT("Lossless field round trip"), Editor->Code->GetText().ToString(), Source);
		Editor->Switch(false);
		Asset->Modify();
		Asset->Fields[0].InitialInteger = 23;
		Asset->PostEditChange();
		Editor->Switch(true);
		const FString Updated = Source.Replace(TEXT("17 /* damage */"), TEXT("23 /* damage */"));
		if (!Check(TEXT("Changing a field patches its literal only"), Editor->Code->GetText().ToString() == Updated)) return false;
		auto Reject = [&](const TCHAR* Why, const FString& Invalid)
		{
			Editor->Code->SetText(FText::FromString(Invalid));
			Editor->Switch(false);
			return Check(Why, Editor->bText && !Editor->Error.IsEmpty() && Editor->Code->GetText().ToString() == Invalid &&
				Asset->Fields.Num() == 4 && Asset->Fields[0].InitialInteger == 23 && Asset->Fields[2].Struct.Get() == Child);
		};
		if (!Reject(TEXT("No unknown dependency"), Updated.Replace(TEXT("FCombatHit_"), TEXT("FUnknown_"))) ||
			!Reject(TEXT("No duplicate fields"), Updated.Replace(TEXT(" Tags;"), TEXT(" Amount;"))) ||
			!Reject(TEXT("No C++ keyword as a field"), Updated.Replace(TEXT(" Tags;"), TEXT(" for;"))) ||
			!Reject(TEXT("Do not run C++ expressions as defaults"), Updated.Replace(TEXT("23 /* damage */"), TEXT("Compute()"))) ||
			!Reject(TEXT("No dropped declarations"), Updated.Replace(TEXT("};"), TEXT("void Run();\n};")))) return false;
		FText Message;
		TArray<FString> Headers;
		if (!Check(TEXT("No stale export while an edit is unfinished"),
			!Asset->PreviewHeadersForTest(Headers, Message) && Message.ToString().Contains(TEXT("draft")))) return false;
		Editor->Discard();
		TestEqual(TEXT("Restore latest field projection"), Editor->Code->GetText().ToString(), Updated);
		Editor->Switch(false);
		FClingStructDocument::Edit(*Child, TEXT("/* editing dependency */"));
		if (!Check(TEXT("A dependent export sees a pending child edit"),
			!Asset->PreviewHeadersForTest(Headers, Message) && Message.ToString().Contains(Child->GetName()))) return false;
		FClingStructDocument::Discard(*Child);
	}
	FText Reason;
	TArray<FString> Headers;
	if (!Check(TEXT("Collapsed field summaries match C++ types"),
		ClingScriptStructPrivate::DisplayType(Asset->Fields[3]) == TEXT("TArray<FString>") &&
		ClingScriptStructPrivate::DisplayType(Asset->Fields[2]).StartsWith(TEXT("TArray<FCombatHit_")))) return false;
	if (!Asset->PreviewHeadersForTest(Headers, Reason)) { AddError(Reason.ToString()); return false; }
	if (!Check(TEXT("Two native UHT inputs, in dependency order"), Headers.Num() == 2 &&
		Headers[0].Contains(Child->GetName() + TEXT(".generated.h")) &&
		Headers[1].Contains(Child->GetPackage()->GetName().Mid(1) + TEXT(".h")) &&
		Headers[1].Contains(Asset->GetName() + TEXT(".generated.h")) &&
		Headers[1].Contains(TEXT("int32 Amount = 23;")) && Headers[1].Contains(TEXT("TArray<FString> Tags;")))) return false;
	TestTrue(TEXT("Fields screenshot"), Capture(TEXT("struct-fields.png")));
	Editor->Switch(true);
	TestTrue(TEXT("Structure screenshot"), Capture(TEXT("struct-source.png")));
	Editor->Switch(false);
	TestEqual(TEXT("View changes never write the mirrored header"), IFileManager::Get().GetTimeStamp(*File), OriginalStamp);
	if (bExample)
	{
		if (!Check(TEXT("Save both assets"), Save(Child) && Save(Asset))) return false;
		UE_LOG(LogTemp, Display, TEXT("ClingStructViews fixture=%s"), *Asset->GetPathName());
	}
	UE_LOG(LogTemp, Display, TEXT("ClingStructViews reload=%d data_asset=%s child=%s fields=%d headers=%d"),
		bReload, *Asset->GetName(), *Child->GetName(), Asset->Fields.Num(), Headers.Num());
	if (bReload && FParse::Param(FCommandLine::Get(), TEXT("ClingStructViewCompile")))
	{
		Editor->Switch(true);
		const auto OriginalWidget = Editor->Code;
		const FTextLocation Cursor(6, 5);
		Editor->Code->GoTo(Cursor);
		Editor->OnKey(FGeometry(), FKeyEvent(EKeys::F7, FModifierKeysState(), 0, false, 0, 0));
		if (!Check(TEXT("Export mirrored headers from the text view"), Editor->Error.IsEmpty() &&
			Editor->bText && Editor->Code == OriginalWidget && Editor->Code->GetCursorLocation() == Cursor &&
			!Editor->RequestStatus.IsEmpty() && FPaths::FileExists(File) && !Asset->CppType.IsEmpty() && !Child->CppType.IsEmpty())) return false;
		const FString Root = FString::Printf(TEXT("/Script/%sScripts."), FApp::GetProjectName());
		const FString Owner = Root + Asset->CppType.Mid(1);
		const FString Nested = Root + Child->CppType.Mid(1);
		const double Deadline = FPlatformTime::Seconds() + 300.;
		const FString ChildPath = Child->GetPathName();
		AddCommand(new FFunctionLatentCommand([this, Deadline, Owner, Nested, Reload, ChildPath]()
		{
			const auto State = ClingFileScripts::GetStatus();
			if (State.Phase == TEXT("active"))
			{
				auto* Native = FindObject<UScriptStruct>(nullptr, *Owner);
				auto* Element = FindObject<UScriptStruct>(nullptr, *Nested);
				if (!TestTrue(TEXT("Two Blueprint usable native script structs"), Native && Element &&
					!Native->IsA<UUserDefinedStruct>() && UEdGraphSchema_K2::IsAllowableBlueprintVariableType(Native))) return true;
				auto* Values = FindFProperty<FArrayProperty>(Native, TEXT("Hits"));
				auto* Inner = Values ? CastField<FStructProperty>(Values->Inner) : nullptr;
				auto* Tags = FindFProperty<FArrayProperty>(Native, TEXT("Tags"));
				auto* Amount = FindFProperty<FIntProperty>(Native, TEXT("Amount"));
				auto* Label = FindFProperty<FStrProperty>(Native, TEXT("Label"));
				if (!TestTrue(TEXT("Text-authored array and original dependency"), Inner && Inner->Struct == Element &&
					Tags && CastField<FStrProperty>(Tags->Inner) && Amount && Label)) return true;
				FStructOnScope Value(Native);
				const int32 Default = Amount->GetPropertyValue_InContainer(Value.GetStructMemory());
				if (!TestEqual(TEXT("Text and Details default survived UHT"), Default, 23) ||
					!TestEqual(TEXT("String default survived UHT"), Label->GetPropertyValue_InContainer(Value.GetStructMemory()), FString(TEXT("Hit")))) return true;
				UE_LOG(LogTemp, Display, TEXT("ClingStructViews native=%s generation=%s Amount=%d array=%s"),
					*Owner, *State.ActiveGeneration, Default, *Inner->Struct->GetPathName());
				if (FParse::Param(FCommandLine::Get(), TEXT("ClingStructViewSaveCompiled")))
				{
					auto* ParentAsset = LoadObject<UClingScriptStruct>(nullptr, *Reload);
					auto* ChildAsset = LoadObject<UClingScriptStruct>(nullptr, *ChildPath);
					TestTrue(TEXT("Save compiled struct fixtures"), ParentAsset && ChildAsset && Save(ChildAsset) && Save(ParentAsset));
				}
				return true;
			}
			if (State.Phase.EndsWith(TEXT("_failed")) || State.Phase == TEXT("migration_required") ||
				State.Phase == TEXT("configuration_required") || FPlatformTime::Seconds() >= Deadline)
			{
				AddError(State.Phase + TEXT(" ") + State.Message);
				return true;
			}
			return false;
		}));
	}
	return true;
}
#endif
