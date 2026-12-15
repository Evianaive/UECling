#include "ScoreBoard.h"

int32 UScriptScoreComponent::Credit(int32 Points)
{
    Summary.Total = Ledger.Credit(Points);
    return Summary.Total;
}

AScriptScoreBoard::AScriptScoreBoard()
{
    Score = CreateDefaultSubobject<UScriptScoreComponent>(TEXT("Score"));
}

int32 AScriptScoreBoard::Award(int32 Points)
{
    return Score->Credit(Points);
}

int32 AScriptScoreBoard::Preview(int32 Points) const
{
    return FScoreLedger::Preview(Points);
}
