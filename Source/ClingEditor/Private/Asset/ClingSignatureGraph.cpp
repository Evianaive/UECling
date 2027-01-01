#include "Asset/ClingSignatureGraph.h"

#include "Asset/ClingFunctionMetadata.h"
#include "Asset/ClingScriptDefaults.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "ClingScriptBlueprint.h"
#include "EdGraphSchema_K2.h"
#include "Engine/BlueprintGeneratedClass.h"
#include "K2Node_FunctionEntry.h"
#include "K2Node_FunctionResult.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "Kismet2/KismetEditorUtilities.h"
#include "SKismetInspector.h"
#include "SMyBlueprint.h"

namespace ClingSignatureGraph
{
using K2 = UEdGraphSchema_K2;
static FString Spelling(const FEdGraphPinType& Pin, bool bElement, FString& ScriptPath,
	TMap<FString, FString>* ScriptClassPaths)
{
	const FName Kind = Pin.PinCategory;
	const auto* Object = Pin.PinSubCategoryObject.Get();
	if (Kind == K2::PC_Int) return TEXT("int32");
	if (Kind == K2::PC_Int64) return TEXT("int64");
	if (Kind == K2::PC_Boolean) return TEXT("bool");
	if (Kind == K2::PC_Name) return TEXT("FName");
	if (Kind == K2::PC_String) return TEXT("FString");
	if (Kind == K2::PC_Text) return TEXT("FText");
	if (Kind == K2::PC_Real)
	{
		if (Pin.PinSubCategory == K2::PC_Float) return TEXT("float");
		if (Pin.PinSubCategory == K2::PC_Double) return TEXT("double");
		return {};
	}
	if (Kind == K2::PC_Byte && !Object) return TEXT("uint8");
	if (Kind == K2::PC_Byte || Kind == K2::PC_Enum)
	{
		if (const auto* Enum = Cast<UEnum>(Object)) return Enum->CppType;
	}
	if (Kind == K2::PC_Struct)
	{
		if (const auto* Struct = Cast<UScriptStruct>(Object); Struct && Struct->GetCppStructOps()) return Struct->GetStructCPPName();
	}
	if (const auto* Class = Cast<UClass>(Object))
	{
		if (!Class->HasAnyClassFlags(CLASS_Native))
		{
			const auto* Peer = Cast<UClingScriptBlueprint>(Class->ClassGeneratedBy);
			if (!Peer || !Peer->bNativeMethod || !Peer->ParentClass || !Peer->IsAsset() || Peer->GeneratedClass != Class) return {};
			const FString Type = FString(Peer->ParentClass->GetPrefixCPP()) + Peer->GetName();
			if (Kind == K2::PC_Class && ScriptClassPaths)
			{
				const FString Path = Peer->GetPathName();
				if (const auto* Other = ScriptClassPaths->Find(Type); Other && *Other != Path) return {};
				ScriptClassPaths->Add(Type, Path);
				return TEXT("TSubclassOf<") + Type + TEXT(">");
			}
			if (bElement || Kind != K2::PC_Object) return {};
			ScriptPath = Peer->GetPathName();
			return Type + TEXT("*");
		}
		const FString Native = FString(Class->GetPrefixCPP()) + Class->GetName();
		if (Kind == K2::PC_Object) return bElement ? TEXT("TObjectPtr<") + Native + TEXT(">") : Native + TEXT("*");
		if (Kind == K2::PC_Class) return TEXT("TSubclassOf<") + Native + TEXT(">");
		if (Kind == K2::PC_SoftObject) return TEXT("TSoftObjectPtr<") + Native + TEXT(">");
		if (Kind == K2::PC_SoftClass) return TEXT("TSoftClassPtr<") + Native + TEXT(">");
	}
	return {};
}

bool TypeFromPin(const FEdGraphPinType& Pin, FClingMethodParameter& Param, FString& Error,
	TMap<FString, FString>* ScriptClassPaths)
{
	const FString Key = Spelling(Pin, Pin.IsContainer(), Param.ScriptPath, ScriptClassPaths);
	FString Value;
	if (Pin.IsMap())
		Value = Spelling(FEdGraphPinType::GetPinTypeForTerminalType(Pin.PinValueType), true, Param.ScriptPath, ScriptClassPaths);
	if (Key.IsEmpty() || (Pin.IsMap() && Value.IsEmpty()) || Pin.bIsWeakPointer)
	{
		Error = TEXT("No C++ representation for pin ") + Param.Name + TEXT(". Choose a Blueprint type with a native declaration.");
		return false;
	}
	if (Pin.IsArray()) Param.Type = TEXT("TArray<") + Key + TEXT(">");
	else if (Pin.IsSet()) Param.Type = TEXT("TSet<") + Key + TEXT(">");
	else if (Pin.IsMap()) Param.Type = TEXT("TMap<") + Key + TEXT(", ") + Value + TEXT(">");
	else Param.Type = Key;
	if (!Param.ScriptPath.IsEmpty()) return true;
	// Reuse the compiler's type checks. Never turn an unrelated Blueprint
	// class with the same short name into a native class.
	FEdGraphPinType Check;
	if (!ClingScriptMethodEditor::MakeMethodPin(Param.Type, Check, Error, ScriptClassPaths)) return false;
	if (Check.PinSubCategoryObject != Pin.PinSubCategoryObject ||
		(Pin.IsMap() && Check.PinValueType.TerminalSubCategoryObject != Pin.PinValueType.TerminalSubCategoryObject))
	{
		Error = TEXT("Ambiguous native type for ") + Param.Name;
		return false;
	}
	return true;
}

static bool DefaultFromPin(const FString& Value, FClingMethodParameter& Param)
{
	if (Value.IsEmpty() || Param.IsMutable()) return true;
	const FString& Type = Param.Type;
	FClingScriptDefault Data;
	if (Type == TEXT("FName") || Type == TEXT("FString")) Data.String = Value;
	else if (Type == TEXT("FText"))
	{
		FText Text;
		if (!FTextStringHelper::ReadFromBuffer(*Value, Text) || !Text.IsCultureInvariant()) return false;
		Data.String = Text.ToString();
	}
	else if (Type == TEXT("FVector2D"))
	{
		FVector2D V;
		if (!V.InitFromString(Value)) return false;
		Data.Number[0] = V.X; Data.Number[1] = V.Y;
	}
	else if (Type == TEXT("FLinearColor"))
	{
		FLinearColor V;
		if (!V.InitFromString(Value)) return false;
		Data.Number[0] = V.R; Data.Number[1] = V.G; Data.Number[2] = V.B; Data.Number[3] = V.A;
	}
	else if (Type == TEXT("FColor"))
	{
		FColor V;
		if (!V.InitFromString(Value)) return false;
		Data.Number[0] = V.R; Data.Number[1] = V.G; Data.Number[2] = V.B; Data.Number[3] = V.A;
	}
	else if (Type == TEXT("FRotator") || Type == TEXT("FVector")) Param.Default = Type + TEXT("(") + Value + TEXT(")");
	else if (Type.StartsWith(TEXT("E"))) Param.Default = Type + TEXT("::") + Value;
	else if ((Type.EndsWith(TEXT("*")) || Type.StartsWith(TEXT("TSubclassOf<"))) && Value == TEXT("None")) Param.Default = TEXT("nullptr");
	else if (Type == TEXT("bool")) Param.Default = Value == TEXT("1") ? TEXT("true") :
		Value == TEXT("0") ? TEXT("false") : Value.ToLower();
	else Param.Default = Value;
	if (Param.Default.IsEmpty()) Param.Default = Data.Literal(Type);
	return ClingScriptMethodEditor::SetMethodDefault(Param);
}
}

