// Test-only header. The module probe compiles, but only a real consumer
// using FClingTextOnly can discover that its definition is missing.
#pragma once
#if defined(__clang__)
#if !__building_module(UESBPClingWidgetLab)
struct FClingTextOnly { static int Value() { return 72; } };
#endif
#endif
