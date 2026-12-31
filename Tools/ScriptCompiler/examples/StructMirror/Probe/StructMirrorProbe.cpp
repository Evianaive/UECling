#include "StructMirrorProbe.h"
#include "Game/UI/DamageView.h"
#include "Game/Shared/Packet.h"
#include "Rules/DamageRules.h"

int32 UStructMirrorProbe::Evaluate() const
{
    FSharedPacket Packet;
    Packet.Items.Add(FUIDamageView{});
    const FCombatDamage Hit = ApplyRules(Packet);
    return Hit.Amount;
}

FCombatDamage UStructMirrorProbe::EchoDamage(const FCombatDamage& Value) const
{
    FCombatDamage Result = Value;
    Result.Amount++;
    return Result;
}
