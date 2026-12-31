#include "ScoreLedger.h"
#include "ScoreRules.hpp"

int32 FScoreLedger::Credit(int32 Points)
{
    History.Add(ScoreRules::Bonus(ScoreRules::Scale(Points)));
    int32 Total = 0;
    for (const int32 Value : History)
    {
        Total += Value;
    }
    return Total;
}
