#include "ClingSemanticInfoProvider.h"
#include "CppInterOp/CppInterOp.h"

namespace
{
FString ToCanonicalSymbolName(const FString& InName)
{
	FString Canonical = InName.TrimStartAndEnd();

	const int32 ParenIndex = Canonical.Find(TEXT("("), ESearchCase::CaseSensitive);
	if (ParenIndex != INDEX_NONE)
	{
		Canonical = Canonical.Left(ParenIndex);
	}

	const int32 TemplateIndex = Canonical.Find(TEXT("<"), ESearchCase::CaseSensitive);
	if (TemplateIndex != INDEX_NONE)
	{
		Canonical = Canonical.Left(TemplateIndex);
	}

	const int32 ScopeIndex = Canonical.Find(TEXT("::"), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
	if (ScopeIndex != INDEX_NONE)
	{
		Canonical = Canonical.Mid(ScopeIndex + 2);
	}

	Canonical = Canonical.TrimStartAndEnd();
	if (Canonical.IsEmpty())
	{
		return Canonical;
	}

	int32 EndIndex = INDEX_NONE;
	for (int32 Index = Canonical.Len() - 1; Index >= 0; --Index)
	{
		const TCHAR Ch = Canonical[Index];
		if (FChar::IsAlnum(Ch) || Ch == TCHAR('_'))
		{
			EndIndex = Index;
			break;
		}
	}

	if (EndIndex == INDEX_NONE)
	{
		return Canonical;
	}

	int32 StartIndex = EndIndex;
	while (StartIndex > 0)
	{
		const TCHAR Prev = Canonical[StartIndex - 1];
		if (!(FChar::IsAlnum(Prev) || Prev == TCHAR('_')))
		{
			break;
		}
		--StartIndex;
	}

	return Canonical.Mid(StartIndex, EndIndex - StartIndex + 1);
}

EClingSemanticSymbolKind ToClingSymbolKind(CppImpl::CppInterpWrapper::SemanticTokenKind InKind)
{
	switch (InKind)
	{
	case CppImpl::CppInterpWrapper::SemanticTokenKind::Namespace:
		return EClingSemanticSymbolKind::Namespace;
	case CppImpl::CppInterpWrapper::SemanticTokenKind::Class:
		return EClingSemanticSymbolKind::Class;
	case CppImpl::CppInterpWrapper::SemanticTokenKind::Struct:
		return EClingSemanticSymbolKind::Struct;
	case CppImpl::CppInterpWrapper::SemanticTokenKind::Union:
		return EClingSemanticSymbolKind::Union;
	case CppImpl::CppInterpWrapper::SemanticTokenKind::Enum:
		return EClingSemanticSymbolKind::Enum;
	case CppImpl::CppInterpWrapper::SemanticTokenKind::Function:
	case CppImpl::CppInterpWrapper::SemanticTokenKind::Method:
	case CppImpl::CppInterpWrapper::SemanticTokenKind::Constructor:
		return EClingSemanticSymbolKind::Function;
	case CppImpl::CppInterpWrapper::SemanticTokenKind::Variable:
	case CppImpl::CppInterpWrapper::SemanticTokenKind::Field:
	case CppImpl::CppInterpWrapper::SemanticTokenKind::Parameter:
		return EClingSemanticSymbolKind::Variable;
	case CppImpl::CppInterpWrapper::SemanticTokenKind::TypeAlias:
		return EClingSemanticSymbolKind::TypeAlias;
	case CppImpl::CppInterpWrapper::SemanticTokenKind::Template:
		return EClingSemanticSymbolKind::Template;
	default:
		return EClingSemanticSymbolKind::Unknown;
	}
}
}

FClingSemanticInfoProvider::FClingSemanticInfoProvider() {}

void FClingSemanticInfoProvider::AddSymbolKindInternal(const FString& SymbolName, EClingSemanticSymbolKind Kind)
{
	SymbolKinds.Add(SymbolName, Kind);

	const FString CanonicalName = ToCanonicalSymbolName(SymbolName);
	if (!CanonicalName.IsEmpty())
	{
		CanonicalSymbolKinds.FindOrAdd(CanonicalName, Kind);
	}
}

void FClingSemanticInfoProvider::Refresh(CppImpl::CppInterpWrapper& InInterp)
{
	if (!InInterp.IsValid())
	{
		UE_LOG(LogTemp, Warning, TEXT("ClingHighlight[ProviderRefreshSkipped] Provider=%p Reason=InvalidInterpreter"), this);
		return;
	}

	Namespaces.Reset();
	Classes.Reset();
	Structs.Reset();
	Unions.Reset();
	Enums.Reset();
	Functions.Reset();
	Typedefs.Reset();
	Templates.Reset();
	Others.Reset();
	SymbolKinds.Reset();
	CanonicalSymbolKinds.Reset();
	SemanticTokens.Reset();

	static thread_local FClingSemanticInfoProvider* CurrentProvider = nullptr;
	CurrentProvider = this;

	InInterp.GetAllCppNamesWithTypeName(InInterp.GetGlobalScope(), [&InInterp](const char* const* Names, const char* const* TypeNames, size_t Size)
	{
		if (!CurrentProvider)
		{
			return;
		}

		for (size_t i = 0; i < Size; ++i)
		{
			const FString Name = UTF8_TO_TCHAR(Names[i]);
			const FString TypeName = UTF8_TO_TCHAR(TypeNames[i]);

			if (TypeName == TEXT("Namespace"))
			{
				CurrentProvider->Namespaces.Add(Name);
				CurrentProvider->AddSymbolKindInternal(Name, EClingSemanticSymbolKind::Namespace);
			}
			else if (TypeName == TEXT("CXXRecord") || TypeName == TEXT("Record"))
			{
				CppImpl::TCppScope_t Scope = InInterp.GetNamed(TCHAR_TO_UTF8(*Name), InInterp.GetGlobalScope());
				if (Scope)
				{
					if (InInterp.IsClass(Scope))
					{
						CurrentProvider->Classes.Add(Name);
						CurrentProvider->AddSymbolKindInternal(Name, EClingSemanticSymbolKind::Class);
					}
					else
					{
						// CppInterOp 暂无 IsUnion 暴露，当前统一按 Struct 处理。
						CurrentProvider->Structs.Add(Name);
						CurrentProvider->AddSymbolKindInternal(Name, EClingSemanticSymbolKind::Struct);
					}
				}
				else
				{
					CurrentProvider->Classes.Add(Name);
					CurrentProvider->AddSymbolKindInternal(Name, EClingSemanticSymbolKind::Class);
				}
			}
			else if (TypeName == TEXT("Function") || TypeName == TEXT("CXXMethod"))
			{
				if (!Name.IsEmpty() && TChar<WIDECHAR>::IsAlpha(Name[0]))
				{
					CurrentProvider->Functions.Add(Name);
					CurrentProvider->AddSymbolKindInternal(Name, EClingSemanticSymbolKind::Function);
				}
			}
			else if (TypeName == TEXT("Typedef") || TypeName == TEXT("TypeAlias"))
			{
				CurrentProvider->Typedefs.Add(Name);
				CurrentProvider->AddSymbolKindInternal(Name, EClingSemanticSymbolKind::TypeAlias);
			}
			else if (TypeName.Contains(TEXT("Template")))
			{
				CurrentProvider->Templates.Add(Name);
				CurrentProvider->AddSymbolKindInternal(Name, EClingSemanticSymbolKind::Template);
			}
			else
			{
				CurrentProvider->Others.Add(Name);
			}
		}
	});

	InInterp.GetUsingNamespaces(InInterp.GetGlobalScope(), [&InInterp](const CppImpl::TCppScope_t* Scopes, size_t Size)
	{
		if (!CurrentProvider)
		{
			return;
		}

		for (size_t i = 0; i < Size; ++i)
		{
			InInterp.GetName(Scopes[i], [](const char* Name)
			{
				if (!CurrentProvider)
				{
					return;
				}

				const FString NamespaceName = UTF8_TO_TCHAR(Name);
				CurrentProvider->Namespaces.Add(NamespaceName);
				CurrentProvider->AddSymbolKindInternal(NamespaceName, EClingSemanticSymbolKind::Namespace);
			});
		}
	});

	InInterp.GetEnums(InInterp.GetGlobalScope(), [](const char* const* Names, size_t Size)
	{
		if (!CurrentProvider)
		{
			return;
		}

		for (size_t i = 0; i < Size; ++i)
		{
			const FString EnumName = UTF8_TO_TCHAR(Names[i]);
			CurrentProvider->Enums.Add(EnumName);
			CurrentProvider->AddSymbolKindInternal(EnumName, EClingSemanticSymbolKind::Enum);
		}
	});

	CurrentProvider = nullptr;
	bIsReady = true;
	UE_LOG(LogTemp, Log, TEXT("ClingHighlight[ProviderRefresh] Provider=%p Ready=%d Namespaces=%d Classes=%d Structs=%d Enums=%d Functions=%d Typedefs=%d Templates=%d Others=%d"),
		this,
		bIsReady ? 1 : 0,
		Namespaces.Num(),
		Classes.Num(),
		Structs.Num(),
		Enums.Num(),
		Functions.Num(),
		Typedefs.Num(),
		Templates.Num(),
		Others.Num());
}

TSet<FString> FClingSemanticInfoProvider::GetAllKnownTypes() const
{
	TSet<FString> Combined;
	Combined.Append(Classes);
	Combined.Append(Structs);
	Combined.Append(Unions);
	Combined.Append(Enums);
	Combined.Append(Typedefs);
	Combined.Append(Templates);
	return Combined;
}

TSet<FString> FClingSemanticInfoProvider::GetAllKnownSymbols() const
{
	TSet<FString> Combined;
	Combined.Append(Namespaces);
	Combined.Append(Classes);
	Combined.Append(Structs);
	Combined.Append(Unions);
	Combined.Append(Enums);
	Combined.Append(Functions);
	Combined.Append(Typedefs);
	Combined.Append(Templates);
	Combined.Append(Others);
	return Combined;
}

EClingSemanticSymbolKind FClingSemanticInfoProvider::GetSymbolKind(const FString& Symbol) const
{
	if (const EClingSemanticSymbolKind* Kind = SymbolKinds.Find(Symbol))
	{
		return *Kind;
	}

	const FString CanonicalName = ToCanonicalSymbolName(Symbol);
	if (const EClingSemanticSymbolKind* CanonicalKind = CanonicalSymbolKinds.Find(CanonicalName))
	{
		return *CanonicalKind;
	}
	return EClingSemanticSymbolKind::Unknown;
}

void FClingSemanticInfoProvider::RefreshSemanticHighlightKinds(CppImpl::CppInterpWrapper& InInterp, const FString& CompiledCode)
{
	SemanticTokens.Reset();

	// 预留：未来可通过 CppInterOp 新接口把 CompilerInstance 的语义 token
	// (line/column/length/kind/spelling) 同步到 SemanticTokens。
	// 注意：只有当底层 CppInterOp 实现并导出该 API 时才会启用。
#if defined(CPPINTEROP_HAS_SEMANTIC_TOKENS)
	if (InInterp.IsValid() && !CompiledCode.IsEmpty())
	{
		TArray<FClingSemanticToken> CollectedTokens;
		InInterp.GetSemanticTokensForCode([&CollectedTokens](const CppImpl::CppInterpWrapper::SemanticTokenInfo* Tokens, size_t Count)
		{
			if (!Tokens || Count == 0)
			{
				return;
			}

			CollectedTokens.Reserve(static_cast<int32>(Count));
			for (size_t i = 0; i < Count; ++i)
			{
				const CppImpl::CppInterpWrapper::SemanticTokenInfo& Src = Tokens[i];
				FClingSemanticToken Dst;
				Dst.Line = static_cast<int32>(Src.line);
				Dst.Column = static_cast<int32>(Src.column);
				Dst.Length = static_cast<int32>(Src.length);
				Dst.Spelling = Src.spelling ? UTF8_TO_TCHAR(Src.spelling) : TEXT("");
				Dst.Kind = ToClingSymbolKind(Src.kind);
				CollectedTokens.Add(MoveTemp(Dst));
			}
		}, TCHAR_TO_UTF8(*CompiledCode), "UEClingBuffer.cc", 0U, 0U);

		SetSemanticTokens(CollectedTokens);
	}
#else
	(void)CompiledCode;
#endif

	if (!bIsReady)
	{
		Refresh(InInterp);
	}
	UE_LOG(LogTemp, Log, TEXT("ClingHighlight[ProviderPreciseRefresh] Provider=%p Ready=%d CompiledLen=%d SemanticTokens=%d"),
		this,
		bIsReady ? 1 : 0,
		CompiledCode.Len(),
		SemanticTokens.Num());
}

void FClingSemanticInfoProvider::SetSemanticTokens(const TArray<FClingSemanticToken>& InTokens)
{
	SemanticTokens = InTokens;
	UE_LOG(LogTemp, Log, TEXT("ClingHighlight[ProviderSetTokens] Provider=%p Tokens=%d"), this, SemanticTokens.Num());
}

#if WITH_DEV_AUTOMATION_TESTS
void FClingSemanticInfoProvider::SetSymbolKindsForTesting(const TMap<FString, EClingSemanticSymbolKind>& InSymbolKinds)
{
	Namespaces.Reset();
	Classes.Reset();
	Structs.Reset();
	Unions.Reset();
	Enums.Reset();
	Functions.Reset();
	Typedefs.Reset();
	Templates.Reset();
	Others.Reset();
	SymbolKinds.Reset();
	CanonicalSymbolKinds.Reset();
	SemanticTokens.Reset();
	bIsReady = true;

	for (const TPair<FString, EClingSemanticSymbolKind>& Pair : InSymbolKinds)
	{
		AddSymbolKindInternal(Pair.Key, Pair.Value);
	}

	for (const TPair<FString, EClingSemanticSymbolKind>& Pair : InSymbolKinds)
	{
		switch (Pair.Value)
		{
		case EClingSemanticSymbolKind::Namespace:
			Namespaces.Add(Pair.Key);
			break;
		case EClingSemanticSymbolKind::Class:
			Classes.Add(Pair.Key);
			break;
		case EClingSemanticSymbolKind::Struct:
			Structs.Add(Pair.Key);
			break;
		case EClingSemanticSymbolKind::Union:
			Unions.Add(Pair.Key);
			break;
		case EClingSemanticSymbolKind::Enum:
			Enums.Add(Pair.Key);
			break;
		case EClingSemanticSymbolKind::Function:
			Functions.Add(Pair.Key);
			break;
		case EClingSemanticSymbolKind::TypeAlias:
			Typedefs.Add(Pair.Key);
			break;
		case EClingSemanticSymbolKind::Template:
			Templates.Add(Pair.Key);
			break;
		case EClingSemanticSymbolKind::Variable:
			Others.Add(Pair.Key);
			break;
		case EClingSemanticSymbolKind::Unknown:
		default:
			break;
		}
	}
}

void FClingSemanticInfoProvider::ClearTestingState()
{
	Namespaces.Reset();
	Classes.Reset();
	Structs.Reset();
	Unions.Reset();
	Enums.Reset();
	Functions.Reset();
	Typedefs.Reset();
	Templates.Reset();
	Others.Reset();
	SymbolKinds.Reset();
	CanonicalSymbolKinds.Reset();
	SemanticTokens.Reset();
	bIsReady = false;
}
#endif

bool FClingSemanticInfoProvider::TryGetSemanticTokenAtLocation(int32 Line, int32 Column, FClingSemanticToken& OutToken) const
{
	for (const FClingSemanticToken& Token : SemanticTokens)
	{
		if (Token.Contains(Line, Column))
		{
			OutToken = Token;
			return true;
		}
	}
	return false;
}
