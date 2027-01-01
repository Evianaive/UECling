#include "Asset/ClingScriptDelegate.h"

#include "Asset/ClingMethodDeclarationReader.h"
#include "Asset/ClingScriptMethodEditor.h"
#include "ClingScriptBlueprint.h"
#include "EdGraph/EdGraph.h"
#include "EdGraphSchema_K2.h"
#include "K2Node_FunctionEntry.h"
#include "Kismet2/BlueprintEditorUtils.h"
#include "UObject/UnrealType.h"

const FClingScriptDelegate* FClingScriptDocument::FindDelegate(const FString& Type) const
{
	return Delegates.FindByPredicate([&](const auto& D) { return D.Type.Equals(Type, ESearchCase::CaseSensitive); });
}

namespace ClingScriptDelegate
{
	static const FString Prefix = TEXT("DECLARE_DYNAMIC_MULTICAST_DELEGATE");
	static const TCHAR* const Suffixes[] = {
		TEXT(""), TEXT("_OneParam"), TEXT("_TwoParams"), TEXT("_ThreeParams"), TEXT("_FourParams"),
		TEXT("_FiveParams"), TEXT("_SixParams"), TEXT("_SevenParams"), TEXT("_EightParams"), TEXT("_NineParams")
	};
}

FString FClingScriptDelegate::Macro(const FString& Type, TConstArrayView<FInput> Inputs)
{
	using namespace ClingScriptDelegate;
	if (Inputs.Num() >= UE_ARRAY_COUNT(Suffixes)) return {};
	FString Text = Prefix + Suffixes[Inputs.Num()] + TEXT("(") + Type;
	for (const auto& Input : Inputs)
		Text += TEXT(", ") + (Input.bConstReference ? TEXT("const ") + Input.Type + TEXT("&") : Input.Type) + TEXT(", ") + Input.Name;
	return Text + TEXT(")");
}

bool FClingScriptDelegate::ReadDeclarations(FClingMethodDeclarationReader& Reader, FClingScriptDocument& Doc)
{
	using namespace ClingScriptDelegate;
	// Reconstruct only from checked tokens so comments and formatting never change a published ABI.
	for (;;)
	{
		Reader.Skip();
		const int32 Start = Reader.At;
		const FString Macro = Reader.Identifier();
		if (!Macro.StartsWith(Prefix, ESearchCase::CaseSensitive))
		{
			if (Macro.StartsWith(TEXT("DECLARE_")) && Macro.Contains(TEXT("DELEGATE")))
				return Reader.Fail(TEXT("Script Blueprint dispatchers require DECLARE_DYNAMIC_MULTICAST_DELEGATE. Found ") + Macro);
			Reader.At = Start;
			return true;
		}
		int32 Count = 0;
		while (Count < UE_ARRAY_COUNT(Suffixes) && !Macro.Equals(Prefix + Suffixes[Count], ESearchCase::CaseSensitive)) ++Count;
		if (Count == UE_ARRAY_COUNT(Suffixes)) return Reader.Fail(TEXT("Unknown dynamic multicast declaration: ") + Macro);
		if (!Reader.Expect(TEXT("("))) return false;
		FClingScriptDelegate D;
		D.Type = Reader.Identifier();
		if (!D.Type.StartsWith(TEXT("F"), ESearchCase::CaseSensitive) || D.Type.Len() < 2 ||
			!ClingScriptMethodEditor::IsMemberName(D.Type) || Doc.FindDelegate(D.Type))
			return Reader.Fail(TEXT("Use a unique F-prefixed dynamic multicast delegate type: ") + D.Type);
		D.Begin = Start;
		D.FirstLine = Reader.Line(Start);
		for (int32 Index = 0; Index < Count; ++Index)
		{
			if (!Reader.Expect(TEXT(","))) return false;
			FClingMethodParameter Param;
			const bool bConst = Reader.Accept(TEXT("const"));
			if (!Reader.ReadType(Param.Type, false, &Param)) return false;
			const bool bReference = Reader.Accept(TEXT("&"));
			if (!Param.ScriptPath.IsEmpty() || Param.Type.Contains(TEXT(",")) || bConst != bReference ||
				(bConst && Param.Type.EndsWith(TEXT("*"))))
				return Reader.Fail(TEXT("Use a Blueprint input by value or const T& in a dispatcher. Mutable outputs and script views are not supported."));
			if (bReference) Param.Mode = EClingParameterMode::ConstReference;
			if (!Reader.Expect(TEXT(","))) return false;
			Param.Name = Reader.Identifier();
			if (!ClingScriptMethodEditor::IsParameterName(Param.Name) || D.Inputs.ContainsByPredicate(
				[&](const auto& Input) { return Input.Name.Equals(Param.Name, ESearchCase::IgnoreCase); }))
				return Reader.Fail(TEXT("Expected a unique dispatcher input name: ") + Param.Name);
			FEdGraphPinType Pin;
			FString Reason;
			if (!ClingScriptMethodEditor::MakeParameterPin(Param, Pin, Reason)) return Reader.Fail(Reason);
			D.Inputs.Add({Param.Name, Param.Type, MoveTemp(Pin), bReference});
		}
		if (!Reader.Expect(TEXT(")"))) return false;
		D.End = Reader.At;
		D.LastLine = Reader.Line(D.End);
		if (!Reader.Accept(TEXT(";"))) Reader.At = D.End;
		Doc.DelegateInsertAt = Reader.Skip();
		D.Signature = FClingScriptDelegate::Macro(D.Type, D.Inputs);
		D.Declaration = D.Signature + TEXT(";\n");
		Doc.Delegates.Add(MoveTemp(D));
	}
}

