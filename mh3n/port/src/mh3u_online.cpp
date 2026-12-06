// The MHGU port's online options on MH3U: the health of the large monsters by the number of hunters in Port Tanzia's
// quests, with the port's host's values for everyone in it (MHGU's runtime/hle/hpscale.c, MH4U's port/src/online.cpp),
// and the factor of a Moga village quest played there (monster_hp_village, MHGU's HubHP). MH3U USA v1.0's addresses.
//
// The game. A large monster's health is set up by 0x0083d9a0 (a monster's set-up) and 0x0084c824(monster, base): its
// maximum (the status block's + 0x7fc; the block is the unit's + 0xd60) is the base times the first float of the row
// 0x00842578(monster, 0) gives: [sEnemy + 0x138c] is the difficulty tables' list, [0x00c394a0] in the code's data, whose
// one table is 0x00c384a0 (128 rows of 8 floats, the health first, as MH4U's), the row the status block's + 0x828 (+
// 0x829 and + 0x82a for the other columns, whose callers read floats 1 to 3); then, for a quest whose flags (+ 0x1e0 of
// its data) have 0x100000 or 0x10, times 0.55. 0x00842578's other callers with column 0 are the same set-up and a debug
// print. So while a quest is played every row's health float is that times the factor, and put back after.
//
// The factor: monster_hp_<n> for the n hunters of the quest, and for a Moga quest (number under 10000; Port Tanzia's are
// 11101 and up, events 60000 and up) started from Port Tanzia monster_hp_village first. Moga quests in Moga keep the
// game's. The table is scaled when the quest's area is on top of sArea's stack (aQuest, aQuestArea), before its
// monsters are made, and put back once a town is on top again.
//
// The hunters: sPlayer's units (+ 0x20, 8 slots). In a quest there is one for each hunter on it (two hunters, 2; the
// same port's hunter who stayed in the Tavern has none there); in Port Tanzia's Tavern there are 4 whoever is in it. So
// the count is taken when the quest's area comes up and watched for its first seconds: if it is another (the units of
// the quest made after its area), the table is scaled again and the large monsters already made get the new factor.
//
// Multiplayer: every console sets its monsters up itself; the port's host (the local wireless's host: the console whose
// player made the port, "Multi > Tavern") sends its values every 2 s as a port message (platform.h), and each guest uses
// them while it is in that port.
//
// Small monsters synced (sync_small_monsters, on as MHGU's and MHXX's). The game syncs its large monsters: a monster's
// status block (the unit's + 0xd60) has its network id (+ 0x1c, u16; small ones 32 and up), flags (+ 0x8c: 1 large, 8
// synced), its master's player number (+ 0xf1) and whether this console is it (+ 0xef); the master's game runs it and
// sends its actions (0x002dc3e8, only with 8), the others replay what arrives (the monsters' receive 0x002dbc8c(net,
// sender, message): the monster found by the id at + 4, then by the kind at + 3). Small monsters never get 8, and each
// console is their master (0x0083a2cc: + 0xf1 its own number), so each player sees them elsewhere. Here, per area of the
// map, one player is their master (the first one there: claims over the room's port messages, as MHGU's emsync.c and
// MH4U's online.cpp): its game marks the area's small monsters synced and its own, the others' synced and the master's,
// so their copies replay what it sends; alone in an area, as the game made them. The hook point on the monsters'
// receive drops a small monster's message on its master's game and from a player in another area.
#include "mh3u_online.h"

#include "hooks.h"
#include "mh3u.h"
#include "platform.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <string>
#include <vector>
#include <fmt/format.h>

extern "C" {
#include "recomp.h"
}