UK2Node_FunctionEntry* FClingSignatureGraph::Entry() const
{
	TArray<UK2Node_FunctionEntry*> Nodes;
	if (Graph.IsValid()) Graph->GetNodesOfClass(Nodes);
	return Nodes.Num() == 1 ? Nodes[0] : nullptr;
}

UK2Node_FunctionResult* FClingSignatureGraph::Result() const
{
	TArray<UK2Node_FunctionResult*> Nodes;
	if (Graph.IsValid()) Graph->GetNodesOfClass(Nodes);
	return Nodes.Num() == 1 ? Nodes[0] : nullptr;
}

void FClingSignatureGraph::Refresh() const
{
	if (Inspector && Graph.IsValid())
	{
		SKismetInspector::FShowDetailsOptions Options;
		Options.bForceRefresh = true;
		Options.bHideFilterArea = true;
		Inspector->ShowDetailsForSingleObject(Graph.Get(), Options);
	}
}

bool FClingSignatureGraph::Initialize(const FClingMethodSignature& Signature, FString& Error)
{
	Original = Signature;
	InitialPins.Reset();
	PinMetadata.Reset();
	const FName ScratchName = MakeUniqueObjectName(GetTransientPackage(), UBlueprint::StaticClass(), TEXT("ClingSignatureDraft"));
	Scratch.Reset(FKismetEditorUtilities::CreateBlueprint(UObject::StaticClass(), GetTransientPackage(), ScratchName,
		BPTYPE_Normal, UBlueprint::StaticClass(), UBlueprintGeneratedClass::StaticClass(), TEXT("ClingSignatureEditor")));
	if (!Scratch.IsValid()) return false;
	// CreateBlueprint uses RF_Standalone even in /Engine/Transient. Keep the
	// editor alive through Scratch, not a permanent asset root per edit.
	Scratch->ClearFlags(RF_Standalone | RF_Public);
	Scratch->SetFlags(RF_Transient);
	// A new, possibly incomplete signature must never cause K2 to compile a
	// partial frame. The actual asset is checked and compiled after Apply.
	Scratch->bSuppressStructurallyModified = true;
	Graph = FBlueprintEditorUtils::CreateNewGraph(Scratch.Get(), TEXT("ScriptMethod"), UEdGraph::StaticClass(), UEdGraphSchema_K2::StaticClass());
	if (!Graph.IsValid()) return false;
	Scratch->FunctionGraphs.Add(Graph.Get());
	FBlueprintEditorUtils::CreateFunctionGraph<UClass>(Scratch.Get(), Graph.Get(), true, nullptr);
	auto* Start = Entry();
	if (!Start) return false;
	ClingFunctionMetadata::Apply(*Start, Original);
	for (const auto& P : Original.Parameters)
		if (!AddPin(P, Error)) return false;
	if (Original.HasReturn() && !SetReturn(Original.Type, Error)) return false;
	Context = SNew(SMyBlueprint, TWeakPtr<FBlueprintEditor>(), Scratch.Get());
	Context->SetFocusedGraph(Graph.Get());
	Inspector = SNew(SKismetInspector).MyBlueprintWidget(Context).SetNotifyHook(false)
		.ShowLocalVariables(false).ViewIdentifier(TEXT("ClingScriptFunctionDetails"));
	Context->SetInspector(Inspector);
	Refresh();
	return true;
}