namespace ClingScriptDelegate
{
// Reuse loaded, non-sparse native signatures. No speculative header scans or
// module loads. The Worker must see a real matching delegate in the includes.
static bool FromNative(const UDelegateFunction& Function, FClingScriptDelegate& D)
{
	FString Args;
	D.Signature = Function.GetPathName();
	for (TFieldIterator<FProperty> It(&Function); It && It->HasAnyPropertyFlags(CPF_Parm); ++It)
	{
		FEdGraphPinType Pin;
		if (It->HasAnyPropertyFlags(CPF_ReturnParm) ||
			(It->HasAnyPropertyFlags(CPF_OutParm) && !It->HasAnyPropertyFlags(CPF_ConstParm)) ||
			!ClingScriptMethodEditor::IsParameterName(It->GetName()) ||
			!GetDefault<UEdGraphSchema_K2>()->ConvertPropertyToPinType(*It, Pin)) return false;
		FString Extended;
		FString Arg = It->GetCPPType(&Extended, CPPF_ArgumentOrReturnValue);
		Arg += Extended;
		D.Inputs.Add({It->GetName(), Arg, MoveTemp(Pin), It->HasAnyPropertyFlags(CPF_ReferenceParm)});
		if (It->HasAnyPropertyFlags(CPF_ReferenceParm)) Arg = TEXT("const ") + Arg + TEXT("&");
		if (!Args.IsEmpty()) Args += TEXT(", ");
		Args += Arg;
		D.Signature += TEXT("|") + Arg + TEXT(" ") + It->GetName();
	}
	D.Declaration = TEXT("static_assert(__is_base_of(TDynamicMulticastDelegate<void(") + Args + TEXT(")>, ") +
		D.Type + TEXT("), \"Native dispatcher signature mismatch\");\n");
	return true;
}
}

bool FClingScriptDelegate::ReadField(FClingMethodDeclarationReader& Reader, FClingScriptDocument& Doc,
	const FString& Type, FClingPropertySpecifiers& Property, FEdGraphPinType& Pin)
{
	const auto* D = Doc.FindDelegate(Type);
	if (!D && (Property.Flags & FClingPropertySpecifiers::DelegateFlags))
	{
		const auto* Native = ClingScriptMethodEditor::FindNativeMulticast(Type);
		if (!Native) return Reader.Fail(TEXT("BlueprintAssignable, BlueprintCallable and BlueprintAuthorityOnly require a dynamic multicast delegate. ")
			TEXT("Declare ") + Type + TEXT(" with DECLARE_DYNAMIC_MULTICAST_DELEGATE before UCLASS or include a loaded native delegate."));
		FClingScriptDelegate Resolved;
		Resolved.Type = Type;
		if (!ClingScriptDelegate::FromNative(*Native, Resolved))
			return Reader.Fail(TEXT("Unsupported native dispatcher signature: ") + Type);
		D = &Doc.Delegates.Add_GetRef(MoveTemp(Resolved));
	}
	if (!D)
	{
		FString Reason;
		return ClingScriptMethodEditor::MakeFieldPin(Type, Pin, Reason, &Reader.VisibleClasses) || Reader.Fail(Reason);
	}
	Pin.PinCategory = UEdGraphSchema_K2::PC_MCDelegate;
	Property.Metadata.Add(FClingCppClass::DelegateTypeKey, Type);
	Property.Metadata.Add(SignatureKey, D->Signature);
	return true;
}

