#pragma once

#include "Containers/Map.h"
#include "Templates/UnrealTemplate.h"
#include "UObject/NameTypes.h"

class CLINGRUNTIME_API FPtrRegistry
{
public:
	static void* Get(const FName& Name);
	template<typename T, typename TStr>
	static T* Get(TStr&& Str)
	{
		const FName Key(Forward<TStr>(Str));
		return static_cast<T*>(Get(Key));
	}
	
	static void Register(const FName& Name, void* Ptr);
	template<typename T, typename TStr>
	static void Register(TStr&& Name, T* Ptr)
	{
		// A const key and void pointer select the non-template overload.
		const FName Key(Forward<TStr>(Name));
		Register(Key, static_cast<void*>(Ptr));
	}
private:
	static TMap<FName, void*> PtrMap;
};
