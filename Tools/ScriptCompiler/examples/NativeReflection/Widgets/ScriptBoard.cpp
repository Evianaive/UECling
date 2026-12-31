#include "ScriptBoard.h"

int32 UScriptBoard::RefreshScore()
{
    int32 Value = 0;
    Display.Label = Describe(TEXT("board-"), 4, true, Value);
    Display.Count = Value;
    return Display.Count;
}
