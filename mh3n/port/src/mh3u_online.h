// The MHGU port's online options on MH3U (mh3u_online.cpp): the health of the large monsters by the number of hunters
// in Port Tanzia's quests (monster_hp_1 .. monster_hp_4, the port's host's values for everyone in it) and the Moga
// village quests' factor there (monster_hp_village), and the small monsters synced (sync_small_monsters). The keys are
// MHGU's, MHXX's and MH4U's. The health doesn't need the code library: the game's own difficulty table is scaled while a
// quest is played, and the host's values travel as a port message over the room; the sync has one hook point. Nothing here runs on an MH4U library (hooks.cpp's InstallMh3u turns it on).
#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct RCtx;
typedef void (*RFunc)(RCtx*);

namespace Port {
class Platform;
}

namespace Port::Mh3uOnline {

/// monster_hp_1 .. monster_hp_4 and monster_hp_village (factors, 0.05 to 20), sync_small_monsters, mh3u_online_trace
/// (research: lines with the monsters' health, flags and places, and the quest's start). False for another key.
bool SetOption(const std::string& key, const std::string& value);
/// A new boot: the options back to their defaults (1.0 each, the village factor 2.0) and nothing remembered.
void Reset();
/// hooks.cpp's InstallMh3u: the platform and where the lines go; the start's lines in `log`.
void Install(Platform* platform, void (*log)(const std::string& line), std::vector<std::string>& lines);
/// The hook point on the monsters' receive 0x002dbc8c(net, sender, message) (r1 the sender's player number, r2 the
/// message: + 4 the monster's network id): a small monster's message dropped on its master's game and from a player in
/// another area (sync_small_monsters), else the game's.
void EmReceive(RCtx* ctx, RFunc original);
/// The hook point on the counter's list of a level 0x00614bbc (r1 the list): with Moga's quests shown (village_in_hub,
/// L / R at the counter), made of Moga's quests of that level as Moga's counter makes it; else the game's.
void ListBuild(RCtx* ctx, RFunc original);
/// Once a game frame (mh3u_qol.cpp's Frame): the host's values sent or taken, the table scaled as a quest starts and
/// put back after it, the research trace.
void Frame(RCtx* ctx);

}  // namespace Port::Mh3uOnline