bool FClingSignatureGraph::AddPin(FClingMethodParameter Param, FString& Error)
{
	auto* Start = Entry();
	if (!Start) return false;
	FEdGraphPinType Type;
	if (!ClingScriptMethodEditor::MakeParameterPin(Param, Type, Error, &Original.ScriptClassPaths)) return false;
	if (!Param.Default.IsEmpty() && !ClingScriptMethodEditor::SetMethodDefault(Param)) return false;
	UK2Node_EditablePinBase* Node = Start;
	if (Param.IsOutput()) Node = FBlueprintEditorUtils::FindOrCreateFunctionResultNode(Start);
	if (!Node) return false;
	auto* Port = Node->CreateUserDefinedPin(FName(*Param.Name), Type, Param.IsOutput() ? EGPD_Input : EGPD_Output, false);
	if (!Port) return false;
	auto& Info = Node->UserDefinedPins.Last();
	Info->PinDefaultValue = Param.PinDefault;
	if (!Param.Default.IsEmpty()) GetDefault<UEdGraphSchema_K2>()->SetPinAutogeneratedDefaultValue(Port, Param.PinDefault);
	for (const auto& Item : Param.Metadata)
		MetadataFor(Info).Add(MakeShared<FClingFunctionMeta>(Item));
	InitialPins.Add(Info, MoveTemp(Param));
	return true;
}

bool FClingSignatureGraph::SetPrecision(const TSharedPtr<FUserPinInfo>& Info, bool bMapValue, FName Precision)
{
	using namespace ClingSignatureGraph;
	if (!Info || (Precision != K2::PC_Float && Precision != K2::PC_Double)) return false;
	UK2Node_EditablePinBase* Owner = Entry();
	if (!Owner || !Owner->UserDefinedPins.Contains(Info)) Owner = Result();
	if (!Owner || !Owner->UserDefinedPins.Contains(Info)) return false;
	auto& Pin = Info->PinType;
	if (bMapValue)
	{
		if (!Pin.IsMap() || Pin.PinValueType.TerminalCategory != K2::PC_Real) return false;
		Pin.PinValueType.TerminalSubCategory = Precision;
	}
	else
	{
		if (Pin.PinCategory != K2::PC_Real) return false;
		Pin.PinSubCategory = Precision;
	}
	// Only the transient graph is touched. Keep the existing default so the
	// normal conversion/range checks can reject a narrowing on Apply.
	if (auto* Port = Owner->FindPin(Info->PinName)) Port->PinType = Pin;
	Refresh();
	return true;
}

bool FClingSignatureGraph::SetReturn(const FString& Type, FString& Error)
{
	if (auto* End = Result(); End && End->UserDefinedPinExists(UEdGraphSchema_K2::PN_ReturnValue))
		End->RemoveUserDefinedPinByName(UEdGraphSchema_K2::PN_ReturnValue);
	return Type == TEXT("void") || AddPin({ Type, UEdGraphSchema_K2::PN_ReturnValue.ToString(), EClingParameterMode::Output }, Error);
}

