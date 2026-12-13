// A file Worker warms the Clang frontend with the resolved native module map.
// Never force declarations before user macros or emit a header's static
// initializers in an abandoned translation unit. Import PCMs in source order.
#pragma once
