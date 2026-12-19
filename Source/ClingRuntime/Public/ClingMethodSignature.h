#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR

// The same declaration is consumed by the document editor, K2 graph builder,
// Worker and call site. Type names here are canonical C++ spellings.
enum class EClingParameterMode : uint8
{
	Value,
	ConstReference,
	Output,
	InOut
};

struct CLINGRUNTIME_API FClingMethodParameter
{
	FString Type;
	FString Name;
	EClingParameterMode Mode = EClingParameterMode::Value;
	FString Default;
	FString PinDefault;
	// Non-empty only for a borrowed Script Blueprint object input.
	FString ScriptPath;

	bool IsOutput() const { return Mode == EClingParameterMode::Output; }
	bool IsMutable() const { return IsOutput() || Mode == EClingParameterMode::InOut; }
	FString Declaration(bool bNative) const;
};

struct CLINGRUNTIME_API FClingMethodSignature
{
	FString Name;
	FString Type;
	TArray<FClingMethodParameter> Parameters;
	bool bConst = false;
	bool bPure = false;
	FString Category;

	bool HasReturn() const { return Type != TEXT("void"); }
	bool IsLegacy() const;
	FString Declaration(bool bNative = false) const;
	static FClingMethodSignature Legacy(const FString& Name);
};

/** An immutable snapshot of the public native interface used to compile an
 *  include. Resolving the target's current code belongs to each invocation. */
struct CLINGRUNTIME_API FClingMethodInterface
{
	FString Type;
	FString AssetPath;
	FString Includes;
	TArray<TPair<FString, FString>> Fields;
	TArray<FClingMethodSignature> Methods;
	FString Header(bool bForEditor) const;
};

#endif
