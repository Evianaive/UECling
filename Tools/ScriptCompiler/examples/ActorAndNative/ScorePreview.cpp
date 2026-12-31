#include "ScoreLedger.h"
#include "ScoreRules.hpp"

int32 FScoreLedger::Preview(int32 Points)
{
    return ScoreRules::Bonus(ScoreRules::Scale(Points));
}
