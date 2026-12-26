#pragma once
#include "ClingFileScriptWorkspace.h"
#if WITH_EDITOR && PLATFORM_WINDOWS
#include "UObject/UObjectBase.h"

class FJsonObject;
namespace ClingFileScripts::Migration
{
/** Plan one closed set of affected definitions before touching the UE registry. */
struct FPlan
{
	FNativeBatch Batch;
	FString Rejection;
	TArray<const FClassRegistrationInfo*> OldClasses;
	TArray<const FStructRegistrationInfo*> OldStructs;
	bool Prepare(const FJsonObject& Result, const FReflection& Definitions);
	bool CanMigrate(FString& Reason) const;
	UPackage* Package() const;
	bool Install(void* Handle, UPackage* OwnerPackage, bool bApply) const;
	bool Contains(const FString& Path) const;
};

void Remember(const FJsonObject& Result, const FReflection& Definitions, void* Handle);
}
#endif
