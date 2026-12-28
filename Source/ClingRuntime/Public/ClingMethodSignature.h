#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR

/** Exact source for Session.Process. Offsets point into Code, never into a DLL. */
struct FClingMethodSource
{
	FString Code;
	TArray<FString> Types, NativeTypes;
	TMap<FString, int32> BodyOffsets;
	TArray<FName> DispatchNames;
	bool bClassLookup = false;
};

// The same declaration is consumed by the document editor, K2 graph builder,
// Worker and call site. Type names here are canonical C++ spellings.
enum class EClingParameterMode : uint8
{
	Value,
	ConstReference,
	Output,
	InOut
};

// Keep spelling, order and the difference between a bare flag and an empty string.
struct FClingFunctionMeta
{
	FString Key;
	FString Value;
	bool bFlag = false;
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
	TArray<FClingFunctionMeta> Metadata;

	bool IsOutput() const { return Mode == EClingParameterMode::Output; }
	bool IsMutable() const { return IsOutput() || Mode == EClingParameterMode::InOut; }
	FString Declaration(bool bNative, bool bIncludeMetadata = true) const;
};

struct CLINGRUNTIME_API FClingMethodSignature
{
	FString Name;
	FString Type;
	TArray<FClingMethodParameter> Parameters;
	bool bConst = false;
	bool bPure = false;
	bool bOverride = false;
	FString Category;
	TArray<FClingFunctionMeta> Metadata;
	bool bCallInEditor = false;
	bool bExec = false;
	bool bAuthorityOnly = false;
	bool bCosmetic = false;

	// Unannotated member functions are C++ declarations. The compiler owns their
	// parameter types and they never become K2 graphs or UFunction call frames.
	FString CppSignature;
	bool bCppPeer = false;
	bool HasCallFrame() const { return !IsCppOnly() || bCppPeer; }
	bool IsCppOnly() const { return !CppSignature.IsEmpty(); }
	FString FunctionMacro(bool bWrap = false, const FString& Indent = FString()) const;
	const FClingFunctionMeta* FindMeta(const TCHAR* Key) const;

	bool HasReturn() const { return Type != TEXT("void"); }
	bool IsLegacy() const;
	FString ForwardingBody(int32 Slot, const TCHAR* Receiver) const;
	FString Declaration(bool bNative = false, bool bIncludeMetadata = true) const;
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
	// Project a complete inherited API without moving property storage or
	// function implementations into a child. Own members use AssetPath.
	TMap<FName, FString> InheritedOwners;
	enum class EView : uint8 { Peer, ReadBase, WriteBase, EditorBase };
	FString Header(bool bForEditor, EView View = EView::Peer, bool bClassLookup = false) const;
};

#endif
