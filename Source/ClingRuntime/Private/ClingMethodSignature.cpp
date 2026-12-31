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

FString FClingMethodSignature::VirtualDeclaration(const FString& FunctionName) const
{
	// A non-virtual, non-overloaded body entry. The public wrapper retains
	// the exact source spelling, including defaults, override and final.
	FClingMethodSignature Body = *this;
	Body.CppSignature.Reset();
	Body.Name = FunctionName;
	for (auto& Param : Body.Parameters) Param.Default.Reset();
	return Body.Declaration(true) + (bCppNoexcept ? TEXT(" noexcept") : TEXT(""));
}

FClingMethodSignature FClingMethodSignature::Legacy(const FString& Name)
{
	FClingMethodSignature Result;
	Result.Name = Name;
	Result.Type = TEXT("int32");
	Result.Parameters.Add({TEXT("int32"), TEXT("Value")});
	return Result;
}

FString FClingCppClass::BeginClass(bool bEditor, bool bScriptBase, int32 MaskStart) const
{
	FString Code = DelegateDeclarations + TEXT("class ") + Type + TEXT(" : public ") + Base + TEXT(" {\npublic:\n    using Super = ") + Base + TEXT(";\n");
	if (bEditor)
		Code += TEXT("    static UClass* StaticClass();\n");
	else
		Code += TEXT("    static UClass* StaticClass() { return ::UEClingResolveClass(TEXT(\"") + Type + TEXT("*\")); }\n");
	if (ParentTail > 0)
		Code += FString::Printf(TEXT("    alignas(Super) unsigned char UEClingBlueprintTail_%s[%d];\n"), *Type, ParentTail);
	FString Zero;
	for (int32 I = 0; I < Fields.Num(); ++I)
	{
		const auto& F = Fields[I];
		const FString Decl = F.Type + TEXT(" ") + F.Name;
		// On Win64 both MSVC and clang-cl may reuse the last eight bytes of
		// a 16-byte-aligned base under /Zp8 (e.g. ACharacter). UE owns its
		// full sizeof, including that padding. Align the first derived slot
		// when necessary. A Kismet tail already starts on this boundary.
		const FString Boundary = I == 0 && !ParentTail
			? TEXT("alignas((alignof(Super) > alignof(void*) && alignof(Super) > alignof(") + F.Type + TEXT(")) ? alignof(Super) : 0) ")
			: FString();
		if (!F.bReflected)
		{
			Code += TEXT("    ") + Boundary + Decl;
			if (!bEditor) Code += F.Initializer.IsEmpty() ? TEXT("{}") : TEXT(" = ") + F.Initializer;
			Code += TEXT(";\n");
			continue;
		}
		// One real, typed slot. UE owns the lifetime of reflected properties.
		// An anonymous union prevents implicit member construction/destruction.
		// Start zero-constructible members here since InitNonNativeProperty
		// deliberately skips them. UE constructs all other reflected members.
		Code += TEXT("    union ") + Boundary + TEXT("{ ") + Decl + TEXT("; };\n");
		if (bEditor) continue;
		Zero += FString::Printf(TEXT("        if (Zero[%d]) ::new(static_cast<void*>(__builtin_addressof(this->%s))) %s{};\n"),
			MaskStart + I, *F.Name, *F.Type);
	}
	if (bEditor)
		Code += TEXT("    ~") + Type + TEXT("() override;\n");
	else
	{
		Code += TEXT("    explicit ") + Type + TEXT("(const FObjectInitializer& Init, const uint8* Zero) : Super(Init") +
			(bScriptBase ? TEXT(", Zero") : TEXT("")) + TEXT(") {\n") + Zero + TEXT("    }\n    ~") + Type + TEXT("() override {}\n");
	}
	if (bEditor)
		for (const auto& Method : Virtuals) Code += TEXT("    ") + Method.CppSignature + TEXT(";\n");
	return Code;
}

FString FClingMethodInterface::Header(bool bForEditor, EView View) const
{
	check(bForEditor);
	FString Code = View == EView::Peer ? TEXT("#pragma once\n// UECling Script Blueprint. Edit the asset, not this generated declaration.\n") : TEXT("");
	if (Classes.IsEmpty()) return Code;
	if (!Classes[0].BaseHeader.IsEmpty())
		Code += TEXT("#include \"") + Classes[0].BaseHeader + TEXT("\"\n");
	for (const auto& C : Classes) Code += C.ComponentIncludes;
	Code += Includes + TEXT("\n");
	TSet<FString> Forward;
	for (const auto& M : Methods)
		for (const auto& P : M.Parameters)
		{
			if (P.ScriptPath.IsEmpty() || Forward.Contains(P.Type)) continue;
			Forward.Add(P.Type);
			Code += TEXT("class ") + P.Type.LeftChop(1) + TEXT(";\n");
		}
	for (const auto& C : Classes)
	{
		Code += TEXT("#ifndef UECLING_DECL_") + C.Type + TEXT("\n#define UECLING_DECL_") + C.Type + TEXT("\n");
		Code += C.BeginClass(true, false, 0);
		if (C.Type == Type)
		{
			for (const auto& M : Methods)
			{
				if (M.bCppVirtual) continue;
				Code += FString(M.IsCppOnly() ? TEXT("    ") : TEXT("    virtual ")) + M.Declaration(true) + TEXT(";\n");
				if (!M.IsCppOnly())
				{
					auto Impl = M;
					Impl.Name += TEXT("_Implementation");
					for (auto& Param : Impl.Parameters) Param.Default.Reset();
					Code += TEXT("    virtual ") + Impl.Declaration(true) + TEXT(";\n");
				}
			}
		}
		Code += TEXT("};\n#endif\n");
	}
	return Code;
}

