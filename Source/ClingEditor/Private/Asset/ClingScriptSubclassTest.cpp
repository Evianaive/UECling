// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#if WITH_DEV_AUTOMATION_TESTS && PLATFORM_WINDOWS
#include "Asset/ClingScriptBlueprintFactory.h"
#include "Asset/ClingScriptCatalog.h"
#include "Asset/ClingScriptDocument.h"
#include "Asset/ClingSignatureGraph.h"
#include "Asset/SClingScriptViews.h"
#include "AssetRegistry/AssetRegistryModule.h"
#include "ClingScriptBlueprint.h"
#include "Editor.h"
#include "EdGraphSchema_K2.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "GameFramework/Actor.h"
#include "HAL/FileManager.h"
#include "ISinglePropertyView.h"
#include "K2Node_CallFunction.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "Misc/AutomationTest.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/ScopeExit.h"
#include "PropertyEditorModule.h"
#include "PropertyHandle.h"
#include "UObject/SavePackage.h"
#include "UObject/StrongObjectPtr.h"
#include "UObject/StructOnScope.h"
#include "UObject/UnrealType.h"
#include "Widgets/Input/SEditableTextBox.h"

namespace ClingSubclassTest
{
// A normal Blueprint graph passes a class pin through an SBP method.
// Connecting the nodes and invoking the compiled graph catches errors that
// cannot be detected by inspecting the UFunction's property list alone.
static bool CallFromBlueprint(UClingScriptBlueprint& Picker, UClass* Constraint, UClass* Selection)
{
	using K2 = UEdGraphSchema_K2;
	auto* Function = Picker.GeneratedClass->FindFunctionByName(TEXT("Choose"));
	const FName Name = MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("BP_ChooseItem"));
	TStrongObjectPtr<UBlueprint> BP(FKismetEditorUtilities::CreateBlueprint(UObject::StaticClass(), GetTransientPackage(), Name,
		BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), TEXT("ClingSubclassTest")));
	if (!Function || !BP) return false;
	BP->ClearFlags(RF_Public | RF_Standalone);
	BP->SetFlags(RF_Transient);
	auto* Graph = FBlueprintEditorUtils::CreateNewGraph(BP.Get(), TEXT("Pick"), UEdGraph::StaticClass(), K2::StaticClass());
	FBlueprintEditorUtils::CreateFunctionGraph<UClass>(BP.Get(), Graph, true, nullptr);
	TArray<UK2Node_FunctionEntry*> Entries;
	Graph->GetNodesOfClass(Entries);
	if (Entries.Num() != 1) return false;
	auto* Entry = Entries[0];
	auto* Result = FBlueprintEditorUtils::FindOrCreateFunctionResultNode(Entry);
	if (!Result) return false;
	FGraphNodeCreator<UK2Node_CallFunction> Creator(*Graph);
	auto* Node = Creator.CreateNode();
	Node->SetFromFunction(Function);
	Creator.Finalize();
	auto* In = Node->FindPin(TEXT("Candidate"));
	auto* Out = Node->GetReturnValuePin();
	auto* Self = Node->FindPin(K2::PN_Self);
	if (!In || !Out || !Self || In->PinType.PinCategory != K2::PC_Class || Out->PinType.PinCategory != K2::PC_Class ||
		In->PinType.PinSubCategoryObject != Constraint || Out->PinType.PinSubCategoryObject != Constraint) return false;
	auto* Target = Entry->CreateUserDefinedPin(TEXT("Picker"), Self->PinType, EGPD_Output);
	auto* Input = Entry->CreateUserDefinedPin(TEXT("Choice"), In->PinType, EGPD_Output);
	auto* Output = Result->CreateUserDefinedPin(K2::PN_ReturnValue, Out->PinType, EGPD_Input);
	auto* Then = Entry->FindPin(K2::PN_Then);
	auto* Exec = Result->FindPin(K2::PN_Execute);
	if (!Target || !Input || !Output || !Then || !Exec) return false;
	Target->MakeLinkTo(Self);
	Input->MakeLinkTo(In);
	Out->MakeLinkTo(Output);
	if (Then->LinkedTo.IsEmpty()) Then->MakeLinkTo(Exec);
	BP->FunctionGraphs.Add(Graph);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(BP.Get());
	if (BP->Status != BS_UpToDate) FKismetEditorUtilities::CompileBlueprint(BP.Get());
	if (BP->Status == BS_Error || !BP->GeneratedClass) return false;
	auto* Call = BP->GeneratedClass->FindFunctionByName(TEXT("Pick"));
	if (!Call) return false;
	auto* Receiver = FindFProperty<FObjectProperty>(Call, TEXT("Picker"));
	auto* Arg = FindFProperty<FClassProperty>(Call, TEXT("Choice"));
	auto* Ret = CastField<FClassProperty>(Call->GetReturnProperty());
	if (!Receiver || !Arg || !Ret || Arg->MetaClass != Constraint || Ret->MetaClass != Constraint) return false;
	TStrongObjectPtr<UObject> Caller(NewObject<UObject>(GetTransientPackage(), BP->GeneratedClass));
	TStrongObjectPtr<UObject> Instance(NewObject<UObject>(GetTransientPackage(), Picker.GeneratedClass));
	FStructOnScope Frame(Call);
	auto* Memory = Frame.GetStructMemory();
	Receiver->SetObjectPropertyValue_InContainer(Memory, Instance.Get());
	FEditorScriptExecutionGuard Guard;
	Arg->SetObjectPropertyValue_InContainer(Memory, Selection);
	Caller->ProcessEvent(Call, Memory);
	if (Ret->GetObjectPropertyValue_InContainer(Memory) != Selection) return false;
	Arg->SetObjectPropertyValue_InContainer(Memory, nullptr);
	Caller->ProcessEvent(Call, Memory);
	return Ret->GetObjectPropertyValue_InContainer(Memory) == nullptr;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FClingScriptSubclassTest, "UECling.ScriptBlueprint.Subclass",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)

