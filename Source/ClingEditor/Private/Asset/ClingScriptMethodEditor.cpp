#include "Asset/ClingScriptMethodEditor.h"
#include "ClingScriptBlueprint.h"
#include "Asset/ClingScriptDocument.h"
#include "ClingBlueprintFunctionLibrary.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_CallFunction.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/Kismet2NameValidators.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "ScopedTransaction.h"

namespace ClingScriptMethodEditor
{
using K2 = UEdGraphSchema_K2;

bool MakePin(const FString& Type, FEdGraphPinType& Pin)
{
	if (Type == TEXT("int32")) Pin.PinCategory = K2::PC_Int;
	else if (Type == TEXT("bool")) Pin.PinCategory = K2::PC_Boolean;
	else if (Type == TEXT("FName")) Pin.PinCategory = K2::PC_Name;
	else if (Type == TEXT("FString")) Pin.PinCategory = K2::PC_String;
	else if (Type == TEXT("float") || Type == TEXT("double"))
	{
		Pin.PinCategory = K2::PC_Real;
		Pin.PinSubCategory = Type == TEXT("float") ? K2::PC_Float : K2::PC_Double;
	}
	else
	{
		UScriptStruct* Struct = nullptr;
		if (Type == TEXT("FVector")) Struct = TBaseStructure<FVector>::Get();
		if (Type == TEXT("FRotator")) Struct = TBaseStructure<FRotator>::Get();
		if (Type == TEXT("FLinearColor")) Struct = TBaseStructure<FLinearColor>::Get();
		if (!Struct || !K2::IsAllowableBlueprintVariableType(Struct)) return false;
		Pin.PinCategory = K2::PC_Struct;
		Pin.PinSubCategoryObject = Struct;
	}
	return true;
}

TArray<FString> Types()
{
	TArray<FString> Names;
	for (const TCHAR* Type : { TEXT("int32"), TEXT("float"), TEXT("double"), TEXT("bool"), TEXT("FName"),
		TEXT("FString"), TEXT("FVector"), TEXT("FRotator"), TEXT("FLinearColor") })
	{
		FEdGraphPinType Pin;
		if (MakePin(Type, Pin)) Names.Add(Type);
	}
	return Names;
}

bool IsMemberName(const FString& Name)
{
	bool bIdentifier = !Name.IsEmpty() && FChar::IsAlpha(Name[0]) && !Name.Contains(TEXT("__"));
	for (TCHAR C : Name)
	{
		if (C > 127 || (!FChar::IsAlnum(C) && C != '_')) bIdentifier = false;
	}
	const FString Keywords = TEXT(" alignas alignof and and_eq asm auto bitand bitor bool break case catch char char8_t char16_t char32_t class compl concept const consteval constexpr constinit const_cast continue co_await co_return co_yield decltype default delete do double dynamic_cast else enum explicit export extern false float for friend goto if inline int long mutable namespace new noexcept not not_eq nullptr operator or or_eq private protected public register reinterpret_cast requires return short signed sizeof static static_assert static_cast struct switch template this thread_local throw true try typedef typeid typename union unsigned using virtual void volatile wchar_t while xor xor_eq ");
	return bIdentifier && Name.Len() < FKismetNameValidator::GetMaximumNameLength() &&
		!Keywords.Contains(TEXT(" ") + Name + TEXT(" "), ESearchCase::CaseSensitive) &&
		!Name.Equals(TEXT("Value"), ESearchCase::IgnoreCase) && !Name.Equals(TEXT("Self"), ESearchCase::IgnoreCase) &&
		!Name.Equals(TEXT("None"), ESearchCase::IgnoreCase) && !Name.Equals(TEXT("FClingMethodView"), ESearchCase::IgnoreCase) &&
		!Types().Contains(Name);
}

bool AddField(UClingScriptBlueprint& Asset, const FString& Name, const FString& Type, FString& Error)
{
	FEdGraphPinType Pin;
	if (!Asset.bNativeMethod || !MakePin(Type, Pin))
	{
		Error = TEXT("Select a supported Blueprint property type.");
		return false;
	}
	if (!IsMemberName(Name) || Name.Equals(TEXT("Evaluate"), ESearchCase::IgnoreCase) ||
		FKismetNameValidator(&Asset).IsValid(Name) != EValidatorResult::Ok)
	{
		Error = TEXT("Use a new C++ field name. Self, Value and Evaluate are reserved.");
		return false;
	}
	FScopedTransaction Edit(INVTEXT("Add Script Blueprint property"));
	if (!FBlueprintEditorUtils::AddMemberVariable(&Asset, FName(*Name), Pin))
	{
		Edit.Cancel();
		Error = TEXT("Could not add this Blueprint variable.");
		return false;
	}
	// The trimmed editor has no Blueprint Defaults tab. Make instance values
	// available in the normal Actor Details panel as well as to other graphs.
	FBlueprintEditorUtils::SetBlueprintOnlyEditableFlag(&Asset, FName(*Name), false);
	return true;
}

// Persist a normal K2 function graph. Its only call goes through UHT's real
// native thunk. No function pointer is stored in a graph pin or bytecode.
static bool CreateForwarder(UClingScriptBlueprint& Asset, FName Name)
{
	const bool bEvaluate = Name == TEXT("Evaluate");
	if (!FBlueprintEditorUtils::IsGraphNameUnique(&Asset, Name) ||
		(Asset.ParentClass && Asset.ParentClass->FindFunctionByName(Name))) return false;
	UFunction* Bridge = UClingBlueprintFunctionLibrary::StaticClass()->FindFunctionByName(
		bEvaluate ? GET_FUNCTION_NAME_CHECKED(UClingBlueprintFunctionLibrary, InvokeClingMethod)
		          : GET_FUNCTION_NAME_CHECKED(UClingBlueprintFunctionLibrary, InvokeClingNamedMethod));
	if (!Bridge) return false;
	Asset.Modify();
	UEdGraph* Graph = FBlueprintEditorUtils::CreateNewGraph(&Asset, Name, UEdGraph::StaticClass(), K2::StaticClass());
	FBlueprintEditorUtils::CreateFunctionGraph<UClass>(&Asset, Graph, true, nullptr);
	TArray<UK2Node_FunctionEntry*> Entries;
	Graph->GetNodesOfClass(Entries);
	if (Entries.Num() != 1) return false;
	UK2Node_FunctionEntry* Entry = Entries[0];
	UK2Node_FunctionResult* Result = FBlueprintEditorUtils::FindOrCreateFunctionResultNode(Entry);
	if (!Result) return false;
	FEdGraphPinType Int;
	Int.PinCategory = K2::PC_Int;
	UEdGraphPin* Input = Entry->CreateUserDefinedPin(TEXT("Value"), Int, EGPD_Output);
	UEdGraphPin* Output = Result->CreateUserDefinedPin(K2::PN_ReturnValue, Int, EGPD_Input);
	FGraphNodeCreator<UK2Node_CallFunction> Creator(*Graph);
	UK2Node_CallFunction* Call = Creator.CreateNode();
	Call->SetFromFunction(Bridge);
	Call->NodePosX = Entry->NodePosX + 300;
	Result->NodePosX = Call->NodePosX + 400;
	Creator.Finalize();
	UEdGraphPin* Start = Entry->FindPin(K2::PN_Then);
	UEdGraphPin* Finish = Result->FindPin(K2::PN_Execute);
	UEdGraphPin* Exec = Call->FindPin(K2::PN_Execute);
	UEdGraphPin* Then = Call->FindPin(K2::PN_Then);
	UEdGraphPin* Arg = Call->FindPin(TEXT("Value"));
	UEdGraphPin* Ret = Call->GetReturnValuePin();
	if (!Input || !Output || !Start || !Finish || !Exec || !Then || !Arg || !Ret) return false;
	if (!bEvaluate)
	{
		UEdGraphPin* MethodName = Call->FindPin(TEXT("MethodName"));
		if (!MethodName) return false;
		GetDefault<K2>()->TrySetDefaultValue(*MethodName, Name.ToString());
		if (FName(*MethodName->DefaultValue) != Name) return false;
	}
	Start->BreakLinkTo(Finish);
	Start->MakeLinkTo(Exec);
	Then->MakeLinkTo(Finish);
	Input->MakeLinkTo(Arg);
	Ret->MakeLinkTo(Output);
	Asset.FunctionGraphs.Add(Graph);
	FBlueprintEditorUtils::MarkBlueprintAsStructurallyModified(&Asset);
	return true;
}

bool EnsureGraphs(UClingScriptBlueprint& Asset, const TArray<FName>& Names, FString& Error)
{
	for (FName Name : Names)
	{
		const bool bInstalled = Asset.FunctionGraphs.ContainsByPredicate([Name](const UEdGraph* G)
		{
			return G && G->GetFName() == Name;
		});
		if (!Asset.bNativeMethod || (!bInstalled && !CreateForwarder(Asset, Name)))
		{
			Error = TEXT("Could not create the Blueprint function graph for ") + Name.ToString();
			return false;
		}
	}
	if (Asset.Status != BS_UpToDate && Asset.Status != BS_UpToDateWithWarnings)
		FKismetEditorUtilities::CompileBlueprint(&Asset);
	for (FName Name : Names)
	{
		UFunction* Method = Asset.GeneratedClass ? Asset.GeneratedClass->FindFunctionByName(Name) : nullptr;
		if (Asset.Status == BS_Error || !Method || !Method->HasAnyFunctionFlags(FUNC_BlueprintCallable))
		{
			Error = TEXT("Blueprint compilation failed for ") + Name.ToString() + TEXT(". See the compiler log.");
			return false;
		}
	}
	return true;
}

bool Build(UClingScriptBlueprint& Asset, FString& Error)
{
	if (Asset.bHasMethodDraft || !Asset.MethodDocument.IsEmpty())
		return FClingScriptDocument::Compile(Asset, Error);
	return EnsureGraphs(Asset, {FName(TEXT("Evaluate"))}, Error) && Asset.CompileMethod(Error);
}
}
