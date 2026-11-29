#pragma once

#include "CoreMinimal.h"
#include "ClingSemanticInfoProvider.generated.h"

namespace CppImpl {
	class CppInterpWrapper;
}

UENUM()
enum class EClingSemanticSymbolKind : uint8
{
	Unknown,
	Namespace,
	Class,
	Struct,
	Union,
	Enum,
	Function,
	TypeAlias,
	Template,
	Variable
};

USTRUCT()
struct FClingSemanticToken
{
	GENERATED_BODY()

	UPROPERTY()
	int32 Line{1}; // 1-based

	UPROPERTY()
	int32 Column{1}; // 1-based

	UPROPERTY()
	int32 Length{0};

	UPROPERTY()
	FString Spelling;

	UPROPERTY()
	EClingSemanticSymbolKind Kind{EClingSemanticSymbolKind::Unknown};

	bool Contains(int32 InLine, int32 InColumn) const
	{
		return InLine == Line && InColumn >= Column && InColumn < (Column + Length);
	}
};

/**
 * 为 C++ 代码高亮和语义检查提供符号信息
 */
USTRUCT()
struct CLINGRUNTIME_API FClingSemanticInfoProvider
{
	GENERATED_BODY()

public:
	FClingSemanticInfoProvider();
	
	/** 从解释器刷新符号信息 */
	void Refresh(CppImpl::CppInterpWrapper& InInterp);
	
	bool IsReady() const { return bIsReady; }

	const TSet<FString>& GetNamespaces() const { return Namespaces; }
	const TSet<FString>& GetClasses() const { return Classes; }
	const TSet<FString>& GetStructs() const { return Structs; }
	const TSet<FString>& GetUnions() const { return Unions; }
	const TSet<FString>& GetEnums() const { return Enums; }
	const TSet<FString>& GetFunctions() const { return Functions; }
	const TSet<FString>& GetTypedefs() const { return Typedefs; }
	const TSet<FString>& GetTemplates() const { return Templates; }
	const TSet<FString>& GetOthers() const { return Others; }

	/** 获取所有已知的类型（Class, Struct, Union, Enum, Typedef） */
	TSet<FString> GetAllKnownTypes() const;

	/** 获取所有已知符号（用于补全/检索） */
	TSet<FString> GetAllKnownSymbols() const;

	/** 查询单个符号类型（用于语义高亮） */
	EClingSemanticSymbolKind GetSymbolKind(const FString& Symbol) const;

	/**
	 * 从编译器语义通道刷新高亮分类。
	 * 说明：此方法为 CppInterOp/LLVM 侧接口预留，当前默认回退到 Refresh 的分类结果。
	 */
	void RefreshSemanticHighlightKinds(CppImpl::CppInterpWrapper& InInterp, const FString& CompiledCode);

	/** 设置由编译器返回的语义 token（按 SourceLocation 映射） */
	void SetSemanticTokens(const TArray<FClingSemanticToken>& InTokens);

	/** Exposes current precise semantic tokens for testing/diagnostics. */
	const TArray<FClingSemanticToken>& GetSemanticTokens() const { return SemanticTokens; }

	#if WITH_DEV_AUTOMATION_TESTS
	/** Test/debug hook: seed symbol kinds without requiring a live interpreter. */
	void SetSymbolKindsForTesting(const TMap<FString, EClingSemanticSymbolKind>& InSymbolKinds);
	void ClearTestingState();
	#endif

	/** 根据 SourceLocation 查询语义 token（用于精确高亮） */
	bool TryGetSemanticTokenAtLocation(int32 Line, int32 Column, FClingSemanticToken& OutToken) const;

private:
	void AddSymbolKindInternal(const FString& SymbolName, EClingSemanticSymbolKind Kind);

	bool bIsReady{false};

	// Todo Change to FName
	TSet<FString> Namespaces;
	TSet<FString> Classes;
	TSet<FString> Structs;
	TSet<FString> Unions;
	TSet<FString> Enums;
	TSet<FString> Functions;
	TSet<FString> Typedefs;
	TSet<FString> Templates;
	TSet<FString> Others;
	TMap<FString, EClingSemanticSymbolKind> SymbolKinds;
	TMap<FString, EClingSemanticSymbolKind> CanonicalSymbolKinds;
	TArray<FClingSemanticToken> SemanticTokens;
};
