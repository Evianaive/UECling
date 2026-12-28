#include "ClingMethodSignature.h"

#if WITH_EDITOR
namespace
{
FString QuoteClingMetadata(const FString& Text)
{
	return TEXT("\"") + Text.Replace(TEXT("\\"), TEXT("\\\\")).Replace(TEXT("\""), TEXT("\\\""))
		.Replace(TEXT("\n"), TEXT("\\n")).Replace(TEXT("\r"), TEXT("\\r")).Replace(TEXT("\t"), TEXT("\\t")) + TEXT("\"");
}

TArray<FString> ClingMetadataEntries(const TArray<FClingFunctionMeta>& Items)
{
	TArray<FString> Result;
	for (const auto& Item : Items)
		Result.Add(Item.bFlag ? Item.Key : Item.Key + TEXT("=") + QuoteClingMetadata(Item.Value));
	return Result;
}
}

FString FClingMethodParameter::Declaration(bool bNative, bool bIncludeMetadata) const
{
	FString Result;
	if (!bNative)
	{
		TArray<FString> Specs;
		if (Mode == EClingParameterMode::InOut) Specs.Add(TEXT("ref"));
		if (bIncludeMetadata && !Metadata.IsEmpty())
			Specs.Add(TEXT("meta=(") + FString::Join(ClingMetadataEntries(Metadata), TEXT(", ")) + TEXT(")"));
		if (!Specs.IsEmpty()) Result = TEXT("UPARAM(") + FString::Join(Specs, TEXT(", ")) + TEXT(") ");
	}
	if (Mode == EClingParameterMode::ConstReference) Result += TEXT("const ");
	Result += Type;
	if (Mode != EClingParameterMode::Value) Result += TEXT("&");
	Result += TEXT(" ") + Name;
	if (!Default.IsEmpty()) Result += TEXT(" = ") + Default;
	return Result;
}

const FClingFunctionMeta* FClingMethodSignature::FindMeta(const TCHAR* Key) const
{
	return Metadata.FindByPredicate([&](const auto& Item) { return Item.Key.Equals(Key, ESearchCase::IgnoreCase); });
}

FString FClingMethodSignature::FunctionMacro(bool bWrap, const FString& Indent) const
{
	if (IsCppOnly()) return {};
	FString Macro = bPure ? TEXT("UFUNCTION(BlueprintPure") : TEXT("UFUNCTION(BlueprintCallable");
	if (!Category.IsEmpty()) Macro += TEXT(", Category=") + QuoteClingMetadata(Category);
	if (bCallInEditor) Macro += TEXT(", CallInEditor");
	if (bExec) Macro += TEXT(", Exec");
	if (bAuthorityOnly) Macro += TEXT(", BlueprintAuthorityOnly");
	if (bCosmetic) Macro += TEXT(", BlueprintCosmetic");
	if (!Metadata.IsEmpty())
	{
		const TArray<FString> Entries = ClingMetadataEntries(Metadata);
		const FString Inline = FString::Join(Entries, TEXT(", "));
		if (bWrap && Macro.Len() + Inline.Len() + 10 > 105)
		{
			const FString Step = Indent.Contains(TEXT("\t")) ? TEXT("\t") : TEXT("    ");
			const FString Next = TEXT("\n") + Indent + Step;
			Macro += TEXT(",") + Next + TEXT("meta=(") + Next + Step +
				FString::Join(Entries, *(TEXT(",") + Next + Step)) + Next + TEXT(")");
		}
		else Macro += TEXT(", meta=(") + Inline + TEXT(")");
	}
	return Macro + TEXT(")");
}

FString FClingMethodSignature::Declaration(bool bNative, bool bIncludeMetadata) const
{
	if (IsCppOnly()) return CppSignature;
	FString Result = Type + TEXT(" ") + Name + TEXT("(");
	for (int32 Index = 0; Index < Parameters.Num(); ++Index)
	{
		if (Index) Result += TEXT(", ");
		Result += Parameters[Index].Declaration(bNative, bIncludeMetadata);
	}
	Result += bConst ? TEXT(") const") : TEXT(")");
	return Result;
}

bool FClingMethodSignature::IsLegacy() const
{
	return !IsCppOnly() && Type == TEXT("int32") && Parameters.Num() == 1 &&
		Parameters[0].Type == TEXT("int32") && Parameters[0].Mode == EClingParameterMode::Value;
}

FClingMethodSignature FClingMethodSignature::Legacy(const FString& Name)
{
	FClingMethodSignature Result;
	Result.Name = Name;
	Result.Type = TEXT("int32");
	Result.Parameters.Add({TEXT("int32"), TEXT("Value")});
	return Result;
}

