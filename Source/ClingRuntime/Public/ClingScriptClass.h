// Copyright ClingDev. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "CppInterOp/CppInterOp.h"
#include "UObject/Class.h"
#include "ClingScriptClass.generated.h"

/**
 * UClass subclass for Clang-compiled C++ script classes.
 *
 * Architectural design:
 * - Directly inherits UClass (like UVerseClass, URigVMMemoryStorageGeneratorClass)
 * - NOT based on UBlueprintGeneratedClass — bypasses Kismet entirely
 * - Uses CppInterOp (via Cling/Clang-REPL) as its "compiler"
 * - Each UClingScriptClass owns a dedicated CppInterOp interpreter instance,
 *   avoiding ODR violations and ensuring JIT binary lifetime matches the UClass
 *
 * Lifecycle:
 *   1. CreateClass(Outer, Name, Parent, Source)  — factory entry point
 *   2. FClingRuntimeModule::StartNewInterp()     — fresh interpreter per class
 *   3. Interpreter.Process(Source)               — JIT-compile C++
 *   4. Interpreter.GetScope() + GetDatamembers()  — reflect class structure
 *   5. AddCppProperty / FField::FLinkedListBuilder — create UE properties
 *   6. Interpreter.SizeOf() → PropertiesSize      — cover non-UProperty layout
 *   7. Bind() + StaticLink(true) + GetDefaultObject() — finalize
 *
 * Pattern references:
 *   - Optimus: UOptimusValueContainerGeneratorClass (NewObject + AddCppProperty)
 *   - RigVM:   URigVMMemoryStorageGeneratorClass (CreateStorageClass factory + PurgeClass)
 *   - Verse:   UVerseClass (ConstructUClassHelper + post-new lambda)
 *   - Python:  UPythonGeneratedClass (Builder pattern + type registry)
 */
UCLASS()
class CLINGRUNTIME_API UClingScriptClass : public UClass
{
	GENERATED_BODY()

public:
	UClingScriptClass() = default;

	//~ =======================================================================
	//~ Static Factory — Main Entry Point
	//~ =======================================================================

	/**
	 * Create a new UClingScriptClass from C++ source code.
	 *
	 * @param Outer         The owning package (typically GetTransientPackage() or the asset package).
	 * @param ClassName     The desired UE class name.
	 * @param ParentClass   The C++ parent class (must be a native UClass).
	 * @param CppSourceCode The C++ source code to compile and reflect.
	 * @return The newly created class, or nullptr on failure.
	 */
	static UClingScriptClass* CreateClass(
		UObject* Outer,
		const FString& ClassName,
		UClass* ParentClass,
		const FString& CppSourceCode);

	//~ =======================================================================
	//~ Instance Construction
	//~ =======================================================================

	/** Static constructor — called for every instance of this class. */
	static void StaticConstructor(const FObjectInitializer& ObjectInitializer);

	//~ =======================================================================
	//~ UObject Interface
	//~ =======================================================================

	virtual bool IsAsset() const override { return false; }
	virtual void BeginDestroy() override;

	//~ =======================================================================
	//~ UClass Interface
	//~ =======================================================================

	virtual bool CanCreateAssetOfClass() const override { return false; }

	//~ =======================================================================
	//~ UStruct Interface
	//~ =======================================================================

	virtual void Link(FArchive& Ar, bool bRelinkExistingProperties) override;

	//~ =======================================================================
	//~ UField Interface
	//~ =======================================================================

	virtual const TCHAR* GetPrefixCPP() const override;

	//~ =======================================================================
	//~ Public Data — C++ Script Metadata
	//~ =======================================================================

	/** The C++ source code used to generate this class. */
	UPROPERTY()
	FString SourceCode;

	/** The C++ class name (as extracted from the source code). May differ from UE name. */
	UPROPERTY()
	FString CppClassName;

	/** The original C++ parent scope name. Used for recompilation / reinstancing. */
	UPROPERTY()
	FString CppParentClassName;

	/** Hash of the source code at compile time. Used to detect changes. */
	UPROPERTY()
	uint32 SourceCodeHash = 0;

	/**
	 * The CppInterOp interpreter instance that owns the JIT-compiled binary
	 * for this class. Each UClingScriptClass gets its own interpreter to avoid
	 * ODR violations and to ensure the binary outlives the UClass.
	 * When the class is garbage-collected, this interpreter (and its JIT code)
	 * is destroyed.
	 */
	CppImpl::CppInterpWrapper Interpreter;

protected:
	//~ =======================================================================
	//~ Internal Compilation Helpers
	//~ =======================================================================

	/** JIT-compile C++ source and return the class scope. */
	Cpp::TCppScope_t CompileSource(const FString& CppSourceCode);

	/** Extract the C++ class name from source code via regex. */
	static FString FindCppClassName(const FString& CppSourceCode);

	/** Add UE properties mirroring the C++ datamembers of a compiled class. */
	bool AddPropertiesFromCpp(Cpp::TCppScope_t ClassScope);

	/** Add UE functions mirroring the C++ methods of a compiled class. */
	bool AddFunctionsFromCpp(Cpp::TCppScope_t ClassScope);

	/** Map a CppInterOp type to the corresponding UE FProperty. */
	static FProperty* CreatePropertyFromCppType(
		Cpp::TCppScope_t VarScope,
		UObject* Outer,
		FName Name,
		int32 Offset);

	/** Finalize the class: Bind, StaticLink, CDO creation. */
	void FinalizeClass();
};