bool FClingScriptSubclassTest::RunTest(const FString&)
{
	if (!FApp::IsUnattended() || !FParse::Param(FCommandLine::Get(), TEXT("ClingScriptMethodTest")))
	{
		AddInfo(TEXT("Run unattended with -ClingScriptMethodTest."));
		return true;
	}
	// An optional second editor process reads the first process's test assets.
	FString Token;
	const bool bDisk = FParse::Value(FCommandLine::Get(), TEXT("ClingSubclassRoundTrip="), Token);
	FGuid Id;
	if (bDisk && !FGuid::ParseExact(Token, EGuidFormats::Digits, Id)) return false;
	if (!bDisk) Token = FGuid::NewGuid().ToString(EGuidFormats::Digits);
	const FString Mount = TEXT("/Game/ClingSubclass_") + Token + TEXT("/");
	const FString Folder = FPaths::ProjectSavedDir() / TEXT("Automation/UECling/Subclass") / Token + TEXT("/");
	if (bDisk)
	{
		IFileManager::Get().MakeDirectory(*Folder, true);
		FPackageName::RegisterMountPoint(Mount, Folder);
	}
	ON_SCOPE_EXIT { if (bDisk) FPackageName::UnRegisterMountPoint(Mount, Folder); };
	const FString BaseName = TEXT("BP_Item_") + Token.Left(10);
	const FString ChildName = TEXT("BP_Potion_") + Token.Left(10);
	const FString PickupName = TEXT("BP_Pickup_") + Token.Left(10);
	const FString PickerName = TEXT("BP_Picker_") + Token.Left(10);
	const FString OwnerName = TEXT("BP_Inventory_") + Token.Left(10);
	const bool bReload = bDisk && FPackageName::DoesPackageExist(Mount + OwnerName);
	auto Open = [&](const FString& Name, UClass* Parent) -> UClingScriptBlueprint*
	{
		const FString Path = Mount + Name;
		if (bReload) return LoadObject<UClingScriptBlueprint>(nullptr, *(Path + TEXT(".") + Name));
		if (FindPackage(nullptr, *Path) || FPackageName::DoesPackageExist(Path)) return nullptr;
		auto* Factory = NewObject<UClingScriptBlueprintFactory>();
		Factory->ParentClass = Parent;
		auto* BP = Cast<UClingScriptBlueprint>(Factory->FactoryCreateNew(UClingScriptBlueprint::StaticClass(),
			CreatePackage(*Path), FName(*Name), RF_Public | RF_Standalone | RF_Transactional, nullptr, GWarn));
		if (BP) FAssetRegistryModule::AssetCreated(BP);
		return BP;
	};
	auto Compile = [&](UClingScriptBlueprint& Asset, const FString& Source)
	{
		FString Error;
		FClingScriptDocument::SetDraft(Asset, Source);
		if (FClingScriptDocument::Compile(Asset, Error)) return true;
		AddError(Asset.GetName() + TEXT(" ") + Error);
		return false;
	};
	// Load the referring asset first. Its dependencies should survive on disk.
	TStrongObjectPtr<UClingScriptBlueprint> Owner(Open(OwnerName, UObject::StaticClass()));
	TStrongObjectPtr<UClingScriptBlueprint> Base(Open(BaseName, UObject::StaticClass()));
	if (!Owner || !Base || (!bReload && !Compile(*Base, Base->MethodDocument.Replace(
		TEXT("UCLASS()"), TEXT("UCLASS(Blueprintable)"))))) return false;
	TStrongObjectPtr<UClingScriptBlueprint> Child(Open(ChildName, Base->GeneratedClass));
	TStrongObjectPtr<UClingScriptBlueprint> Pickup(Open(PickupName, AActor::StaticClass()));
	const FString Type = TEXT("U") + BaseName;
	if (!Child || !Pickup || (!bReload && !Compile(*Pickup, Pickup->MethodDocument))) return false;
	if (!bReload)
	{
		const FString Fields = TEXT("UPROPERTY(EditDefaultsOnly) TSubclassOf<") + Type + TEXT("> ParentChoice;\n"
			"UPROPERTY(EditDefaultsOnly) TSubclassOf<U") + ChildName + TEXT("> SameKind;\n};");
		if (!Compile(*Child, Child->MethodDocument.Replace(TEXT("};"), *Fields))) return false;
	}
	const auto* ParentChoice = FindFProperty<FClassProperty>(Child->GeneratedClass, TEXT("ParentChoice"));
	const auto* SameKind = FindFProperty<FClassProperty>(Child->GeneratedClass, TEXT("SameKind"));
	if (!TestTrue(TEXT("A script and its direct parent are visible without self-importing"),
		ParentChoice && ParentChoice->MetaClass == Base->GeneratedClass &&
		SameKind && SameKind->MetaClass == Child->GeneratedClass)) return false;
	const FString Header = TEXT("ScriptBlueprint") + Mount + BaseName + TEXT(".h");
	// A signature-only dependency. No field on Picker references either class.
	TStrongObjectPtr<UClingScriptBlueprint> Picker(Open(PickerName, UObject::StaticClass()));
	if (!Picker) return false;
	const FString ItemType = TEXT("TSubclassOf<") + Type + TEXT(">");
	const FString ActorType = TEXT("TSubclassOf<A") + PickupName + TEXT(">");
	FString Issue;
	if (!bReload)
	{
		const FString Prefix = TEXT("#include \"") + Header + TEXT("\"\n#include \"ScriptBlueprint") + Mount + PickupName + TEXT(".h\"\n");
		const FString Methods =
			TEXT("UFUNCTION(BlueprintPure)\nTSubclassOf<class ") + Type + TEXT("> Choose(") + ItemType +
			TEXT(" Candidate = nullptr) const { return Candidate; }\nUFUNCTION(BlueprintCallable)\nvoid CopyChoice(const ") +
			ItemType + TEXT("& From, ") + ItemType + TEXT("& Out) { Out = From; }\nUFUNCTION(BlueprintPure)\n") +
			ItemType + TEXT(" First(const TArray<") + ItemType + TEXT(">& Options) const { if (Options.IsEmpty()) return {}; return Options[0]; }\nUFUNCTION(BlueprintPure)\n") +
			TEXT("TMap<FName, ") + ItemType + TEXT("> Named(const TMap<FName, ") + ItemType +
			TEXT(">& Options) const { return Options; }\nUFUNCTION(BlueprintPure)\nTSet<") + ItemType +
			TEXT("> Unique(const TSet<") + ItemType + TEXT(">& Options) const { return Options; }\nUFUNCTION(BlueprintPure)\n") +
			ActorType + TEXT(" Pickup(") + ActorType + TEXT(" Candidate) const { return Candidate; }\n};");
		const FString Source = Prefix + Picker->MethodDocument.Replace(TEXT("};"), *Methods);
		FClingScriptDocument Parsed;
		FString Missing;
		if (!TestTrue(TEXT("A loaded script referenced only by a function still needs an import"),
			!FClingScriptDocument::Parse(*Picker, Source.Mid(Prefix.Len()), Parsed, Missing) &&
			Missing.Contains(TEXT("Script Blueprint")) && Missing.Contains(Type))) return false;
		if (!FClingScriptDocument::Parse(*Picker, Source, Parsed, Issue)) { AddError(Issue); return false; }
		for (const auto& Method : Parsed.Members)
		{
			if (!Method.bMethod || Method.IsCppOnly()) continue;
			FClingSignatureGraph Model;
			FClingMethodSignature Rebuilt;
			if (!Model.Initialize(Method, Issue) || !Model.Read(Rebuilt, Issue))
			{
				AddError(Method.Name + TEXT(" ") + Issue);
				return false;
			}
			if (!TestTrue(TEXT("Signature editor preserves the class path, spelling and import count"),
				Rebuilt.ScriptClassPaths.Num() == 1 &&
				Method.ScriptClassPaths.OrderIndependentCompareEqual(Rebuilt.ScriptClassPaths) &&
				Parsed.WriteMethod(&Method, Rebuilt) == Source)) return false;
			if (Method.Name == TEXT("Choose"))
			{
				// Simulate changing both class selectors in Kismet, then add the
				// resulting method to a new document with no script includes.
				if (!Model.Entry() || !Model.Result() || Model.Entry()->UserDefinedPins.Num() != 1 ||
					Model.Result()->UserDefinedPins.Num() != 1) return false;
				Model.Entry()->UserDefinedPins[0]->PinType.PinSubCategoryObject = Pickup->GeneratedClass.Get();
				Model.Result()->UserDefinedPins[0]->PinType.PinSubCategoryObject = Pickup->GeneratedClass.Get();
				FClingScriptDocument Blank, Again;
				if (!Model.Read(Rebuilt, Issue) || !FClingScriptDocument::Parse(*Picker, Picker->MethodDocument, Blank, Issue))
				{
					AddError(Issue);
					return false;
				}
				const FString Edited = Blank.WriteMethod(nullptr, Rebuilt);
				const FString PickupHeader = TEXT("ScriptBlueprint") + Mount + PickupName + TEXT(".h");
				if (!TestTrue(TEXT("Editing the constraint writes just its new include and can be reparsed"),
					Rebuilt.Type == ActorType && Rebuilt.Parameters.Num() == 1 && Rebuilt.Parameters[0].Type == ActorType &&
					Rebuilt.ScriptClassPaths.Num() == 1 && Rebuilt.ScriptClassPaths.FindRef(TEXT("A") + PickupName) == Pickup->GetPathName() &&
					Edited.Contains(PickupHeader) && !Edited.Contains(Header) &&
					FClingScriptDocument::Parse(*Picker, Edited, Again, Issue) &&
					Again.WriteMethod(Again.Find(Rebuilt.Name), Rebuilt) == Edited)) return false;
			}
		}
		if (!Compile(*Picker, Source)) return false;
	}
	else if (!Picker->HasCompiledMethod() && !FClingScriptDocument::RestoreAccepted(*Picker, Issue))
	{
		AddError(Issue);
		return false;
	}
	if (!TestTrue(TEXT("Ordinary Blueprint calls a typed SBP input and return with a derived class and None"),
		ClingSubclassTest::CallFromBlueprint(*Picker, Base->GeneratedClass, Child->GeneratedClass))) return false;
	for (const FName Name : { FName(TEXT("Choose")), FName(TEXT("Pickup")) })
	{
		UClass* Expected = Name == TEXT("Choose") ? Base->GeneratedClass.Get() : Pickup->GeneratedClass.Get();
		auto* Method = Picker->GeneratedClass->FindFunctionByName(Name);
		auto* Input = Method ? FindFProperty<FClassProperty>(Method, TEXT("Candidate")) : nullptr;
		auto* Output = Method ? CastField<FClassProperty>(Method->GetReturnProperty()) : nullptr;
		if (!TestTrue(TEXT("Both sides retain the exact generated class"), Input && Input->MetaClass == Expected &&
			Output && Output->MetaClass == Expected && Output->HasAllPropertyFlags(CPF_Parm | CPF_ReturnParm))) return false;
	}
	const FName FieldName(TEXT("ItemClass"));
	if (!bReload)
	{
		const FString Before = Owner->MethodDocument;
		{
			auto Views = SNew(SClingScriptViews, Owner.Get());
			Views->SwitchTo(SClingScriptViews::EView::Members);
			Views->BeginAdd(SClingScriptViews::Variables);
			if (!Views->NewName) return false;
			Views->NewName->SetText(INVTEXT("ItemClass"));
			Views->FieldType->Type = TEXT("TSubclassOf<") + Type + TEXT(">");
			if (!TestTrue(TEXT("Unimported script choices are offered only with automatic includes"),
				Views->Catalog.ClassReferences(Views->Doc, true).Contains(Views->FieldType->Type) &&
				!Views->Catalog.ClassReferences(Views->Doc, false).Contains(Views->FieldType->Type))) return false;
			Views->bAutoInclude = false;
			Views->AddMember();
			if (!TestTrue(TEXT("Manual mode does not invent an import"), Views->bError && !Owner->bHasMethodDraft)) return false;
			Views->bAutoInclude = true;
			Views->AddMember();
			if (!TestTrue(TEXT("Adding a variable inserts its logical include before parsing"),
				Views->Selected == TEXT("ItemClass") && Owner->MethodDraft.Contains(Header) &&
				Views->Doc.Find(TEXT("ItemClass")) && Owner->NewVariables.IsEmpty() &&
				Views->Catalog.ClassReferences(Views->Doc, false).Contains(Views->FieldType->Type))) return false;
		}
		FClingScriptDocument::DiscardDraft(*Owner);
		const FString After = Before.Replace(TEXT("};"), *(TEXT(
			"UPROPERTY(EditDefaultsOnly, BlueprintReadWrite)\nTSubclassOf<") + Type + TEXT("> ItemClass;\n"
			"UPROPERTY(EditAnywhere) TSubclassOf<class AActor> ActorClass = nullptr;\n"
			"UPROPERTY(EditDefaultsOnly) TSubclassOf<class A") + PickupName + TEXT("> PickupClass;\n"
			"UPROPERTY(EditAnywhere) TArray<TSubclassOf<") + Type + TEXT(">> Choices;\n"
			"UPROPERTY(EditAnywhere) TMap<FName, TSubclassOf<class ") + Type + TEXT(">> Recipes;\n"
			"UFUNCTION(BlueprintCallable) int32 Evaluate(int32 Value) { return ActorClass.Get() && "
			"PickupClass.Get() == ActorClass.Get() && ItemClass.Get() && "
			"ItemClass.GetDefaultObject()->GetClass() == ItemClass.Get() ? Value + 1 : -1; }\n};")));
		FClingScriptCatalog Catalog;
		Catalog.Refresh(*Owner, true);
		const auto Edit = Catalog.Includes(Before, After);
		if (!TestTrue(TEXT("A template argument alone requests the logical SBP include"),
			Edit.Insert.Contains(Header) && Edit.Insert.Contains(Mount + PickupName + TEXT(".h")) &&
			!Edit.Insert.Contains(TEXT("EditorDocuments")))) return false;
		FClingScriptDocument Doc;
		FString Error;
		TestFalse(TEXT("An unimported loaded asset is never guessed by short name"),
			FClingScriptDocument::Parse(*Owner, After, Doc, Error));
		TestTrue(TEXT("Suggested fix identifies an SBP include"), Error.Contains(TEXT("ScriptBlueprint/")));
		const FString Source = Edit.Insert + After;
		if (!TestTrue(TEXT("Explicit native and script class references parse"),
			FClingScriptDocument::Parse(*Owner, Source, Doc, Error))) { AddError(Error); return false; }
		const auto* Item = Doc.Find(TEXT("ItemClass"));
		if (!TestTrue(TEXT("The draft class selector has the exact base class"), Item &&
			Item->FieldPin.PinCategory == UEdGraphSchema_K2::PC_Class &&
			Item->FieldPin.PinSubCategoryObject.Get() == Base->GeneratedClass.Get() && Item->FieldPin.bIsUObjectWrapper)) return false;
		if (!Compile(*Owner, Source)) return false;
	}
	auto Check = [&]()
	{
		auto* Class = Owner->GeneratedClass.Get();
		const auto* Item = FindFProperty<FClassProperty>(Class, FieldName);
		const auto* Actor = FindFProperty<FClassProperty>(Class, TEXT("ActorClass"));
		const auto* Specific = FindFProperty<FClassProperty>(Class, TEXT("PickupClass"));
		const auto* Choices = FindFProperty<FArrayProperty>(Class, TEXT("Choices"));
		const auto* Inner = Choices ? CastField<FClassProperty>(Choices->Inner) : nullptr;
		const auto* Recipes = FindFProperty<FMapProperty>(Class, TEXT("Recipes"));
		const auto* Value = Recipes ? CastField<FClassProperty>(Recipes->ValueProp) : nullptr;
		return TestTrue(TEXT("Class filters survive K2, including array elements"),
			Item && Item->MetaClass == Base->GeneratedClass && Item->HasAllPropertyFlags(CPF_Edit | CPF_DisableEditOnInstance | CPF_BlueprintVisible) &&
			Actor && Actor->MetaClass == AActor::StaticClass() && Specific && Specific->MetaClass == Pickup->GeneratedClass &&
			Specific->MetaClass->IsChildOf(Actor->MetaClass) && Inner && Inner->MetaClass == Base->GeneratedClass &&
			Value && Value->MetaClass == Base->GeneratedClass && Child->GeneratedClass->IsChildOf(Item->MetaClass) &&
			!AActor::StaticClass()->IsChildOf(Item->MetaClass));
	};
	if (!Check()) return false;
	if (!bReload)
	{
		auto& Properties = FModuleManager::LoadModuleChecked<FPropertyEditorModule>(TEXT("PropertyEditor"));
		auto Assign = [&](FName Field, UObject* Value)
		{
			auto Row = Properties.CreateSingleProperty(Owner->GeneratedClass->GetDefaultObject(), Field, FSinglePropertyParams());
			auto Handle = Row ? Row->GetPropertyHandle() : nullptr;
			return Handle && Handle->SetValue(Value) == FPropertyAccess::Success;
		};
		if (!TestTrue(TEXT("Property editor can assign a derived SBP as the default"),
			Assign(FieldName, Child->GeneratedClass.Get()))) return false;
		if (!TestTrue(TEXT("Native and script actor constraints can both select the same script class"),
			Assign(TEXT("ActorClass"), Pickup->GeneratedClass.Get()) &&
			Assign(TEXT("PickupClass"), Pickup->GeneratedClass.Get()))) return false;
	}
	auto Verify = [&](int32 Expected)
	{
		auto* Class = Owner->GeneratedClass.Get();
		auto* Property = FindFProperty<FClassProperty>(Class, FieldName);
		const auto* Actor = FindFProperty<FClassProperty>(Class, TEXT("ActorClass"));
		const auto* Specific = FindFProperty<FClassProperty>(Class, TEXT("PickupClass"));
		const auto* Defaults = Class->GetDefaultObject();
		if (!TestTrue(TEXT("Class Defaults keeps the derived selection"), Property &&
			Property->GetObjectPropertyValue_InContainer(Defaults) == Child->GeneratedClass &&
			Actor && Actor->GetObjectPropertyValue_InContainer(Defaults) == Pickup->GeneratedClass &&
			Specific && Specific->GetObjectPropertyValue_InContainer(Defaults) == Pickup->GeneratedClass)) return false;
		TStrongObjectPtr<UObject> Instance(NewObject<UObject>(GetTransientPackage(), Class));
		int32 Out = 0;
		return TestTrue(TEXT("A fresh instance reads the selected class via TSubclassOf::Get and GetDefaultObject"),
			Property->GetObjectPropertyValue_InContainer(Instance.Get()) == Child->GeneratedClass &&
			Owner->InvokeMethod(Instance.Get(), 40, Out) && Out == Expected);
	};
	if (bReload)
	{
		FString Error;
		if (!Owner->HasCompiledMethod() && !FClingScriptDocument::RestoreAccepted(*Owner, Error)) { AddError(Error); return false; }
	}
	if (!Verify(bReload ? 42 : 41)) return false;
	if (!bReload)
	{
		const auto Guid = Owner->NewVariables[0].VarGuid;
		if (!Compile(*Owner, Owner->MethodDocument.Replace(TEXT("Value + 1"), TEXT("Value + 2"))) ||
			!TestEqual(TEXT("Method edit preserves variable identity"), Owner->NewVariables[0].VarGuid, Guid) ||
			!Check() || !Verify(42)) return false;
		// A third asset imports the inventory, not the inventory's own includes.
		TStrongObjectPtr<UClingScriptBlueprint> Consumer(Open(TEXT("BP_Shop_") + Token.Left(10), UObject::StaticClass()));
		if (!Consumer) return false;
		const FString ConsumerSource = TEXT("#include \"ScriptBlueprint") + Mount + OwnerName + TEXT(".h\"\n") +
			Consumer->MethodDocument.Replace(TEXT("};"), *(TEXT("UFUNCTION(BlueprintCallable)\nint32 Evaluate(int32 Value) { ")
			TEXT("auto* Inventory = NewObject<U") + OwnerName + TEXT(">(); return Inventory->ItemClass.Get() ? Value + 2 : -1; }\n};")));
		if (!Compile(*Consumer, ConsumerSource)) return false;
		TStrongObjectPtr<UObject> Shop(NewObject<UObject>(GetTransientPackage(), Consumer->GeneratedClass));
		int32 Total = 0;
		if (!TestTrue(TEXT("A transitive class constraint is usable without a duplicate include"),
			Consumer->InvokeMethod(Shop.Get(), 40, Total) && Total == 42)) return false;
		// Import only a function provider. Its parameter types must be visible
		// even without an explicit import of BP_Item or BP_Pickup by the shop.
		Shop.Reset();
		const FString Call = TEXT("UFUNCTION(BlueprintCallable)\nint32 Evaluate(int32 Value) { auto* Picker = NewObject<U") +
			PickerName + TEXT(">(); ") + ItemType + TEXT(" Result; Picker->CopyChoice(") + Type + TEXT("::StaticClass(), Result); ") +
			TEXT("TMap<FName, decltype(Result)> Named; Named.Add(NAME_None, Result); TSet<decltype(Result)> Options; Options.Add(Result); ") +
			TEXT("return Picker->Named(Named).FindRef(NAME_None) == Result && Picker->Unique(Options).Contains(Result) && ") +
			TEXT("Picker->Choose(Result).Get() == ") + Type + TEXT("::StaticClass() && Picker->Choose().Get() == nullptr && ") +
			TEXT("Picker->First({Result}).Get() == Result.Get() && Picker->Pickup(A") + PickupName +
			TEXT("::StaticClass()).Get() == A") + PickupName + TEXT("::StaticClass() ? Value + 3 : -1; }\n};");
		const FString Only = TEXT("#include \"ScriptBlueprint") + Mount + PickerName + TEXT(".h\"\n") +
			FClingScriptDocument::EmptyClass(*Consumer).Replace(TEXT("};"), *Call);
		if (!Compile(*Consumer, Only)) return false;
		Shop.Reset(NewObject<UObject>(GetTransientPackage(), Consumer->GeneratedClass));
		if (!TestTrue(TEXT("Cross-script class value, default, const reference, out, array, set, map and actor calls"),
			Consumer->InvokeMethod(Shop.Get(), 40, Total) && Total == 43)) return false;
		if (bDisk)
		{
			FSavePackageArgs Args;
			Args.TopLevelFlags = RF_Public | RF_Standalone;
			for (auto* BP : {Base.Get(), Child.Get(), Pickup.Get(), Picker.Get(), Owner.Get()})
			{
				const FString File = FPackageName::LongPackageNameToFilename(BP->GetOutermost()->GetName(), FPackageName::GetAssetPackageExtension());
				if (!FPaths::IsSamePath(File, Folder / (BP->GetName() + FPackageName::GetAssetPackageExtension())) ||
					!UPackage::SavePackage(BP->GetOutermost(), BP, *File, Args)) return false;
			}
		}
	}
	UE_LOG(LogTemp, Display, TEXT("SBP-SUBCLASS reload=%d constraint=%s value=%s actor=%s function=pass result=42"),
		bReload, *Base->GeneratedClass->GetPathName(), *Child->GeneratedClass->GetPathName(), *Pickup->GeneratedClass->GetPathName());
	return true;
}
#endif
