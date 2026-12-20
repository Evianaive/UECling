#pragma once
struct FCombatDamage;
struct FSharedPacket;

FCombatDamage ApplyRules(const FSharedPacket& Packet);
