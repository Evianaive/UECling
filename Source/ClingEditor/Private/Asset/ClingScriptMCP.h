// Copyright 2026 Evianaive
// SPDX-License-Identifier: Apache-2.0

#pragma once

class UClingScriptBlueprint;

namespace ClingScriptMCP
{
#if PLATFORM_WINDOWS
	void Startup();
	void Shutdown();
	bool IsCompiling(const UClingScriptBlueprint& BP);
#else
	inline void Startup() {}
	inline void Shutdown() {}
	inline bool IsCompiling(const UClingScriptBlueprint&) { return false; }
#endif
}
