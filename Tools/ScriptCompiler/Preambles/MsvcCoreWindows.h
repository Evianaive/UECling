// Win64 Core built by MSVC has no Windows:: wrapper exports. Mirror only
// MinimalWindowsApi's native linkage branch, leaving the rest of Core under
// Clang (including CoreTypes and its transitive compiler selection).
#pragma once
#include "CoreTypes.h"
#pragma push_macro("__clang__")
#undef __clang__
#include "Microsoft/MinimalWindowsApi.h"
#pragma pop_macro("__clang__")
