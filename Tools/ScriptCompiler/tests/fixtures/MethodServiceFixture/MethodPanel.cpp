#include "CoreTypes.h"

template<int32 N> int32 PanelAdd(int32 X) { return X + N; }

struct FFixturePanel
{
    int32 First() const { return 10; }
    int32 Second() const { return First() + 1; }
};

int32 ReadPanel() { return FFixturePanel{}.Second(); }