bool FClingScriptDelegate::AddGraph(UClingScriptBlueprint& Asset, FName Name, TArray<UEdGraph*>& Added, FString& Error) const
{
	// Match FBlueprintEditor::OnAddNewDelegate. K2 generates the skeleton
	// and final __DelegateSignature alongside the inline multicast property.
	using K2 = UEdGraphSchema_K2;
	auto* Graph = FBlueprintEditorUtils::CreateNewGraph(&Asset, Name, UEdGraph::StaticClass(), K2::StaticClass());
	if (!Graph)
	{
		Error = TEXT("Cannot create dispatcher graph ") + Name.ToString();
		return false;
	}
	Added.Add(Graph);
	Graph->bEditable = false;
	const auto* Schema = GetDefault<K2>();
	Schema->CreateDefaultNodesForGraph(*Graph);
	Schema->CreateFunctionGraphTerminators(*Graph, static_cast<UClass*>(nullptr));
	Schema->AddExtraFunctionFlags(Graph, FUNC_BlueprintCallable | FUNC_BlueprintEvent | FUNC_Public);
	Schema->MarkFunctionEntryAsEditable(Graph, true);
	TArray<UK2Node_FunctionEntry*> Entries;
	Graph->GetNodesOfClass(Entries);
	if (Entries.Num() != 1)
	{
		Error = TEXT("Missing dispatcher entry for ") + Name.ToString();
		return false;
	}
	for (const auto& Input : Inputs)
	{
		const FName InputName(*Input.Name);
		const auto* Pin = Entries[0]->CreateUserDefinedPin(InputName, Input.Pin, EGPD_Output, false);
		if (!Pin || Pin->PinName != InputName)
		{
			Error = TEXT("Cannot create dispatcher input ") + Name.ToString() + TEXT(".") + Input.Name;
			return false;
		}
	}
	Asset.DelegateSignatureGraphs.Add(Graph);
	return true;
}

bool FClingScriptDelegate::Validate(const UClingScriptBlueprint& Asset, FName Name,
	const FClingMethodBinding& Binding, FString& Error) const
{
	// A stale delegate can have the right field size and the wrong call frame.
	// Compare each K2 parameter against the current Worker's C++ layout.
	const auto* Field = FindFProperty<FMulticastInlineDelegateProperty>(Asset.GeneratedClass, Name);
	const UFunction* Function = Field ? Field->SignatureFunction.Get() : nullptr;
	if (!Function || !Function->HasAnyFunctionFlags(FUNC_Delegate) || Function->NumParms != Inputs.Num() ||
		!Field->GetMetaData(SignatureKey).Equals(Signature, ESearchCase::CaseSensitive))
	{
		Error = TEXT("Blueprint signature does not match dispatcher ") + Name.ToString() + TEXT(" (") + Type + TEXT(").");
		return false;
	}
	TFieldIterator<FProperty> It(Function);
	uint64 Offset = 0;
	for (const auto& Input : Inputs)
	{
		const FIntPoint Shape = Binding.Layouts.FindRef(Input.Type);
		FEdGraphPinType Actual;
		// FitsBlueprintFrame has already checked positive, power-of-two alignment.
		Offset = Align(Offset, uint64(Shape.Y));
		if (!It || It->GetFName() != FName(*Input.Name) || !It->HasAnyPropertyFlags(CPF_Parm) ||
			It->HasAnyPropertyFlags(CPF_ReturnParm) || It->ArrayDim != 1 ||
			It->GetOffset_ForInternal() != int32(Offset) || It->GetSize() != Shape.X || It->GetMinAlignment() != Shape.Y ||
			!GetDefault<UEdGraphSchema_K2>()->ConvertPropertyToPinType(*It, Actual))
		{
			Error = TEXT("Incompatible dispatcher parameter layout for ") + Name.ToString() + TEXT(".") + Input.Name;
			return false;
		}
		// K2 can add const/reference qualifiers to read-only inputs.
		Actual.bIsConst = Input.Pin.bIsConst;
		Actual.bIsReference = Input.Pin.bIsReference;
		if (Actual != Input.Pin)
		{
			Error = TEXT("Incompatible dispatcher pin type for ") + Name.ToString() + TEXT(".") + Input.Name;
			return false;
		}
		Offset += Shape.X;
		++It;
	}
	return true;
}
