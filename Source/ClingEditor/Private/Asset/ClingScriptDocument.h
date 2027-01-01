#pragma once

#include "CoreMinimal.h"
#include "ClingMethodSignature.h"
#include "Asset/ClingPropertySpecifiers.h"
#include "Asset/ClingScriptDelegate.h"

class UClingScriptBlueprint;
struct FBPVariableDescription;
struct FClingMethodSource;

/**
 * The text is authoritative. A member is a range into that exact text, not a
 * pretty-printed replacement. Only the declaration envelope is restricted.
 * Function bodies are opaque C++ and are checked by the external compiler.
 */
struct FClingScriptDocument
{
	struct FMember : FClingMethodSignature
	{
		bool bMethod = false;
		bool bCppField = false;
		FClingPropertySpecifiers Property;
		// Resolved in the declaring document's import scope, also for unpublished fields.
		FEdGraphPinType FieldPin;
		int32 Begin = 0;
		int32 End = 0;
		int32 Line = 1;
		int32 DeclarationLine = 1;
		int32 DeclarationOffset = 0;
		int32 DeclarationEnd = 0;
		int32 SpecifiersEnd = 0;
		int32 SignatureBegin = 0;
		int32 SignatureEnd = 0;
		bool bHasInitializer = false;

		FString Signature() const;
	};

	FString Text;
	FString Includes;
	FString DeclaredName;
	// Optional early import for the Worker. Never written to the editable document.
	FString ModulePrefix;
	bool bAbstract = false;
	bool bBlueprintable = false;
	FName Placement;
	FString DisplayName;
	FString ToolTip;
	TMap<FString, FString> Imports;
	// The owner and its script ancestors never need an explicit include.
	TSet<FString> LocalClassPaths;
	TArray<FClingScriptDelegate> Delegates;
	int32 DelegateInsertAt = 0;
	const FClingScriptDelegate* FindDelegate(const FString& Type) const;
	TArray<FMember> Members;
	int32 InsertAt = 0;
	int32 ParentBegin = 0;
	int32 ParentEnd = 0;

	const FMember* Find(const FString& Name) const;
	const FMember* AtLine(int32 Line) const;
	FString Content(const FMember& Member) const;
	FString Replace(const FMember& Member, const FString& NewContent) const;
	FString WithoutInitializer(const FMember& Field) const;
	FString WithoutMember(const FMember& Member) const;
	FString AppendField(const FString& Type, const FString& Name) const;
	FString AppendMethod(const FString& Signature) const;
	static FString DefaultMethodBody(const FClingMethodSignature& Signature);
	FString WriteMethod(const FMember* Member, const FClingMethodSignature& Signature) const;
	bool HasSignatureComments(const FMember& Member) const;
	FString ReplaceSignature(const FMember& Member, const FString& Signature) const;
	// Called on Apply in the declaration form, never during compilation.
	FString WithTypeIncludes(const FMember& Member) const;

	static bool ComponentFieldsChanged(const UClingScriptBlueprint& Asset);
	static void AppendComponentFields(const UClingScriptBlueprint& Asset, FClingCppClass& Class);
	static FClingCppClass CppClass(const UClingScriptBlueprint& Asset, const FClingScriptDocument& Doc, const UClass* Parent);
	static FString EmptyClass(const UClingScriptBlueprint& Asset);
	static FString BaseName(const UClass* Parent);
	static bool CanOverride(const UClass* Parent, FName Name);
	static bool ParentInterface(const UClass* Parent, FClingMethodInterface& Out, FString& Error);
	static FString EditorParent(const UClass* Parent);
	void RefreshEditorImports() const;
	static FString Read(const UClingScriptBlueprint& Asset);
	static void SetDraft(UClingScriptBlueprint& Asset, const FString& Text);
	static void DiscardDraft(UClingScriptBlueprint& Asset);
	static bool Parse(const UClingScriptBlueprint& Asset, const FString& Text, FClingScriptDocument& Out, FString& Error);
	// With an interactive build, the first call may launch the Worker. After
	// Poll completes, call again to validate the current inputs and publish.
	static bool Compile(UClingScriptBlueprint& Asset, FString& Error, class FClingMethodBuild* Build = nullptr);
	bool PreviewWorker(const UClingScriptBlueprint& Asset, FClingMethodSource& Out, FString& Error) const;
	static FString DescribeAccepted(const UClingScriptBlueprint& Asset);
	static bool Reparent(UClingScriptBlueprint& Asset, UClass* Parent, FString& Error);
	static bool RestoreAccepted(UClingScriptBlueprint& Asset, FString& Error, FClingMethodBuild* Prepared = nullptr);
	// Start preparing an accepted document without publishing or touching drafts.
	static bool BeginAcceptedRestore(UClingScriptBlueprint& Asset, TUniquePtr<FClingMethodBuild>& Build, FString& Error);
	static void BeforePlay(bool bSimulate);
	static void DisconnectUndo();
};