namespace Port::Mh3uOnline {

namespace {

constexpr u32 DIFFICULTY_LIST = 0x00c394a0;  // the difficulty tables*: [0] the one table (0x00c384a0)
constexpr u32 SGAME = 0x00c3b978;            // sGame*: + 0x44 (s32) the quest chosen and played
constexpr u32 SGAME_QUEST = 0x44;
constexpr u32 SQUEST = 0x00c409d0;           // sQuest*: its quest block at [+0xaf98]
constexpr u32 SENEMY = 0x00c1bff8;           // sEnemy*: 32 monster slots at +0x14
constexpr u32 SPLAYER = 0x00c40738;          // sPlayer*: the hunters' units, 8 slots at +0x20
constexpr u32 SAREA = 0x00ca8910;            // sArea*: +0x3818 the areas in use, +0x3820 their cArea*
constexpr u32 FN_MONSTER_PLACE = 0x00853fb4; // (out*, unit): the place the Target Cam turns to (x, y, z, 0)
constexpr u32 FN_MONSTER_BASE = 0x0084d3d0;  // (unit): its data, the base health first (s32; 0x0083da70)
constexpr u32 AREA_COUNT = 0x3818, AREA_STACK = 0x3820, AREA_SLOTS = 8;
constexpr u32 ENEMY_SLOTS = 0x14, ENEMY_SLOT_COUNT = 32, UNIT_KIND = 0x04;
constexpr u32 SPLAYER_UNITS = 0x20, PLAYER_COUNT = 8;
constexpr u32 MONSTER_KIND = 0xd63;          // u8 (the status block's + 3)
constexpr u32 MONSTER_AREA = 0xe3b;          // u8 (+ 0xdb)
constexpr u32 MONSTER_FLAGS = 0xdec;         // u32 (+ 0x8c): bit 0 a large monster
constexpr u32 MONSTER_HEALTH = 0x1558;       // s32 (+ 0x7f8); + 4 its maximum
constexpr u32 MONSTER_HP_ROW = 0x1588;       // u8 (+ 0x828): its row of the table for the health
constexpr u32 ROW_SIZE = 32, ROWS_MAX = 256;
constexpr float FACTOR_MIN = 0.05f, FACTOR_MAX = 20.0f;
constexpr std::uint32_t MESSAGE_MAGIC = 0x50484d34;  // "4MHP" (MH4U's too; the game byte tells them apart)
constexpr std::uint8_t MESSAGE_VERSION = 1, MESSAGE_GAME = 3;
constexpr std::uint32_t CLAIM_MAGIC = 0x59534d34;  // "4MSY": a small monsters' claim (MH4U's layout, the game byte 3)
constexpr u32 STATUS = 0xd60;              // a monster's status block (in the unit)
constexpr u32 ST_NET_ID = 0x1c;            // u16: the network id (0xffff none)
constexpr u32 ST_FLAGS = 0x8c;             // u32: 1 large, 8 synced
constexpr u32 ST_RUNS_HERE = 0xef;         // u8: 1 this console is its master
constexpr u32 ST_MASTER = 0xf1;            // s8: its master's player number
constexpr u32 F_LARGE = 1, F_SYNCED = 8;
constexpr u32 SGAME_PLAYER = 0x2b;         // s8: this console's player number (the receive's sender)
constexpr u32 HUNTER_STATE = 0xd5c;        // a hunter's state block*: + 0x56 its area of the map (mh3u_qol.cpp)
constexpr u32 HUNTER_AREA = 0x56;
constexpr double STABLE_S = 0.7, CLAIM_STALE_S = 2.5;
// Moga's quests at Port Tanzia's counter
constexpr u32 SGAME_PORT = 0x41;           // u8: 1 in Port Tanzia (0x0058e194), 0 in Moga: the quests' lists follow it
constexpr u32 SLOBBY = 0x00c406c0;         // sLobby*: + 0x6248 the counter's list (+ 0x12 the level, + 0x18 how many)
constexpr u32 LOBBY_LIST = 0x6248, LIST_LEVEL = 0x12, LIST_COUNT = 0x18, LIST_QUESTS = 0x1a;
// (the block's + 0 u8: 1 the levels, 3 a level's list; + 1 u8: 1 a quest's card over it; + 0x2c the page shown, + 0x2e
// how many; + 0x1ac the page to go to, 0xff none: the list's step (0x005d7798) makes that page 8 frames later, as the
// D-pad's left and right do)
constexpr u32 LIST_SCREEN = 0x0, LIST_CARD = 0x1, LIST_PAGE = 0x2c, LIST_GO_PAGE = 0x1ac;
constexpr u32 SAPPPAD = 0x00c1bcb0;        // sAppPad*: + 0xdc the buttons pressed this frame (L 0x8, R 0x80)
constexpr u32 PAD_PRESSED = 0xdc, PAD_L = 0x8, PAD_R = 0x80;
constexpr double SEND_EVERY_S = 2.0;
constexpr u32 WATCH_FRAMES = 300;  // (the quest's first 5 s: the hunters' count settled)

enum Place { OTHER, MOGA, PORT, QUEST, FREE_HUNT };
struct AreaClass {
    u32 vtable;
    Place place;
};
constexpr AreaClass AREAS[] = {
    {0x00b6892c, MOGA},  {0x00b54fb4, MOGA},  {0x00b51248, MOGA},      {0x00b52f00, MOGA},       // aVillage*
    {0x00b67d10, PORT},  {0x00b51210, PORT},  {0x00b52ec8, PORT},      {0x00b63b90, PORT},       // aHarbor*, aLobby
    {0x00b63bc8, QUEST}, {0x00b4cd3c, QUEST}, {0x00b4cd04, FREE_HUNT}, {0x00b54f7c, FREE_HUNT}};  // aQuest(Area), aFreeQuest*

struct Settings {
    std::array<float, 4> hp{1.0f, 1.0f, 1.0f, 1.0f};
    float village = 2.0f;
    bool operator==(const Settings& o) const { return hp == o.hp && village == o.village; }
};

struct State {
    Settings own, host;
    bool have_host = false;
    int trace = 0;
    Platform* platform = nullptr;
    void (*log)(const std::string&) = nullptr;
    u32 table = 0;
    std::vector<u32> original, written;
    float factor = 1.0f;
    Place last_town = OTHER, was = OTHER;
    s32 quest_done = 0;  // the quest the table was set for at its area's start (0: none yet)
    int hunters = 0;     // the count the table was scaled for (0: none)
    u32 watch = 0;       // frames still watched for another count
    bool village_quest = false;
    double last_send = -1e9;
    u32 frames = 0;
    // the small monsters' sync
    bool sync_small = true;
    int area = -1;            // this console's area while it takes part (-1: not)
    bool master = false;      // master of the area's small monsters
    bool claiming = false;    // our claim (kept while we stay in the area)
    int sync_state = -1;      // 0 alone (the game's way), 1 runs them, 2 follows (the last said)
    int me = -1;
    double sync_last = 0, claim_sent_at = 0;
    int sent_area = -2, sent_claim = -1;
    struct SlotArea {
        int stable = -1, cand = -1;
        double since = 0;
    };
    std::array<SlotArea, 4> slot_areas{};
    struct Claim {
        double at = -1e9;
        int area = -1;
        bool claim = false;
    };
    std::array<Claim, 4> claims{};
    // Moga's quests at the counter
    bool village_in_hub = true;
    bool view_moga = false;
    bool remake = false;  // (village_view set: the list shown made again)
};
State st;

void Log(const std::string& line) {
    if (st.log != nullptr) st.log(line);
}

bool IsOn(const std::string& v) {
    return v == "1" || v == "true" || v == "on" || v == "yes";
}

float AsFloat(u32 v) {
    float f;
    std::memcpy(&f, &v, sizeof f);
    return f;
}

u32 AsWord(float f) {
    u32 v;
    std::memcpy(&v, &f, sizeof v);
    return v;
}

bool HeapPointer(u32 p) {
    return (p & 3) == 0 && ((p >= 0x08000000 && p < 0x10000000) || (p >= 0x14000000 && p < 0x1c000000));
}

bool DataPointer(u32 p) {
    return (p & 3) == 0 && ((p >= 0x00100000 && p < 0x01000000) || HeapPointer(p));
}

bool SaneFactor(float f) {
    return std::isfinite(f) && f >= FACTOR_MIN && f <= FACTOR_MAX;
}

u32 CallGame(RCtx* ctx, u32 function, std::initializer_list<u32> args) {
    u32 regs[16];
    std::memcpy(regs, ctx->r, sizeof regs);
    const u32 flags[4] = {ctx->fn, ctx->fz, ctx->fc, ctx->fv};
    const u32 expect_next = ctx->expect_next;
    ctx->expect_next = 0;
    int i = 0;
    for (const u32 a : args) ctx->r[i++] = a;
    ctx->r[14] = function;
    rc_call(ctx, function);
    const u32 result = ctx->r[0];
    std::memcpy(ctx->r, regs, sizeof regs);
    ctx->fn = flags[0], ctx->fz = flags[1], ctx->fc = flags[2], ctx->fv = flags[3];
    ctx->expect_next = expect_next;
    return result;
}

/// The place of the topmost area of sArea's stack that is a known one.
Place CurrentPlace(RCtx* ctx) {
    const u32 area = rd32(ctx, SAREA);
    if (!HeapPointer(area)) return OTHER;
    const u32 count = std::min<u32>(rd32(ctx, area + AREA_COUNT), AREA_SLOTS);
    for (u32 i = count; i-- > 0;) {
        const u32 a = rd32(ctx, area + AREA_STACK + 4 * i);
        if (!HeapPointer(a)) continue;
        const u32 vtable = rd32(ctx, a);
        for (const AreaClass& c : AREAS) {
            if (c.vtable == vtable) return c.place;
        }
    }
    return OTHER;
}

const Settings& Effective() {
    return st.have_host ? st.host : st.own;
}

// ── The table (as MH4U's online.cpp)

std::vector<u32> ReadHealthFloats(RCtx* ctx, u32 table) {
    std::vector<u32> out;
    for (u32 r = 0; r < ROWS_MAX; ++r) {
        // (a row is 8 factors, each from 0 to 100 and the health's and attack's at least 0.01: the data after the table
        // isn't, and a pointer read as a float is a tiny number)
        bool row = true;
        for (u32 c = 0; c < 8 && row; ++c) {
            const float f = AsFloat(rd32(ctx, table + r * ROW_SIZE + 4 * c));
            row = std::isfinite(f) && f >= (c < 2 ? 0.01f : 0.0f) && f <= 100.0f;
        }
        if (!row) break;
        out.push_back(rd32(ctx, table + r * ROW_SIZE));
    }
    return out;
}

void Restore(RCtx* ctx, const char* why) {
    if (st.table == 0 || st.written.empty()) return;
    u32 back = 0;
    for (std::size_t r = 0; r < st.written.size(); ++r) {
        const u32 a = st.table + static_cast<u32>(r) * ROW_SIZE;
        if (rd32(ctx, a) == st.written[r]) {
            wr32(ctx, a, st.original[r]);
            ++back;
        }
    }
    if (why != nullptr) Log(fmt::format("monster health: the game's again ({}; {} rows put back)", why, back));
    st.written.clear();
    st.factor = 1.0f;
}

bool Apply(RCtx* ctx, float factor) {
    const u32 table = rd32(ctx, DIFFICULTY_LIST);
    if (!DataPointer(table)) return false;
    if (table != st.table) {
        Restore(ctx, nullptr);
        st.table = table;
        st.written.clear();
    }
    if (!st.written.empty()) Restore(ctx, nullptr);
    st.original = ReadHealthFloats(ctx, table);
    if (st.original.empty()) return false;
    st.factor = factor;
    if (factor == 1.0f) return true;
    st.written.resize(st.original.size());
    for (std::size_t r = 0; r < st.original.size(); ++r) {
        st.written[r] = AsWord(AsFloat(st.original[r]) * factor);
        wr32(ctx, table + static_cast<u32>(r) * ROW_SIZE, st.written[r]);
    }
    return true;
}

/// How many hunters play the quest whose area is up: sPlayer's units (0 if none yet).
int Hunters(RCtx* ctx) {
    const u32 sp = rd32(ctx, SPLAYER);
    if (!HeapPointer(sp)) return 0;
    int n = 0;
    for (u32 i = 0; i < PLAYER_COUNT; ++i) n += HeapPointer(rd32(ctx, sp + SPLAYER_UNITS + 4 * i)) ? 1 : 0;
    return n;
}

float FactorFor(int hunters, bool village) {
    const Settings& s = Effective();
    return s.hp[static_cast<std::size_t>(std::clamp(hunters, 1, 4) - 1)] * (village ? s.village : 1.0f);
}

/// The large monsters already made: their health and maximum times `ratio`. Returns how many.
int RescaleLarge(RCtx* ctx, float ratio) {
    const u32 sen = rd32(ctx, SENEMY);
    if (!HeapPointer(sen)) return 0;
    int done = 0;
    for (u32 k = 0; k < ENEMY_SLOT_COUNT; ++k) {
        const u32 unit = rd32(ctx, sen + ENEMY_SLOTS + 4 * k);
        if (!HeapPointer(unit)) continue;
        const u32 kind = rd32(ctx, unit + UNIT_KIND) & 7;
        if (kind == 0 || kind > 2 || (rd32(ctx, unit + MONSTER_FLAGS) & 1) == 0) continue;
        for (const u32 at : {MONSTER_HEALTH, MONSTER_HEALTH + 4}) {
            const s32 v = static_cast<s32>(rd32(ctx, unit + at));
            if (v > 0) wr32(ctx, unit + at, static_cast<u32>(std::max(1, static_cast<int>(std::lround(v * ratio)))));
        }
        ++done;
    }
    return done;
}

// ── The host's message (MH4U's layout, the game byte 3)

std::vector<std::uint8_t> Encode(const Settings& s) {
    std::vector<std::uint8_t> m(28, 0);
    std::memcpy(m.data(), &MESSAGE_MAGIC, 4);
    m[4] = MESSAGE_VERSION;
    m[5] = MESSAGE_GAME;
    for (int i = 0; i < 4; ++i) std::memcpy(m.data() + 8 + 4 * i, &s.hp[static_cast<std::size_t>(i)], 4);
    std::memcpy(m.data() + 24, &s.village, 4);
    return m;
}

bool Decode(const std::vector<std::uint8_t>& m, Settings* out) {
    std::uint32_t magic = 0;
    if (m.size() < 28) return false;
    std::memcpy(&magic, m.data(), 4);
    if (magic != MESSAGE_MAGIC || m[4] < 1 || m[5] != MESSAGE_GAME) return false;
    Settings s;
    for (int i = 0; i < 4; ++i) std::memcpy(&s.hp[static_cast<std::size_t>(i)], m.data() + 8 + 4 * i, 4);
    std::memcpy(&s.village, m.data() + 24, 4);
    for (const float f : s.hp) {
        if (!SaneFactor(f)) return false;
    }
    if (!SaneFactor(s.village)) return false;
    *out = s;
    return true;
}

void Messages() {
    if (st.platform == nullptr) return;
    const int role = st.platform->LocalWirelessRole();
    if (role == 1) {
        const double now = st.platform->GameSeconds();
        if (now - st.last_send >= SEND_EVERY_S || now < st.last_send) {
            st.last_send = now;
            st.platform->SendHostMessage(Encode(st.own));
        }
    }
    std::vector<std::uint8_t> m;
    if (role == 2 && st.platform->TakeHostMessage(&m, MESSAGE_MAGIC)) {
        Settings s;
        if (Decode(m, &s) && (!st.have_host || !(s == st.host))) {
            Log(fmt::format("monster health: the port's host's values apply: x{:.2f} / {:.2f} / {:.2f} / {:.2f} for 1-4 "
                            "hunters, Moga quests x{:.2f} first",
                            s.hp[0], s.hp[1], s.hp[2], s.hp[3], s.village));
            st.host = s;
            st.have_host = true;
        }
    }
    if (role != 2 && st.have_host) {
        st.have_host = false;
        Log("monster health: out of the port: this console's own values again");
    }
}

// ── The small monsters' sync

double NowS() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

/// The unit's status block if it is a small monster with a network id, else 0.
u32 SmallStatus(RCtx* ctx, u32 unit) {
    if (!HeapPointer(unit)) return 0;
    const u32 kind = rd32(ctx, unit + UNIT_KIND) & 7;
    if (kind == 0 || kind > 2) return 0;
    const u32 status = unit + STATUS;
    if (rd8(ctx, status) == 0 || (rd32(ctx, status + ST_FLAGS) & F_LARGE) != 0) return 0;
    return rd16(ctx, status + ST_NET_ID) != 0xffff ? status : 0;
}

void MarkSmall(RCtx* ctx, u32 status, int state, int master_slot) {
    const u32 flags = rd32(ctx, status + ST_FLAGS);
    const u32 want = state == 0 ? flags & ~F_SYNCED : flags | F_SYNCED;
    if (want != flags) wr32(ctx, status + ST_FLAGS, want);
    const u8 runs = state == 2 ? 0 : 1;
    if (rd8(ctx, status + ST_RUNS_HERE) != runs) wr8(ctx, status + ST_RUNS_HERE, runs);
    const u8 master = static_cast<u8>(state == 2 ? master_slot : st.me);
    if (rd8(ctx, status + ST_MASTER) != master) wr8(ctx, status + ST_MASTER, master);
}

void ForEachSmall(RCtx* ctx, int state, int master_slot) {
    const u32 sen = rd32(ctx, SENEMY);
    for (u32 k = 0; HeapPointer(sen) && k < ENEMY_SLOT_COUNT; ++k) {
        if (const u32 status = SmallStatus(ctx, rd32(ctx, sen + ENEMY_SLOTS + 4 * k))) MarkSmall(ctx, status, state, master_slot);
    }
}

void ClaimsIn() {
    std::vector<std::pair<std::array<std::uint8_t, 6>, std::vector<std::uint8_t>>> in;
    st.platform->TakePortMessages(&in);
    const std::array<std::uint8_t, 6> host = st.platform->LocalWirelessHost();
    for (const auto& [from, m] : in) {
        std::uint32_t magic = 0;
        if (m.size() < 16) continue;
        std::memcpy(&magic, m.data(), 4);
        // (magic, version, game, the sender's player number, area, claim, its network's host: another group's are left)
        if (magic != CLAIM_MAGIC || m[4] < 1 || m[5] != MESSAGE_GAME || m[6] > 3 ||
            std::memcmp(m.data() + 10, host.data(), 6) != 0) {
            continue;
        }
        st.claims[m[6]] = {NowS(), m[7] == 0xff ? -1 : static_cast<int>(m[7]), m[8] != 0};
    }
}

void SendClaim(int me, int area, bool claim) {
    std::vector<std::uint8_t> m(16, 0);
    std::memcpy(m.data(), &CLAIM_MAGIC, 4);
    m[4] = 1, m[5] = MESSAGE_GAME, m[6] = static_cast<std::uint8_t>(me);
    m[7] = static_cast<std::uint8_t>(area < 0 ? 0xff : area), m[8] = claim ? 1 : 0;
    const std::array<std::uint8_t, 6> host = st.platform->LocalWirelessHost();
    std::memcpy(m.data() + 10, host.data(), 6);
    st.platform->SendHostMessage(m);
}

/// Once a frame (at most every 33 ms): every hunter's area (debounced 0.7 s), who runs this area's small monsters, and
/// their marks.
void SyncFrame(RCtx* ctx, bool in_quest) {
    const double now = NowS();
    if (now - st.sync_last < 0.033 && now >= st.sync_last) return;
    st.sync_last = now;
    const bool online = st.platform != nullptr && st.platform->LocalWirelessRole() != 0;
    if (st.platform != nullptr) ClaimsIn();
    if (!st.sync_small || !online || !in_quest) {
        if (st.area >= 0 && in_quest && st.sync_state > 0) {
            ForEachSmall(ctx, 0, st.me);  // (turned off in a quest: back to the game's own way)
            Log("small monsters: as the game runs them again");
        }
        st.area = -1, st.claiming = st.master = false, st.sync_state = -1, st.sent_area = -2, st.sent_claim = -1;
        return;
    }
    const u32 game = rd32(ctx, SGAME), sp = rd32(ctx, SPLAYER);
    const int me = HeapPointer(game) ? static_cast<s8>(rd8(ctx, game + SGAME_PLAYER)) : -1;
    if (me < 0 || me > 3 || !HeapPointer(sp)) return;  // (keep the last state: a passing glitch)
    st.me = me;
    for (int i = 0; i < 4; ++i) {
        const u32 unit = rd32(ctx, sp + SPLAYER_UNITS + 4 * static_cast<u32>(i));
        const u32 state = HeapPointer(unit) ? rd32(ctx, unit + HUNTER_STATE) : 0;
        const int v = HeapPointer(state) ? rd8(ctx, state + HUNTER_AREA) : -1;
        State::SlotArea& a = st.slot_areas[static_cast<std::size_t>(i)];
        if (v == a.stable) {
            a.cand = v;
        } else if (v != a.cand) {
            a.cand = v, a.since = now;
        } else if (now - a.since >= STABLE_S) {
            a.stable = v;
        }
    }
    const int area = st.slot_areas[static_cast<std::size_t>(me)].stable;
    const bool in_area = area >= 0 && area < 0x40;
    if (area != st.area) st.claiming = false;  // (a new area: claims start over)
    int here = 0, master_slot = -1;
    bool lower_claim = false;
    for (int i = 0; i < 4; ++i) {
        if (!in_area || st.slot_areas[static_cast<std::size_t>(i)].stable != area) continue;
        ++here;
        const State::Claim& c = st.claims[static_cast<std::size_t>(i)];
        if (i != me && c.claim && c.area == area && now - c.at < CLAIM_STALE_S) {
            if (master_slot < 0) master_slot = i;
            if (i < me) lower_claim = true;
        }
    }
    if (st.claiming && lower_claim) st.claiming = false;  // (arrived together: the lower player number keeps it)
    if (!st.claiming && master_slot < 0 && in_area) st.claiming = true;  // nobody runs this area: we do
    if (st.claiming != (st.sent_claim == 1) || area != st.sent_area || now - st.claim_sent_at > 0.5) {
        SendClaim(me, area, st.claiming);
        st.sent_area = area, st.sent_claim = st.claiming, st.claim_sent_at = now;
    }
    st.area = area, st.master = st.claiming;
    const int state = here <= 1 || !in_area ? 0 : st.master ? 1 : master_slot >= 0 ? 2 : 0;
    if (state != st.sync_state) {
        Log(fmt::format("small monsters: player {}, area {}, {} hunter(s) here: {}", me, area, here,
                        state == 0 ? "local (as the game runs them)"
                        : state == 1 ? "run here, sent to the others"
                                     : fmt::format("follow player {}", master_slot)));
        st.sync_state = state;
    }
    ForEachSmall(ctx, state, master_slot);
}

// ── Research

void Trace(RCtx* ctx, Place place, s32 quest) {
    // (a line a second by the PC's clock, its milliseconds in the line: two consoles' lines of one moment pair up)
    static long long last_s = 0;
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::system_clock::now().time_since_epoch()).count();
    if (ms / 1000 == last_s) return;
    last_s = ms / 1000;
    const u32 sen = rd32(ctx, SENEMY), sp = rd32(ctx, SPLAYER);
    int players = 0;
    for (u32 i = 0; HeapPointer(sp) && i < PLAYER_COUNT; ++i) players += HeapPointer(rd32(ctx, sp + SPLAYER_UNITS + 4 * i));
    Log(fmt::format("mh3u_online_trace t{} n{}: place {}, quest {}, role {}, players {}, table x{:.2f}, hunters' areas {} {} "
                    "{} {}, sync state {} (area {}, master {})",
                    ms, st.frames, static_cast<int>(place), quest, st.platform ? st.platform->LocalWirelessRole() : -1,
                    players, st.factor, st.slot_areas[0].stable, st.slot_areas[1].stable, st.slot_areas[2].stable,
                    st.slot_areas[3].stable, st.sync_state, st.area, st.master));
    if (place != QUEST || !HeapPointer(sen)) return;
    for (u32 k = 0; k < ENEMY_SLOT_COUNT; ++k) {
        const u32 unit = rd32(ctx, sen + ENEMY_SLOTS + 4 * k);
        if (!HeapPointer(unit) || (rd32(ctx, unit + UNIT_KIND) & 7) == 0 || (rd32(ctx, unit + UNIT_KIND) & 7) > 2) continue;
        float c[3] = {};
        const u32 sp_reg = ctx->r[13];
        const u32 out = (sp_reg - 0x100) & ~7u;
        ctx->r[13] = out;
        CallGame(ctx, FN_MONSTER_PLACE, {out, unit});
        ctx->r[13] = sp_reg;
        for (u32 i = 0; i < 3; ++i) c[i] = AsFloat(rd32(ctx, out + 4 * i));
        // (a large one: its base health, 0x0084d3d0(unit)'s first word, and its row's health factor as the game has it)
        std::string game;
        if (rd32(ctx, unit + MONSTER_FLAGS) & 1) {
            const u32 bases = CallGame(ctx, FN_MONSTER_BASE, {unit});
            const u32 rows = rd32(ctx, DIFFICULTY_LIST);
            const u32 row = rd8(ctx, unit + MONSTER_HP_ROW);
            if (DataPointer(bases) && DataPointer(rows)) {
                const int base = static_cast<s32>(rd32(ctx, bases));
                float f = AsFloat(rd32(ctx, rows + row * ROW_SIZE));
                if (row < st.written.size() && rd32(ctx, rows + row * ROW_SIZE) == st.written[row]) f = AsFloat(st.original[row]);
                game = fmt::format(" (base {} x row {:.2f} = {} as the game makes it, x{:.2f} = {})", base, f,
                                   static_cast<int>(f * static_cast<float>(base)), st.factor,
                                   static_cast<int>(f * st.factor * static_cast<float>(base)));
            }
        }
        Log(fmt::format("mh3u_online_trace t{} n{} slot {} {} id {} flags {:08x} runs {} master {} kind {} area {} health "
                        "{}/{} row {} at {:.0f} {:.0f} {:.0f}{}",
                        ms, st.frames, k, (rd32(ctx, unit + MONSTER_FLAGS) & 1) ? "large" : "small",
                        rd16(ctx, unit + STATUS + ST_NET_ID), rd32(ctx, unit + STATUS + ST_FLAGS),
                        rd8(ctx, unit + STATUS + ST_RUNS_HERE), static_cast<s8>(rd8(ctx, unit + STATUS + ST_MASTER)),
                        rd8(ctx, unit + MONSTER_KIND),
                        rd8(ctx, unit + MONSTER_AREA), static_cast<s32>(rd32(ctx, unit + MONSTER_HEALTH)),
                        static_cast<s32>(rd32(ctx, unit + MONSTER_HEALTH + 4)), rd8(ctx, unit + MONSTER_HP_ROW), c[0], c[1],
                        c[2], game));
    }
}

void DumpRegion(RCtx* ctx, const std::string& name, u32 address, u32 size) {
    if (st.platform == nullptr || !DataPointer(address)) return;
    std::vector<char> bytes(size);
    for (u32 i = 0; i < size; i += 4) {
        const u32 v = rd32(ctx, address + i);
        std::memcpy(bytes.data() + i, &v, std::min<u32>(4, size - i));
    }
    std::ofstream out(st.platform->UserDir() + name, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    Log(fmt::format("mh3u_online_trace: {} ({:08x}, {} bytes)", name, address, size));
}

}  // namespace

bool SetOption(const std::string& key, const std::string& value) {
    auto factor = [&](float* to) {
        const float f = std::strtof(value.c_str(), nullptr);
        *to = SaneFactor(f) ? f : std::clamp(std::isfinite(f) ? f : 1.0f, FACTOR_MIN, FACTOR_MAX);
    };
    if (key.size() == 12 && key.compare(0, 11, "monster_hp_") == 0 && key[11] >= '1' && key[11] <= '4') {
        factor(&st.own.hp[static_cast<std::size_t>(key[11] - '1')]);
    } else if (key == "monster_hp_village") {
        factor(&st.own.village);
    } else if (key == "village_in_hub") {
        st.village_in_hub = !(value == "0" || value == "off" || value == "false" || value == "no");
        if (!st.village_in_hub) st.view_moga = false;
        return true;
    } else if (key == "village_view") {  // (tests: "moga" or "port", as L / R at the counter)
        st.view_moga = value == "moga" || value == "village" || IsOn(value);
        st.remake = true;
        return true;
    } else if (key == "sync_small_monsters") {
        st.sync_small = !(value == "0" || value == "off" || value == "false" || value == "no");
        return true;
    } else if (key == "mh3u_online_trace") {
        st.trace = value == "dump" ? 2 : IsOn(value) ? 1 : 0;
    } else {
        return false;
    }
    st.last_send = -1e9;
    return true;
}

void EmReceive(RCtx* ctx, RFunc original) {
    if (st.area >= 0 && st.sync_state > 0) {
        const u32 sen = rd32(ctx, SENEMY);
        const u16 id = rd16(ctx, ctx->r[2] + 4);
        for (u32 k = 0; HeapPointer(sen) && id != 0xffff && k < ENEMY_SLOT_COUNT; ++k) {
            const u32 status = SmallStatus(ctx, rd32(ctx, sen + ENEMY_SLOTS + 4 * k));
            if (status == 0 || rd16(ctx, status + ST_NET_ID) != id) continue;
            const int sender = static_cast<int>(ctx->r[1]);
            if (st.master || sender < 0 || sender > 3 ||
                st.slot_areas[static_cast<std::size_t>(sender)].stable != st.area) {
                if (st.trace >= 2) Log(fmt::format("small monsters: a message from player {} dropped", sender));
                rc_hook_return(ctx);
                return;
            }
            break;
        }
    }
    original(ctx);
}

void ListBuild(RCtx* ctx, RFunc original) {
    // (0x00614bbc(?, list, page, ?): the counter's list of a level, a page of 8, from sQuest's lists of the port's or
    // Moga's quests as sGame + 0x41 says (0x00632650 how many, 0x0062b63c which, the save's unlocks of that town): with
    // Moga's shown, it is made as Moga's counter makes it)
    const u32 game = rd32(ctx, SGAME);
    const bool moga = st.village_in_hub && st.view_moga && HeapPointer(game) && rd8(ctx, game + SGAME_PORT) == 1;
    if (!moga) {
        original(ctx);
        return;
    }
    const u32 list = ctx->r[1];
    wr8(ctx, game + SGAME_PORT, 0);
    original(ctx);
    wr8(ctx, game + SGAME_PORT, 1);
    if (HeapPointer(list)) {
        const u16 n = rd16(ctx, list + LIST_COUNT);
        Log(fmt::format("Moga quests: the counter's level {} list made of Moga's: {} on this page{}", rd16(ctx, list + LIST_LEVEL) + 1,
                        n, n ? fmt::format(", the first {}", rd16(ctx, list + LIST_QUESTS)) : std::string()));
    }
}

void Reset() {
    Platform* platform = st.platform;
    void (*log)(const std::string&) = st.log;
    st = State{};
    st.platform = platform;
    st.log = log;
}

void Install(Platform* platform, void (*log)(const std::string& line), std::vector<std::string>& lines) {
    st.platform = platform;
    st.log = log;
    const Settings& s = st.own;
    if (!(s == Settings{})) {
        lines.push_back(fmt::format("monster health in Port Tanzia's quests: x{:.2f} / {:.2f} / {:.2f} / {:.2f} for 1-4 "
                                    "hunters, Moga quests there x{:.2f} first",
                                    s.hp[0], s.hp[1], s.hp[2], s.hp[3], s.village));
    }
}

void Frame(RCtx* ctx) {
    ++st.frames;
    Messages();
    const u32 game = rd32(ctx, SGAME);
    Place place = CurrentPlace(ctx);
    // (a town: Port Tanzia or Moga by sGame + 0x41, which the game's own lists follow; the solo port's Tavern is an
    // aVillageSquare as Moga's square is)
    if ((place == MOGA || place == PORT) && HeapPointer(game)) place = rd8(ctx, game + SGAME_PORT) == 1 ? PORT : MOGA;
    const s32 quest = HeapPointer(game) ? static_cast<s32>(rd32(ctx, game + SGAME_QUEST)) : 0;
    if (place == MOGA || place == PORT) {
        st.last_town = place;
        st.quest_done = 0;
        st.hunters = 0;
        st.watch = 0;
        if (!st.written.empty()) Restore(ctx, "back in town");
    }
    if (place == QUEST && st.watch > 0) {
        --st.watch;
        const int n = Hunters(ctx);
        if (n >= 1 && n <= 4 && n != st.hunters) {
            // the quest's units came after its area: the right factor, for the table and the monsters made since
            const float before = st.factor, f = FactorFor(n, st.village_quest);
            if (Apply(ctx, f)) {
                const int moved = before > 0.0f ? RescaleLarge(ctx, f / before) : 0;
                Log(fmt::format("monster health: quest {}, {} hunter(s) after all: large monsters x{:.2f} ({} made "
                                "already, {} frames in)",
                                st.quest_done, n, f, moved, WATCH_FRAMES - st.watch));
            }
            st.hunters = n;
        }
    }
    if (place == QUEST && st.was != QUEST && quest > 0 && quest != st.quest_done) {
        // a quest's area came up: its monsters are made after this
        st.quest_done = quest;
        const bool village = quest < 10000;  // (Moga's: 0xxxx; Port Tanzia's 11101 and up, events 60000 and up)
        const bool port = st.last_town == PORT;
        const int counted = Hunters(ctx);
        const int n = counted >= 1 && counted <= 4 ? counted : 1;  // (none yet, or the Tavern's 4 still: the watch)
        const float f = village && !port ? 1.0f : FactorFor(n, village);
        st.watch = 0;
        if (village && !port) {
            Restore(ctx, nullptr);
            Log(fmt::format("monster health: quest {} is Moga's: the game's", quest));
        } else if (!Apply(ctx, f)) {
            Log(fmt::format("monster health: quest {}: the difficulty table isn't where it should be, the game's", quest));
        } else {
            st.hunters = counted;
            st.village_quest = village;
            st.watch = WATCH_FRAMES;
            Log(fmt::format("monster health: quest {}, {} hunter(s): large monsters x{:.2f}{}{} ({} rows)", quest, counted, f,
                            village ? " (a Moga quest in Port Tanzia)" : "", st.have_host ? " (the port's host's values)" : "",
                            st.original.size()));
        }
        if (st.trace == 2) {
            const std::string tag = fmt::format("mh3u_online_qs_{}_n{}", quest, st.frames);
            DumpRegion(ctx, tag + "_game.bin", game, 0x1000);
            DumpRegion(ctx, tag + "_quest.bin", rd32(ctx, SQUEST), 0x10000);
        }
    }
    st.was = place;
    if (place == PORT && st.village_in_hub) {
        // L or R on a level's list at the counter (the receptionist's talk with the touch screen's list over the talk
        // box; not on its card, where the cursor's quest is taken, nor on the levels, where nothing would show it: L and R
        // do nothing there in the game, the D-pad changes the rank's tab)
        // switches between the port's quests and Moga's: the list made again from its first page by the game's own page
        // change, and the next levels' lists the same until the hunter leaves the port
        const u32 pad = rd32(ctx, SAPPPAD);
        const u32 pressed = HeapPointer(pad) ? rd32(ctx, pad + PAD_PRESSED) : 0;
        const u32 lobby = rd32(ctx, SLOBBY);
        const u32 list = HeapPointer(lobby) ? lobby + LOBBY_LIST : 0;
        if ((pressed & (PAD_L | PAD_R)) || st.remake) {
            const Hooks::GameState gs = Mh3u::State();
            const bool shown = list != 0 && gs.touch_menu == 1 && gs.touch_menu_place == 4 && rd8(ctx, list + LIST_SCREEN) == 3 &&
                               rd8(ctx, list + LIST_CARD) == 0;
            if (shown) {
                if (!st.remake) st.view_moga = !st.view_moga;
                // (the list's names are drawn again only for another page than the one shown: from the first page, the
                // shown one is made the second for those frames)
                if (rd16(ctx, list + LIST_PAGE) == 0) wr16(ctx, list + LIST_PAGE, 1);
                wr16(ctx, list + LIST_GO_PAGE, 0);
                Log(fmt::format("Moga quests: the counter shows {} quests", st.view_moga ? "Moga's" : "the port's"));
            }
            st.remake = false;
        }
    } else if (place != PORT && place != OTHER && st.view_moga) {
        st.view_moga = false;  // (out of the port: its own quests the next time)
    }
    SyncFrame(ctx, place == QUEST);
    if (st.trace != 0) Trace(ctx, place, quest);
}

}  // namespace Port::Mh3uOnline