FString FClingMethodInterface::Header(bool bForEditor, EView View, bool bClassLookup) const
{
	const bool bBase = View != EView::Peer;
	const bool bRead = View == EView::ReadBase;
	const FString Name = View == EView::ReadBase ? TEXT("FClingSuperRead") :
		View == EView::WriteBase ? TEXT("FClingSuper") : Type;
	// A real object with references to validated UE properties. Do not cast a
	// Blueprint-generated UObject to a C++ subclass that was never constructed.
	FString Code = bForEditor && !bBase ? TEXT("#pragma once\n// UECling Script Blueprint interface for completion only. Edit the asset.\n// StaticClass() returns its generated UClass. This view has no native UObject layout.\n") : TEXT("");
	if (View != EView::WriteBase) Code += Includes + TEXT("\n");
	if (bForEditor)
	{
		TSet<FString> Forward;
		for (const auto& M : Methods)
		{
			for (const auto& P : M.Parameters)
			{
				if (P.ScriptPath.IsEmpty() || Forward.Contains(P.Type)) continue;
				Forward.Add(P.Type);
				Code += TEXT("class ") + P.Type.LeftChop(1) + TEXT(";\n");
			}
		}
	}
	// Match the user's class declaration, including reciprocal forward declarations.
	Code += TEXT("class ") + Name + (bBase || bForEditor ? TEXT(" {\npublic:\n") : TEXT(" final {\npublic:\n"));
	if (bForEditor) Code += TEXT("    static UClass* StaticClass();\n");
	else if (bClassLookup)
	{
		Code += bBase ? TEXT("    static UClass* StaticClass() { return ::UEClingResolveClass(~3u); }\n") :
			FString::Printf(TEXT("    static UClass* StaticClass() { return ::UEClingResolveClass(~2u, TEXT(\"%s*\")); }\n"), *Type);
	}
	if (!bBase || bForEditor) Code += TEXT("    UObject* const Self;\n");
	FString Initializers = bBase ? FString() : TEXT("Self(Peer->Object), ");
	for (int32 I = 0; I < Fields.Num(); ++I)
	{
		const auto& Field = Fields[I];
		Code += FString::Printf(TEXT("    %s%s& %s;\n"), bRead ? TEXT("const ") : TEXT(""), *Field.Value, *Field.Key);
		Initializers += FString::Printf(TEXT("%s(*static_cast<%s*>(Peer->Fields[%d])), "), *Field.Key, *Field.Value, I);
	}
	if (!bForEditor)
	{
		Code += TEXT("private:\n    const FClingPeer* ClingTarget;\npublic:\n");
		Code += FString::Printf(TEXT("    %s%s(const FClingPeer* Peer) : %sClingTarget(Peer) {}\n"),
			bBase ? TEXT("") : TEXT("explicit "), *Name, *Initializers);
	}
	Code += FString::Printf(TEXT("    %s(const %s&) = delete;\n    %s& operator=(const %s&) = delete;\n"),
		*Name, *Name, *Name, *Name);
	for (int32 I = 0; I < Methods.Num(); ++I)
	{
		const auto& M = Methods[I];
		if (bRead && !M.bConst && !M.bPure) continue;
		const bool bNativeResult = M.IsCppOnly() && M.HasReturn();
		if (!bForEditor && bNativeResult)
		{
			// Check movability only when a peer actually calls this method. A local
			// C++ return type need not be movable.
			Code += TEXT("    template<class ClingReturnType = ") + M.Type + TEXT(">\n");
		}
		Code += FString(bForEditor && !M.IsCppOnly() ? TEXT("    virtual ") : TEXT("    ")) + M.Declaration(true);
		if (bBase && M.bPure && !M.bConst) Code += TEXT(" const");
		if (bForEditor)
		{
			Code += TEXT(";\n");
			if (!M.IsCppOnly())
			{
				auto Impl = M;
				Impl.Name += TEXT("_Implementation");
				for (auto& Param : Impl.Parameters) Param.Default.Reset();
				Code += TEXT("    virtual ") + Impl.Declaration(true) + TEXT(";\n");
			}
			continue;
		}
		Code += M.ForwardingBody(I, TEXT("ClingTarget"));
	}
	return Code + TEXT("};\n");
}

FString FClingMethodSignature::ForwardingBody(int32 Slot, const TCHAR* Receiver) const
{
	const auto& M = *this;
	const bool bNativeResult = IsCppOnly() && HasReturn();
	FString Code;
	Code += TEXT(" {\n");
	if (bNativeResult)
	{
		Code += TEXT("        static_assert(std::is_same_v<ClingReturnType, ") + M.Type +
			TEXT("> && std::is_move_constructible_v<ClingReturnType> && std::is_destructible_v<ClingReturnType>, ")
			TEXT("\"A cross-script C++ result must support construction from an rvalue and destruction. Use an output reference for this type.\");\n");
	}
	FString Args;
	for (const auto& Param : M.Parameters)
	{
		if (!Args.IsEmpty()) Args += TEXT(", ");
		// A view belongs to one compiled module. Rebind its UObject in the
		// callee, even when it is this method's original caller.
		if (!Param.ScriptPath.IsEmpty()) Args += TEXT("::ClingPeerObject(") + Param.Name + TEXT(")");
		else Args += TEXT("const_cast<void*>(static_cast<const void*>(__builtin_addressof(") + Param.Name + TEXT(")))");
	}
	if (!Args.IsEmpty()) Code += TEXT("        void* ClingArguments[] = {") + Args + TEXT("};\n");
	// The caller owns storage. The callee constructs the real return value once.
	if (bNativeResult) Code += TEXT("        ::TClingPeerResult<ClingReturnType> ClingResult;\n");
	else if (M.HasReturn()) Code += TEXT("        ") + M.Type + TEXT(" ClingResult{};\n");
	const TCHAR* Out = bNativeResult ? TEXT("&ClingResult.Slot") :
		(M.HasReturn() ? TEXT("__builtin_addressof(ClingResult)") : TEXT("nullptr"));
	Code += FString::Printf(TEXT("        this->%s->Dispatch(this->%s->Context, %d, %s, %s);\n"),
		Receiver, Receiver, Slot, Args.IsEmpty() ? TEXT("nullptr") : TEXT("ClingArguments"), Out);
	if (bNativeResult) Code += TEXT("        return ClingResult.Take();\n");
	else if (M.HasReturn()) Code += TEXT("        return ClingResult;\n");
	Code += TEXT("    }\n");
	return Code;
}
#endif
