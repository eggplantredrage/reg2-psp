// Bots for the offline multiplayer game: players the host makes in its own session (port DirectPlay's AddBot), whose
// inputs the game takes from here each tick instead of waiting for them over the network.
#pragma once

#include "types.hpp"

struct Network_PlayerInputs;

namespace PortBots
{
// The players that are bots, by their DirectPlay ids, as the lobby adds and removes them.
void Add(u32 dpid);
void Remove(u32 dpid);
void Clear();
int Count();
u32 Id(int i);
// The session's slots (NetPlay's mN2.mPlayers, the game's players) that are bots.
u32 SlotMask();
// Each tick, before the game waits for the others' inputs: the bots' inputs written in for this tick, with the
// local player's random number for the sync check. Returns their slots, not to be waited for.
u32 FillInputs(Network_PlayerInputs* pInputs, u32 localSlot);
// How hard they play: 0 easy, 1 normal, 2 hard.
void SetSkill(int skill);
int Skill();
} // namespace PortBots
