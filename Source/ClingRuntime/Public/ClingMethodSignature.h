#pragma once

#include "CoreMinimal.h"

#if WITH_EDITOR

// A real script subobject has the same field order in its own TU, in derived
// classes and in every importing TU. Metadata only, never an object adapter.
struct FClingCppField
{
	FString Name;
	FString Type;
	bool bReflected = true;
	FString Initializer;
	// Non-empty only for a slot Kismet creates from an SCS node.
	FString ComponentClassPath;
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
	// A native vtable slot belongs to the declaring class. bOverride above
	// is reserved for K2 overrides, which have a completely different ABI.
	bool bCppVirtual = false;
	bool bCppOverride = false;
	bool bCppFinal = false;
	bool bCppNoexcept = false;

	// Only the script constraints actually used by this reflected signature.
	// A class value travels by value, never through the borrowed UObject* path.
	// Keep the declaring asset's path across K2 regeneration, not a stale UClass*.
	TMap<FString, FString> ScriptClassPaths;
	FString VirtualDeclaration(const FString& FunctionName) const;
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

struct CLINGRUNTIME_API FClingCppClass
{
	// K2 names a dispatcher signature after the field, not the C++ delegate type.
	static constexpr const TCHAR* DelegateTypeKey = TEXT("UEClingDelegateType");
	FString Type;
	FString Base;
	FString BaseHeader;
	FString ComponentIncludes;
	FString NativePath;
	FString AssetPath;
	int32 ParentTail = 0;
	TArray<FClingCppField> Fields;
	// Never flatten this into the most derived script interface. The order
	// and declaring class must match in the owner, derived classes and peers.
	TArray<FClingMethodSignature> Virtuals;
	FString DelegateDeclarations;
	// Dispatchers have argument layouts but no exported method body.
	TArray<FClingMethodSignature> DispatcherFrames;
	FString BeginClass(bool bEditor, bool bScriptBase, int32 MaskStart) const;
};

/** Exact source for Session.Process. Offsets point into Code, never into a DLL. */
struct FClingMethodSource
{
	FString Code;
	// The literal include prefix of the class, its bases and imported peers.
	// Only this part of the translation unit participates in module discovery.
	FString NativeIncludes;
	TArray<FClingCppClass> Classes;
	TArray<FString> Types, NativeTypes;
	TMap<FString, int32> BodyOffsets;
	TArray<FName> DispatchNames;
	FString CacheOwner;
	TSharedPtr<struct FClingScriptEdit> Edit;
	bool bRestoreAccepted = false;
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
	// Ordered from the first script class above the native base to this class.
	TArray<FClingCppClass> Classes;
	enum class EView : uint8 { Peer, EditorBase };
	FString Header(bool bForEditor, EView View = EView::Peer) const;
};

#endif