FString FClingMethodSignature::ForwardingBody(int32 Slot, const TCHAR* Receiver) const
{
	const auto& M = *this;
	const bool bNativeResult = IsCppOnly() && HasReturn();
	FString Code;
	Code += TEXT(" {\n");
	if (bNativeResult)
	{
		if (M.bCppVirtual) Code += TEXT("        using ClingReturnType = ") + M.Type + TEXT(";\n");
		Code += TEXT("        static_assert(std::is_same_v<ClingReturnType, ") + M.Type +
			TEXT("> && std::is_move_constructible_v<ClingReturnType> && std::is_destructible_v<ClingReturnType>, ")
			TEXT("\"A cross-script C++ result must support construction from an rvalue and destruction. Use an output reference for this type.\");\n");
	}
	FString Args;
	for (const auto& Param : M.Parameters)
	{
		if (!Args.IsEmpty()) Args += TEXT(", ");
		// Script parameters are actual UObject pointers, with no second receiver.
		if (!Param.ScriptPath.IsEmpty()) Args += TEXT("::ClingPeerObject(") + Param.Name + TEXT(")");
		else Args += TEXT("const_cast<void*>(static_cast<const void*>(__builtin_addressof(") + Param.Name + TEXT(")))");
	}
	if (!Args.IsEmpty()) Code += TEXT("        void* ClingArguments[] = {") + Args + TEXT("};\n");
	// The caller owns storage. The callee constructs the real return value once.
	if (bNativeResult) Code += TEXT("        ::TClingPeerResult<ClingReturnType> ClingResult;\n");
	else if (M.HasReturn()) Code += TEXT("        ") + M.Type + TEXT(" ClingResult{};\n");
	const TCHAR* Out = bNativeResult ? TEXT("&ClingResult.Slot") :
		(M.HasReturn() ? TEXT("__builtin_addressof(ClingResult)") : TEXT("nullptr"));
	if (M.bCppVirtual)
	{
		// Native callers have no script frame, including the first call
		// from AActor*. Never cache a body address in the instance vtable.
		Code += FString::Printf(TEXT("        ::UEClingDispatchVirtual(this, %s, TEXT(\"%s\"), TEXT(%s), %s, %s);\n"),
			Receiver, *M.Name, *QuoteClingMetadata(M.CppSignature), Args.IsEmpty() ? TEXT("nullptr") : TEXT("ClingArguments"), Out);
	}
	else
		Code += FString::Printf(TEXT("        ::UEClingDispatch(this, %s, %d, %s, %s);\n"),
			Receiver, Slot, Args.IsEmpty() ? TEXT("nullptr") : TEXT("ClingArguments"), Out);
	if (M.bCppVirtual && bNativeResult)
	{
		// A native caller may arrive before the binding is live. A qualified
		// base call bypasses this vtable slot and honours the parent's return
		// contract, even when the result has no default constructor.
		if (M.bCppOverride)
		{
			TArray<FString> Arguments;
			for (const auto& Param : M.Parameters)
				Arguments.Add(Param.Mode == EClingParameterMode::Value ?
					TEXT("MoveTempIfPossible(") + Param.Name + TEXT(")") : Param.Name);
			Code += TEXT("        if (!ClingResult.Slot.Value) return Super::") + M.Name +
				TEXT("(") + FString::Join(Arguments, TEXT(", ")) + TEXT(");\n");
		}
		else
		{
			// A new script-only slot has no inherited implementation.
			Code += TEXT("        if (!ClingResult.Slot.Value) return {};\n");
		}
		Code += TEXT("        return static_cast<ClingReturnType&&>(*static_cast<ClingReturnType*>(ClingResult.Slot.Value));\n");
	}
	else if (bNativeResult) Code += TEXT("        return ClingResult.Take();\n");
	else if (M.HasReturn()) Code += TEXT("        return ClingResult;\n");
	Code += TEXT("    }\n");
	return Code;
}
#endif