bool FClingSignatureGraph::Read(FClingMethodSignature& Signature, FString& Error) const
{
	using namespace ClingSignatureGraph;
	auto* Start = Entry();
	if (!Start)
	{
		Error = TEXT("The signature graph is unavailable. Cancel and reopen the declaration.");
		return false;
	}
	Signature = Original;
	Signature.Parameters.Reset();
	Signature.ScriptClassPaths.Reset();
	Signature.Type = TEXT("void");
	if (!ClingFunctionMetadata::Read(*Start, Signature, Error)) return false;
	TArray<FClingMethodParameter> Inputs, Outputs;
	auto Convert = [&](const UK2Node_EditablePinBase& Node, bool bOutput)
	{
		for (const auto& Info : Node.UserDefinedPins)
		{
			if (!Info)
			{
				Error = TEXT("Missing pin information.");
				return false;
			}
			const auto& Pin = Info->PinType;
			FClingMethodParameter P;
			P.Name = Info->PinName.ToString();
			if (!TypeFromPin(Pin, P, Error, &Signature.ScriptClassPaths)) return false;
			if (bOutput && Info->PinName == K2::PN_ReturnValue)
			{
				if (!P.ScriptPath.IsEmpty())
				{
					Error = TEXT("A Script Blueprint view can only be borrowed as an input.");
					return false;
				}
				Signature.Type = P.Type;
				continue;
			}
			if (bOutput) P.Mode = EClingParameterMode::Output;
			else if (Pin.bIsReference) P.Mode = Pin.bIsConst ? EClingParameterMode::ConstReference : EClingParameterMode::InOut;
			// Keep e.g. 1.5f and TEXT("") verbatim if Kismet has not changed
			// them. K2 represents a by-value container as a const reference.
			const auto* Old = InitialPins.Find(Info);
			if (const auto* Items = PinMetadata.Find(Info))
				for (const auto& Item : *Items) P.Metadata.Add(*Item);
			if (Old && !bOutput && Pin.IsContainer() && Pin.bIsConst && Old->Mode == EClingParameterMode::Value &&
				(Old->Type.StartsWith(TEXT("TArray<")) || Old->Type.StartsWith(TEXT("TSet<")) ||
				 Old->Type.StartsWith(TEXT("TMap<")))) P.Mode = Old->Mode;
			if (Old && P.Type == Old->Type && !P.IsMutable() &&
				Info->PinDefaultValue.Equals(Old->PinDefault, ESearchCase::CaseSensitive))
			{
				P.Default = Old->Default;
				P.PinDefault = Old->PinDefault;
			}
			else if (!DefaultFromPin(Info->PinDefaultValue, P))
			{
				Error = TEXT("Cannot convert the Blueprint default for ") + P.Name + TEXT(" to a C++ literal. Edit this value in C++ Source.");
				return false;
			}
			(bOutput ? Outputs : Inputs).Add(MoveTemp(P));
		}
		return true;
	};
	if (!Convert(*Start, false)) return false;
	if (auto* End = Result(); End && !Convert(*End, true)) return false;
	// K2 has two independent lists. Preserve the C++ interleaving, including
	// output parameters in between inputs, until the user changes those lists.
	int32 In = 0, Out = 0;
	for (const auto& Old : Original.Parameters)
	{
		if (Old.IsOutput())
		{
			if (Out < Outputs.Num()) Signature.Parameters.Add(Outputs[Out++]);
		}
		else if (In < Inputs.Num()) Signature.Parameters.Add(Inputs[In++]);
	}
	while (In < Inputs.Num()) Signature.Parameters.Add(Inputs[In++]);
	// Removing an input can move a defaulted argument ahead of an existing
	// output. Slide only those outputs back before the defaulted tail.
	int32 FirstDefault = Signature.Parameters.IndexOfByPredicate([](const auto& P){ return !P.Default.IsEmpty(); });
	if (FirstDefault == INDEX_NONE) FirstDefault = Signature.Parameters.Num();
	for (int32 I = FirstDefault + 1; I < Signature.Parameters.Num(); ++I)
	{
		if (!Signature.Parameters[I].IsOutput()) continue;
		auto Moved = MoveTemp(Signature.Parameters[I]);
		Signature.Parameters.RemoveAt(I);
		Signature.Parameters.Insert(MoveTemp(Moved), FirstDefault++);
	}
	while (Out < Outputs.Num()) Signature.Parameters.Insert(Outputs[Out++], FirstDefault++);
	return true;
}
