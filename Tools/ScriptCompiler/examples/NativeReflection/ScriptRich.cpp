#include "ScriptRich.h"

FString UScriptRich::Describe(const FString& Prefix, int32 Amount, bool bDouble, int32& OutValue) const
{
    OutValue = Amount * (bDouble ? 2 : 1) + 7;
    return Prefix + Title + FString::FromInt(OutValue);
}

void UScriptRich::Assign(UObject* Object, const TArray<int32>& Values)
{
    Target = Object;
    Total = 0;
    for (const int32 Value : Values) Total += Value;
    Changed.Broadcast(Title);
}

FClingScore UScriptRich::MakeScore(FName Name, int32 Count)
{
    FClingScore Score;
    Score.Label = Name.ToString();
    Score.Count = Count;
    return Score;
}

bool UScriptRich::Enabled_Implementation() const
{
    return bEnabled;
}
