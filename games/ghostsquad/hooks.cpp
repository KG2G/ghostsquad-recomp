// Ghost Squad: hooks into lifted guest functions (config/hooks.txt) and per-vblank game patches.
// Game options, cheats, outputs; developer tools (RAM poke / watch / dump, game debug prints).
#include <algorithm>
#include <iterator>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "gsq/helpers.h"
#include "gsq/memory.h"
#include "gsq/recomp.h"
#include "game_state.h"
#include "kernel/ps.h"
#include "scheduler.h"
#include "platform.h"
#include "log.h"
#include "io/cards.h"
#include "io/input.h"
#include "io/jvs.h"
#include "det.h"
#include "io/outputs.h"
#include "gpu/gl_backend.h"

namespace gsq {

void request_scene_skip() {}

std::atomic<unsigned long> g_vblanks{0};
std::atomic<unsigned long> g_gun_kick_vb[2];  // a player's last shot (the first-person gun's kick, gun_matrix)  // per_vblank calls (for logs)

// ---- The players (RAM map; see also game_state.cpp).
// 0x465A20 + p*0x1AC: player record. +0x08 state byte (0 not playing, 2 playing, 8 continue), +0x20 / +0x22 life
// at the start / maximum (words, from the LIFE setting: 25 per step), +0x24 damage taken (word), +0x30 score,
// +0xF4 the player object: +0xB8 life now, +0xC0 maximum.
// Weapons: task 3's data (task list from 0x451030: id at +0 and +4, data at +0x10, next at +0x38) + p*0x650 + 0x18:
// +0x20 the weapon in hand, +0x24 the weapons (0x24 each): +0 its parameters (table 0x244000, 0x64 each; +4 the
// magazine size, +0x54 shots per trigger pull: 4 automatic), +0x0C rounds in the magazine.
// fn_0009c9a0(p, damage): a hit (life -= damage, damage taken += damage).
namespace {
constexpr uint32_t kPlayers = 0x465A20, kPlayerStride = 0x1AC;
constexpr int kMaxPlayers = 2;

bool ram_addr(uint32_t a) { return a >= 0x1000 && a < 0x08000000; }
int player_state(int p) { return rd<uint8_t>(kPlayers + uint32_t(p) * kPlayerStride + 0x08); }
uint32_t player_object(int p) {
    const uint32_t o = rd<uint32_t>(kPlayers + uint32_t(p) * kPlayerStride + 0xF4);
    return ram_addr(o) ? o : 0;
}
// Each player's weapons in task 3's data: 0x650 bytes (from + 0x18: two weapon blocks of 0x31C; the first is the gun
// in hand).
constexpr uint32_t kWeaponsStride = 0x650;
uint32_t task_data(uint32_t id) {
    for (uint32_t t = 0x451030, n = 0; ram_addr(t) && n < 512; t = rd<uint32_t>(t + 0x38), ++n)
        if (rd<uint32_t>(t) == id && rd<uint32_t>(t + 4) == id) return rd<uint32_t>(t + 0x10);
    return 0;
}
// The weapon in player p's hands (0 when none).
uint32_t player_weapon(int p) {
    const uint32_t d = task_data(3);
    if (!ram_addr(d)) return 0;
    const uint32_t b = d + uint32_t(p) * kWeaponsStride + 0x18, w = rd<uint32_t>(b + 0x20);
    return w >= b + 0x24 && w < b + 0x31C && ram_addr(rd<uint32_t>(w)) ? w : 0;
}
}  // namespace

bool player_in_game(int p) { return p >= 0 && p < kMaxPlayers && (player_state(p) == 2 || player_state(p) == 8); }
// The game's flow state (0x458460; names at 0x28fee0): 2 GameInstruction, 3 GameCard, 7 GameStageSelect, 12 GameStart
// (loading), 14 GameLoop (playing).
bool gameplay_active() { return rd<int32_t>(0x458460) == 14; }
// The gun blocks (0x4584D8 + gun * 0x1A0): +0x14 / +0x18 the aim from the picture's centre (y up).
bool game_aim(int p, float& x, float& y) {
    if (p < 0 || p >= kMaxPlayers) return false;
    const uint32_t blk = 0x4584D8 + uint32_t(p) * 0x1A0;
    x = 320.0f + float(rd<int32_t>(blk + 0x14));
    y = 240.0f - float(rd<int32_t>(blk + 0x18));
    return true;
}

namespace {
std::vector<uint32_t> hex_list(const char* env) {
    std::vector<uint32_t> v;
    if (const char* e = std::getenv(env))
        for (const char* p = e; *p;) {
            char* end;
            v.push_back(uint32_t(std::strtoul(p, &end, 16)));
            p = *end ? end + 1 : end;
        }
    return v;
}
}  // namespace

// The launcher's game options, written over the game's own settings every vblank (they apply while playing; the
// test menu still shows -- and keeps -- its own values when those options are left at "Test menu selection").
//   0x447258: the game settings (test menu GAME ASSIGNMENTS): +0 difficulty (0 easy, 1 normal, 2 hard), +1 lives,
//             +2 attract mode sound (0/1), +4 language (0 Japanese, 1 English), +5 calibration, +0x0B cabinet type,
//             +0x0C reaction, +0x0D card.
//   0x4472D8 / 0x4B9E80: the system's coin settings (+7: free play), the second the copy the credit code reads.
void apply_game_options() {
    struct Opt { const char* env; uint32_t addr; int lo, hi; };
    static const Opt kOpts[] = {
        {"GSQUAD_DIFFICULTY", 0x447258, 0, 2}, {"GSQUAD_LIFE", 0x447259, 1, 7},
        {"GSQUAD_ADVERTISE_SOUND", 0x44725A, 0, 1}, {"GSQUAD_REGION", 0x44725C, 0, 1}, {"GSQUAD_CALIBRATION", 0x44725D, 0, 1}, {"GSQUAD_IC_CARDS", 0x447265, 0, 1},
    };
    static int values[std::size(kOpts)];
    static const bool parsed = [] {
        for (size_t i = 0; i < std::size(kOpts); ++i) {
            const char* e = std::getenv(kOpts[i].env);
            values[i] = e && *e >= '0' && *e <= '9' ? std::clamp(std::atoi(e), kOpts[i].lo, kOpts[i].hi) : -1;  // (-1: "menu")
        }
        return true;
    }();
    (void)parsed;
    for (size_t i = 0; i < std::size(kOpts); ++i)
        if (values[i] >= 0 && rd<uint8_t>(kOpts[i].addr) != values[i]) wr<uint8_t>(kOpts[i].addr, uint8_t(values[i]));
    static const bool freeplay = std::getenv("GSQUAD_FREEPLAY") && !std::strcmp(std::getenv("GSQUAD_FREEPLAY"), "1");
    if (freeplay) {
        if (rd<uint8_t>(0x4472DF) != 1) wr<uint8_t>(0x4472DF, 1);
        if (rd<uint8_t>(0x4B9E87) != 1) wr<uint8_t>(0x4B9E87, 1);
    }
}

namespace {
int cheat_setting(const char* env) {
    const char* e = std::getenv(env);
    return e ? std::atoi(e) : 0;
}

// Outputs for recoil / force-feedback tools (io/outputs.h), from the game's own data each vblank: a shot is the
// magazine going down with the same weapon in hand; a hit, fn_0009c9a0 (hooked). Pulses stay on a few vblanks; a
// shot while one is on turns it off for one vblank first, so every shot is its own pulse.
struct OutPlayer {
    uint32_t weapon = 0;
    int mag = -1;
    int recoil = 0, damaged = 0;  // vblanks left on
    bool recoil_again = false, hit = false;
    bool fired = false;  // a shot from a slot not in hand whose rounds infinite ammo put back (restore_fired)
};
OutPlayer g_out[kMaxPlayers];
int pulse_vblanks(const char* env, int def_ms) {
    const char* e = std::getenv(env);
    const int ms = e && std::atoi(e) > 0 ? std::atoi(e) : def_ms;
    return std::clamp(int(std::lround(ms * 60.0 / 1000.0)), 1, 600);
}

void game_outputs() {
    namespace o = io::outputs;
    static const int kRecoilVblanks = pulse_vblanks("GSQUAD_RECOIL_MS", 50), kDamageVblanks = pulse_vblanks("GSQUAD_DAMAGE_MS", 250);
    static const bool trace = std::getenv("GSQUAD_TRACE_OUTPUTS") != nullptr;
    for (int p = 0; p < kMaxPlayers; ++p) {
        OutPlayer& s = g_out[p];
        const auto id = [p](o::Id p1) { return o::Id(p1 + p); };  // P1_x, P2_x are next to each other
        const bool playing = player_state(p) == 2;
        const uint32_t w = playing ? player_weapon(p) : 0, obj = playing ? player_object(p) : 0;
        const int mag = w ? std::max(rd<int32_t>(w + 0x0C), 0) : 0;
        const int life = obj ? std::max(rd<int32_t>(obj + 0xB8), 0) : 0;
        const bool shot = (w && w == s.weapon && s.mag >= 0 && mag < s.mag && s.mag - mag <= 3) || s.fired;
        s.fired = false;
        const bool hit = s.hit;
        s.hit = false;
        s.weapon = w;
        if (shot) {
            if (s.recoil > 0) s.recoil_again = true, s.recoil = 0;
            else s.recoil = kRecoilVblanks;
        } else if (s.recoil > 0) --s.recoil;
        else if (s.recoil_again) s.recoil_again = false, s.recoil = kRecoilVblanks;
        if (hit) s.damaged = kDamageVblanks;
        else if (s.damaged > 0) --s.damaged;
        if (shot) io::input::rumble(p, 0.25f, 0.55f, 80);
        if (hit) io::input::rumble(p, 0.9f, 0.6f, 250);
        o::set(id(o::P1_CtmRecoil), s.recoil > 0);
        o::set(id(o::P1_Damaged), s.damaged > 0);
        o::set(id(o::P1_Ammo), mag);
        o::set(id(o::P1_Clip), mag > 0);
        o::set(id(o::P1_Life), life);
        // A button that is both Trigger and Start is only the trigger while the player plays (state 2, the costume /
        // weapon entry included: Start there starts with the defaults) or after a game over (16: Start ends the name
        // entry at once). Joining and continuing (0, 8) keep it.
        const int st = player_state(p);
        io::input::set_shared_start_blocked(p, st == 2 || st == 16);
        // IC cards: player p's card slot is open while the game asks for a card (card manager: task 0x22's data + 8 +
        // p * 0x12A0, flags bit 1; fn_0002c0a0 sets it). The card is in the reader only then (io/cards.h): left in
        // after the slot closes, the game forgets the card (nothing saved at the end).
        const uint32_t cm = task_data(0x22);
        io::cards::set_slot_open(p, ram_addr(cm) && (rd<uint32_t>(cm + 8 + uint32_t(p) * 0x12A0) & 2));
        if (st == 0 || st == 128) io::cards::end_of_game(p);  // (not playing)
        // Turbo fire (cheat_turbo) for the weapons that fire a set number of shots per pull (parameters +0x54: 1
        // handguns / shotguns, 3 bursts; 4 = automatic, fires while held).
        // Not in full auto picked with the shot selector (slot +0x20 = 4, the XM-2119's earned mode: a round every 7
        // vblanks while held, its own count at the block's +0x304..): the trigger works as usual there. The selector's
        // semi-automatic on a burst gun (+0x20 = 1, parameters' +0x54 not 1) takes a pull only 8 vblanks after the
        // last shot and clicks (out-of-ammo sound) on a quicker one (user; seen as an extra voice between shots) ->
        // pulls 8 polls apart there. (+0x20 is not reliable for guns without a selector: only these two are trusted.)
        const int per_pull = w ? rd<int32_t>(rd<uint32_t>(w) + 0x54) : 0;
        const int mode = w ? rd<int32_t>(w + 0x20) : 0;
        io::set_single_shot_weapon(p, per_pull >= 1 && per_pull <= 3 && mode != 4);
        io::set_turbo_period(p, mode == 1 && per_pull != 1 ? 8 : 4);
        // DualSense adaptive triggers (io/input.cpp's effect per weapon type), per weapon (id = (parameters - 0x244000) /
        // 0x64; the game's classes at +0x60: 0 machine pistols, 1 assault rifles, 2 machine guns, 3 handguns, 4 sniper
        // rifles, 5 shotguns, 6 grenade launcher). The XM-2119 and others with a shot selector: semi-automatic (firing
        // mode 1) clicks like a handgun. None where players can't shoot (menus, loading, HOLD YOUR FIRE scenes).
        {
            static constexpr int kTrigById[26] = {
                -1,
                3,      // 1 XM-2119: light, fast buzz
                12,     // 2 M94R machine pistol: lighter, faster
                3, 3, 3,  // 3 MP10, 4 TK1B, 5 CPG7
                2,      // 6 AR4A: rifle rattle
                13,     // 7 TR14 battle rifle: heavier, slower
                2,      // 8 G50
                10, 10,  // 9 SAW24, 10 XMW21: heavy hammering
                7, 7,   // 11 M209, 12 TM9V: handgun click
                5,      // 13 PM6 (6 rounds): magnum break
                7,      // 14 P4512
                5,      // 15 P44M magnum
                7, 7, 7,  // 16 M45R, 17/18 GUARDIAN
                11, 11, 11, 11,  // 19 CAC82, 20 SPR3, 21 SR308, 22 SPR11: sniper -- long pull, hard break
                4, 4,   // 23 M4E, 24 SG112: shotgun
                9,      // 25 ABG1 grenade launcher: stiff, deep
            };
            const uint32_t prm = w ? rd<uint32_t>(w) : 0;
            const int id = prm >= 0x244000 && (prm - 0x244000) % 0x64 == 0 ? int((prm - 0x244000) / 0x64) : -1;
            int type = id >= 0 && id < 26 ? kTrigById[id] : -1;
            if (type >= 0 && (type == 3 || type == 12 || type == 2 || type == 13) && rd<int32_t>(w + 0x20) == 1) type = 7;
            // (the cutscenes before and during a mission -- HOLD YOUR FIRE -- show the game's own cursor, crossed out)
            // (and only once that has lasted half a second: a scene's first frames come before its cursor)
            static int can_shoot[kMaxPlayers] = {};
            if (!gameplay_active() || !player_in_game(p) || gpu::pgraph::glb::game_cursor_shown(p)) can_shoot[p] = 0;
            else if (can_shoot[p] < 30) ++can_shoot[p];
            if (can_shoot[p] < 30) type = -1;
            // Bursts: the firing mode (weapon slot +0x20, the rounds a pull fires: 1 semi-automatic, 2 / 3 a burst --
            // the XM-2119's own mode is 3 -- 4 automatic) -- a rattle stops after the burst's last round, the trigger
            // still held, until it is let go.
            {
                static int shots[kMaxPlayers];
                const int rounds = w ? rd<int32_t>(w + 0x20) : 0;
                const bool rattle = type == 2 || type == 3 || type == 10 || type == 12 || type == 13;
                if (!io::trigger_down(p) || !rattle || rounds < 2 || rounds > 3) shots[p] = 0;
                else if (shot) ++shots[p];
                if (shots[p] >= rounds && rounds >= 2 && rattle) type = -1;
            }
            io::input::trigger_weapon(p, type, mag == 0);
            static int last_type[kMaxPlayers] = {-2, -2};
            if (trace && type != last_type[p]) std::fprintf(stderr, "[outputs] P%d trigger type %d (weapon %d)\n", p + 1, type, id);
            last_type[p] = type;
        }
        if (trace && shot) std::fprintf(stderr, "[outputs] vblank %lu: P%d shot (%d left, mode %d)\n", g_vblanks.load(), p + 1, mag, w ? rd<int32_t>(w + 0x20) : -1);
        if (trace && hit) std::fprintf(stderr, "[outputs] P%d hit (life %d)\n", p + 1, life);
    }
}
// The magazines as the next vblank starts from (after infinite ammo refilled them).
void remember_outputs() {
    for (int p = 0; p < kMaxPlayers; ++p) {
        const uint32_t w = g_out[p].weapon;
        g_out[p].mag = w && w == player_weapon(p) ? rd<int32_t>(w + 0x0C) : -1;
    }
}

// Infinite ammo (setting cheat_ammo): the magazine of the weapon in hand stays full. (Infinite life: the hook on
// fn_0009c9a0.)
void restore_fired();
void cheats() {
    // GSQUAD_TEST_WEAPON=id (testing; ids as in kTrigById, e.g. 23 M4E shotgun): player 1's gun in hand becomes that
    // weapon (its parameters: class, magazine, firing) during play, without a card's weapon choice. The HUD keeps
    // showing the chosen gun's name and picture.
    static const int test_weapon = [] {
        const char* e = std::getenv("GSQUAD_TEST_WEAPON");
        const int v = e ? std::atoi(e) : 0;
        return v >= 1 && v <= 25 ? v : 0;
    }();
    if (test_weapon && player_state(0) == 2) {
        const uint32_t w = player_weapon(0), prm = 0x244000u + uint32_t(test_weapon) * 0x64u;
        if (w && rd<uint32_t>(w) != prm && rd<int32_t>(rd<uint32_t>(w) + 0x60) != 4) {  // (sniper scenes keep their rifle)
            wr<uint32_t>(w, prm);
            wr<int32_t>(w + 0x0C, rd<int32_t>(prm + 4));
            std::fprintf(stderr, "[test] player 1's weapon -> id %d\n", test_weapon);
        }
    }
    static const bool ammo = cheat_setting("GSQUAD_CHEAT_AMMO") != 0;
    if (!ammo) return;
    restore_fired();
    // The earned firing modes' own rounds (full auto: 100 on the XM-2119), at the end of each weapon block (+0x304 ..
    // +0x318; the HUD's number beside the mode pips): one that went down since the last vblank is put back.
    static int32_t last[kMaxPlayers][2][6];
    static bool have[kMaxPlayers] = {};
    const uint32_t d3 = task_data(3);
    for (int p = 0; p < kMaxPlayers; ++p) {
        if (player_state(p) != 2 || !ram_addr(d3)) { have[p] = false; continue; }
        for (int b = 0; b < 2; ++b)
            for (int k = 0; k < 6; ++k) {
                const uint32_t a = d3 + uint32_t(p) * kWeaponsStride + 0x18 + uint32_t(b) * 0x31C + 0x304 + uint32_t(k) * 4;
                const int32_t v = rd<int32_t>(a), was = last[p][b][k];
                if (have[p] && v < was && v >= 0 && was > 0 && was <= 999) wr<int32_t>(a, was);
                else last[p][b][k] = v;
            }
        have[p] = true;
    }
    for (int p = 0; p < kMaxPlayers; ++p) {
        if (player_state(p) != 2) continue;
        const uint32_t w = player_weapon(p);
        if (!w) continue;
        const int size = rd<int32_t>(rd<uint32_t>(w) + 4);
        if (size > 0 && size < 1000 && rd<int32_t>(w + 0x0C) < size) wr<int32_t>(w + 0x0C, size);
    }
}

// fn_0001b850 (eax = a shot): takes the shot's rounds from its weapon slot (shot +0x20) -- 1, 20 for a 999-round
// weapon, none for 1000 -- when it counts (shot +8; the mode's handler can change it first). Infinite ammo: the slot
// and its count before are noted, and each vblank (cheats) a slot that went down is put back -- every weapon slot of the
// players (task 3's data + p * 0x650 + 0x18 .. + 0x650, both blocks): the firing modes and extra weapons too, in hand or not.
struct FiredSlot {
    uint32_t slot;
    int mag, player;
};
FiredSlot g_fired[16];
int g_fired_n = 0;
void shot_fired(Cpu& c) {
    static const bool ammo = cheat_setting("GSQUAD_CHEAT_AMMO") != 0;
    static const bool tr = std::getenv("GSQUAD_TRACE_AMMO") != nullptr;
    if (tr && ram_addr(c.eax)) {
        const uint32_t sl = rd<uint32_t>(c.eax + 0x20), d3 = task_data(3);
        std::fprintf(stderr, "[ammo] shot %08x +8 %d slot %08x mag %d param %08x task3 %08x p1w %08x p2w %08x states %d %d\n", c.eax,
                     rd<int32_t>(c.eax + 8), sl, ram_addr(sl) ? rd<int32_t>(sl + 0x0C) : -1, ram_addr(sl) ? rd<uint32_t>(sl) : 0, d3,
                     player_weapon(0), player_weapon(1), player_state(0), player_state(1));
    }
    if (ram_addr(c.eax))  // (the first-person gun's kick: the player whose weapon it is)
        for (int p = 0; p < 2; ++p)
            if (const uint32_t sl = rd<uint32_t>(c.eax + 0x20); ram_addr(task_data(3)) && sl >= task_data(3) + uint32_t(p) * kWeaponsStride + 0x3C &&
                                                                 sl < task_data(3) + uint32_t(p + 1) * kWeaponsStride)
                g_gun_kick_vb[p].store(g_vblanks.load(std::memory_order_relaxed), std::memory_order_relaxed);
    if (!ammo || !ram_addr(c.eax)) return;
    const uint32_t slot = rd<uint32_t>(c.eax + 0x20), d = task_data(3);
    if (!ram_addr(slot) || !ram_addr(d)) return;
    int player = -1;
    for (int p = 0; p < kMaxPlayers; ++p) {
        const uint32_t b = d + uint32_t(p) * kWeaponsStride;
        if (slot >= b + 0x18 + 0x24 && slot < b + kWeaponsStride) player = p;
    }
    if (player < 0) return;
    for (int i = 0; i < g_fired_n; ++i)
        if (g_fired[i].slot == slot) return;  // (the count before this vblank's first shot is kept)
    if (g_fired_n < int(std::size(g_fired))) g_fired[g_fired_n++] = {slot, rd<int32_t>(slot + 0x0C), player};
}
void restore_fired() {
    for (int i = 0; i < g_fired_n; ++i) {
        const FiredSlot& f = g_fired[i];
        if (rd<int32_t>(f.slot + 0x0C) < f.mag) {
            wr<int32_t>(f.slot + 0x0C, f.mag);
            // (the weapon in hand: game_outputs saw its magazine go down already)
            if (f.slot != player_weapon(f.player)) g_out[f.player].fired = true;
        }
    }
    g_fired_n = 0;
}

// fn_0009c9a0(p, damage): player p is hit. Infinite life (setting cheat_lives): no damage.
void player_hit(Cpu& c) {
    static const bool lives = cheat_setting("GSQUAD_CHEAT_LIVES") != 0;
    const uint32_t p = rd<uint32_t>(c.esp + 4);
    if (p < uint32_t(kMaxPlayers) && rd<int32_t>(c.esp + 8) > 0) g_out[p].hit = true;
    // GSQUAD_TRACE_HITS=1 (testing): each hit's damage and the player's life (now / maximum; the record's start / maximum).
    if (static const bool tr = std::getenv("GSQUAD_TRACE_HITS") != nullptr; tr && p < uint32_t(kMaxPlayers)) {
        const uint32_t rec = kPlayers + p * kPlayerStride, obj = player_object(int(p));
        std::fprintf(stderr, "[hit] vblank %lu: P%u damage %d life %d / %d (start %d max %d, taken %d)\n", g_vblanks.load(), p + 1, rd<int32_t>(c.esp + 8),
                     obj ? rd<int32_t>(obj + 0xB8) : -1, obj ? rd<int32_t>(obj + 0xC0) : -1, rd<int16_t>(rec + 0x20),
                     rd<int16_t>(rec + 0x22), rd<int16_t>(rec + 0x24));
    }
    if (lives) wr<int32_t>(c.esp + 8, 0);
}

// fn_0007f110(mission): the highest level mission select offers for a mission (0 = Lv. 1; byte 0x458494 + mission,
// the higher of the players' card records +0x58 + mission; 3 without a card). All levels (setting cheat_levels):
// 15, Lv. 16 (the game's highest: LV_01..LV_16).
bool mission_max_level(Cpu& c) {
    static const bool all = cheat_setting("GSQUAD_CHEAT_LEVELS") != 0;
    if (!all) return false;
    c.eax = 15;
    c.esp += 4;  // (returned)
    return true;
}

// fn_0002c000(p, buf): copies player p's card record (card manager + 0x50, 0x100 bytes; the manager: task 0x22's data
// + 8 + p * 0x12A0) to buf; 1 when there is one. The weapon choice at entry (fn_00036xxx, the call returning to 0x36e0c)
// offers the weapons in the weapon table 0x20d750 (25 of 0x24: +0 name, +4 weapon id) whose bit (1 << id) is set in
// the record's +0x74 (XM-2119 always); the costume choice (the call returning to 0x362ee), the costumes in the table
// 0x20d558 (14 of 0x24, the same layout, ids 0-15) by the bits in +0x78. All weapons / all costumes (settings
// cheat_weapons / cheat_costumes): there, the copy gets every bit; the record itself (what a card saves) stays as it is.
bool card_record_copy(Cpu& c) {
    static const bool weapons = cheat_setting("GSQUAD_CHEAT_WEAPONS") != 0;
    static const bool costumes = cheat_setting("GSQUAD_CHEAT_COSTUMES") != 0;
    const uint32_t ret = rd<uint32_t>(c.esp);
    uint32_t off, bits;
    if (weapons && ret == 0x36e0c) off = 0x74, bits = 0x03FFFFFEu;
    else if (costumes && ret == 0x362ee) off = 0x78, bits = 0xFFFFu;
    else return false;
    const uint32_t p = rd<uint32_t>(c.esp + 4), buf = rd<uint32_t>(c.esp + 8), m = task_data(0x22);
    c.eax = 0;
    if (ram_addr(m) && p < 2u && ram_addr(buf)) {
        const uint32_t rec = m + 8 + p * 0x12A0 + 0x50;
        for (uint32_t i = 0; i < 0x100; i += 4) wr<uint32_t>(buf + i, rd<uint32_t>(rec + i));
        wr<uint32_t>(buf + off, rd<uint32_t>(buf + off) | bits);
        c.eax = 1;
    }
    c.esp += 4;  // (returned)
    return true;
}
}  // namespace

void gun_pose(int p, uint32_t model, uint32_t src);
extern std::atomic<uint32_t> g_gun_src;
void per_vblank() {
    const unsigned long vb = g_vblanks.fetch_add(1, std::memory_order_relaxed) + 1;
    game::progress_tick(vb);
    apply_game_options();
    if (static const bool tr = std::getenv("GSQUAD_TRACE_GAMESTATE") != nullptr; tr) {
        static int last = -1;
        const int st = rd<int32_t>(0x458460);
        if (st != last) std::fprintf(stderr, "[gamestate] vblank %lu: %d\n", vb, st);
        last = st;
    }
    if (static const bool tr = std::getenv("GSQUAD_TRACE_HITS") != nullptr; tr) {
        static int last_st = -1, last_life = -2;
        const int st = rd<uint8_t>(kPlayers + 8);
        const uint32_t obj = player_object(0);
        const int life = obj ? rd<int32_t>(obj + 0xB8) : -1;
        if (st != last_st || life != last_life)
            std::fprintf(stderr, "[hit] vblank %lu: P1 state %d life %d\n", vb, st, life);
        last_st = st, last_life = life;
    }
    game_outputs();
    cheats();
    remember_outputs();
    // Open files: a line each time a new hundred is passed (a leak shows as a climbing count; at the system's limit,
    // often 1024 for desktop apps, files fail to open and the game crashes).
    if (vb % 60 == 0) {
        static int logged = 0;
        const int n = platform::open_file_count();
        if (n / 100 > logged / 100) {
            std::fprintf(stderr, "[files] %lu: %d open files\n", vb, n);
            logged = n;
        }
    }
    // GSQUAD_DUMP_THREADS=V,V,... (testing): at those vblanks, log what every guest thread is doing.
    if (static const char* dt = std::getenv("GSQUAD_DUMP_THREADS"); dt)
        for (const char* p = dt; *p;) {
            char* end;
            if (std::strtoul(p, &end, 10) == vb)
                std::fprintf(stderr, "[threads] vblank %lu: %s\n%s", vb, sched::describe_lock().c_str(),
                             kernel::ps::dump_threads().c_str());
            p = *end ? end + 1 : end;
        }
    // GSQUAD_TEST_GUN_SHOW=1 (test): player 1's first-person model (player object +0xE0, shown by the reload,
    // fn_0009de60: fn_000c2b70 flag 0x4000 hidden / 0x2000 shown) kept shown.
    if (static const bool gun = std::getenv("GSQUAD_TEST_GUN_SHOW") != nullptr; gun) {
        const uint32_t obj = player_object(0);
        const uint32_t m = ram_addr(obj) ? rd<uint32_t>(obj + 0xE0) : 0;
        if (ram_addr(m)) {
            const uint32_t f = rd<uint32_t>(m);
            if (vb % 60 == 0) std::fprintf(stderr, "[gun] vblank %lu model %08x flags %08x state %u\n", vb, m, f, rd<uint32_t>(obj + 0x1B0));
            wr<uint32_t>(m, (f & ~0x4000u) | 0x2000u);
            const uint32_t src = g_gun_src.load() ? g_gun_src.load() : 0x446190u;
            if (rd<uint32_t>(obj + 0x1B0) == 0 && gameplay_active()) gun_pose(0, m, src);
        }
    }
    // GSQUAD_RAM_POKE=ADDR=VAL@VBLANK[+],... (hex address, decimal value): write a guest byte at that
    // vblank, or every vblank from it with '+'.
    struct Poke { uint32_t addr; uint8_t val; unsigned long from; bool keep; };
    static const std::vector<Poke> pokes = [] {
        std::vector<Poke> v;
        if (const char* e = std::getenv("GSQUAD_RAM_POKE"))
            for (const char* p = e; *p;) {
                char* end;
                Poke k{uint32_t(std::strtoul(p, &end, 16)), 0, 0, false};
                if (*end == '=') k.val = uint8_t(std::strtoul(end + 1, &end, 10));
                if (*end == '@') k.from = std::strtoul(end + 1, &end, 10);
                if (*end == '+') k.keep = true, ++end;
                v.push_back(k);
                p = *end ? end + 1 : end;
            }
        return v;
    }();
    for (const Poke& k : pokes)
        if (vb == k.from || (k.keep && vb > k.from)) wr<uint8_t>(k.addr, k.val);
    // GSQUAD_RAM_WATCH=ADDR,...: log changes of those guest bytes per vblank.
    static const std::vector<uint32_t> watch = hex_list("GSQUAD_RAM_WATCH");
    static std::vector<int> last(watch.size(), -1);
    for (size_t i = 0; i < watch.size(); ++i)
        if (const int b = rd<uint8_t>(watch[i]); b != last[i]) {
            std::fprintf(stderr, "[watch] vblank %lu %#x: %d -> %d\n", vb, watch[i], last[i], b);
            last[i] = b;
        }
    // GSQUAD_RAM_DUMP=N,N,...: guest RAM 0-16 MiB (GSQUAD_RAM_DUMP_MB) at those vblanks -> work/ramdump/N.bin.
    if (const char* dump = std::getenv("GSQUAD_RAM_DUMP"))
        for (const char* p = dump; *p;) {
            char* end;
            if (std::strtoul(p, &end, 10) == vb) {
                std::filesystem::create_directories("work/ramdump");
                if (std::FILE* f = std::fopen(("work/ramdump/" + std::to_string(vb) + ".bin").c_str(), "wb")) {
                    const char* mb = std::getenv("GSQUAD_RAM_DUMP_MB");
                    std::fwrite(host_ptr(0), 1, size_t(mb ? std::atoi(mb) : 16) << 20, f);
                    std::fclose(f);
                }
            }
            p = *end ? end + 1 : end;
        }
}

// The game's debug print (printf-like, compiled out in the arcade build): GSQUAD_GAME_PRINT=1 logs its messages.
void game_print(Cpu& c) {
    static const bool on = std::getenv("GSQUAD_GAME_PRINT") != nullptr;
    if (!on) return;
    const u32 fmt = rd<u32>(c.esp + 4);
    u32 arg = c.esp + 8;
    std::string out;
    auto cstr = [](u32 a) {
        std::string r;
        for (int i = 0; a && i < 512; ++i) { const char ch = char(rd<u8>(a + u32(i))); if (!ch) break; r += ch; }
        return r;
    };
    const std::string f = cstr(fmt);
    for (size_t i = 0; i < f.size(); ++i) {
        if (f[i] != '%') { out += f[i]; continue; }
        size_t j = i + 1;
        while (j < f.size() && std::strchr("-+ #0123456789.lhI", f[j])) ++j;
        if (j >= f.size()) break;
        std::string spec = f.substr(i, j - i + 1);
        char buf[600];
        const char t = f[j];
        if (t == '%') out += '%';
        else if (t == 's') { std::snprintf(buf, sizeof buf, "%s", cstr(rd<u32>(arg)).c_str()); out += buf; arg += 4; }
        else if (t == 'f' || t == 'g' || t == 'e') { std::snprintf(buf, sizeof buf, "%f", rd<double>(arg)); out += buf; arg += 8; }
        else if (t == 'c') { out += char(rd<u32>(arg)); arg += 4; }
        else {
            for (char& ch : spec) if (ch == 'l' || ch == 'h' || ch == 'I') ch = ' ';
            spec.erase(std::remove(spec.begin(), spec.end(), ' '), spec.end());
            std::snprintf(buf, sizeof buf, spec.c_str(), rd<u32>(arg)); out += buf; arg += 4;
        }
        i = j;
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    std::fprintf(stderr, "[game] %s\n", out.c_str());
}

// fn_0002bec0(p): the game lets go of player p's card (p 2: both). With a card read (card manager state 1) that's
// "Remove card" (from 0x31184) or the end after saving (0x30c8c, "take the card with you"): the player takes it out
// (io/cards.h). Left in, the game would read it again at once.
void card_forget(Cpu& c) {
    const int p = int(rd<uint32_t>(c.esp + 4));
    const uint32_t cm = task_data(0x22);
    if (p < 0 || p > 1 || !ram_addr(cm)) return;
    if (rd<uint32_t>(cm + 8 + uint32_t(p) * 0x12A0 + 0x14) == 1) io::cards::take_out(p);
}

// ---- Aim calibration kept (setting calibration: the game's CALIBRATION, 0x44725D). The calibration screen at game
// start (fn_000283d0 / fn_000284c0; a shot near the target's centre is taken) copies the gun's GUN ADJUSTMENT (24
// bytes per gun at 0x4444B0, the gun's number at its block +0x01), puts the shot's raw position in as its centre
// (+0x0C x, +0x0E y) and sets the aim from it (fn_00082690(p, table), returning to 0x2864E: the gun block's centre
// +0x70/+0x72 and slopes). The game's way moves only the centre (the edge points stay: the correction shrinks
// towards the edges, and the 4:3 edges no longer reach the widescreen sides) and is forgotten at the next setup.
// Here a calibration is saved in the data folder (aim_calibration.txt: the gun's raw position at the screen's
// centre), the game's setup left at GUN ADJUSTMENT, and applied as one constant offset on the gun's raw reading
// each frame (wide_aim), the same everywhere. The launcher's reset buttons take a player's out. Not in netplay's
// deterministic mode, nor in test mode, nor on the calibration screen itself (it measures the gun as it is).
namespace {
constexpr uint32_t kGunAdjust = 0x004444B0, kGunBlock = 0x4584D8, kGunStride = 0x1A0;
struct AimCentre { int16_t x = 0, y = 0; bool on = false; };
AimCentre g_cal_saved[2];
bool g_cal_loaded = false;
unsigned long g_cal_screen_vb = 0;  // the calibration screen's last frame (vblank count + 1)
std::string cal_file() {
    const char* e = std::getenv("GSQUAD_HDD_DIR");
    return std::string(e && *e ? e : "work/hdd") + "/aim_calibration.txt";
}
bool cal_off() {
    static const bool test_mode = [] { const char* e = std::getenv("GSQUAD_TEST_MODE"); return e && std::atoi(e); }();
    return det::g_on || test_mode;
}
// (Read again whenever the file changes: the launcher's reset buttons, between games in one run.)
void cal_load() {
    static std::filesystem::file_time_type stamp{};
    static unsigned long checked = ~0ul;
    const unsigned long vb = g_vblanks.load(std::memory_order_relaxed);
    if (g_cal_loaded && checked == vb / 30) return;  // (about twice a second)
    checked = vb / 30;
    std::error_code ec;
    const auto t = std::filesystem::last_write_time(cal_file(), ec);
    const auto now = ec ? std::filesystem::file_time_type{} : t;
    if (g_cal_loaded && now == stamp) return;
    g_cal_loaded = true;
    stamp = now;
    g_cal_saved[0] = g_cal_saved[1] = {};
    if (std::FILE* f = std::fopen(cal_file().c_str(), "r")) {
        int p, x, y;
        while (std::fscanf(f, " p%d %d %d", &p, &x, &y) == 3)
            if (p >= 0 && p < 2) g_cal_saved[p] = {int16_t(x), int16_t(y), true};
        std::fclose(f);
        for (int q = 0; q < 2; ++q)
            if (g_cal_saved[q].on)
                std::fprintf(stderr, "[aim] player %d: saved calibration (centre %d,%d) in use\n", q + 1, g_cal_saved[q].x, g_cal_saved[q].y);
    }
}
uint32_t gun_adjust(int p) { return kGunAdjust + uint32_t(rd<int8_t>(kGunBlock + uint32_t(p) * kGunStride + 1)) * 24; }
// fn_00082690 entry ([esp] return, +4 player, +8 table): a calibration when called by the calibration screen.
void aim_calibrated(Cpu& c) {
    if (rd<uint32_t>(c.esp) != 0x0002864Eu || cal_off()) return;
    const int p = int(rd<uint32_t>(c.esp + 4));
    if (p < 0 || p > 1) return;
    cal_load();
    const uint32_t t = rd<uint32_t>(c.esp + 8), adj = gun_adjust(p);
    AimCentre& sv = g_cal_saved[p];
    sv = {rd<int16_t>(t + 0x0C), rd<int16_t>(t + 0x0E), true};
    wr<int16_t>(t + 0x0C, rd<int16_t>(adj + 0x0C));  // (the game's setup: GUN ADJUSTMENT's; the offset does the rest)
    wr<int16_t>(t + 0x0E, rd<int16_t>(adj + 0x0E));
    const std::string path = cal_file(), tmp = path + ".tmp";
    if (std::FILE* f = std::fopen(tmp.c_str(), "w")) {
        for (int q = 0; q < 2; ++q)
            if (g_cal_saved[q].on) std::fprintf(f, "p%d %d %d\n", q, g_cal_saved[q].x, g_cal_saved[q].y);
        std::fclose(f);
        std::error_code ec;
        std::filesystem::rename(tmp, path, ec);
    }
    std::fprintf(stderr, "[aim] player %d calibrated: centre %d,%d (GUN ADJUSTMENT %d,%d), saved\n", p + 1, sv.x, sv.y,
                 rd<int16_t>(adj + 0x0C), rd<int16_t>(adj + 0x0E));
}
bool cal_screen() {
    const unsigned long vb = g_vblanks.load(std::memory_order_relaxed);
    return g_cal_screen_vb && vb + 1 - g_cal_screen_vb < 4;
}
int32_t g_cal_written[2][2];  // the reading wide_aim last wrote (x, y): not offset twice
bool g_cal_wrote[2] = {};
// Player p's saved calibration as an offset on the reading (dx, dy: subtracted); false: none.
bool cal_offset(int p, int& dx, int& dy) {
    if (cal_off() || cal_screen()) return false;
    cal_load();
    if (!g_cal_saved[p].on) return false;
    const uint32_t adj = gun_adjust(p);
    dx = g_cal_saved[p].x - rd<int16_t>(adj + 0x0C);
    dy = g_cal_saved[p].y - rd<int16_t>(adj + 0x0E);
    return dx || dy;
}
}  // namespace

// fn_00082210 (block in esi; the gun blocks: 0x4584D8 + p * 0x1A0): a gun's aim from its reading --
// x = (int)((+0x24 - (s16)+0x70) * (left +0x74 / right +0x78)), y likewise (+0x28, +0x72, +0x80 / +0x7C), centred
// game pixels (+0x14, +0x18; y up). The analog reading stays within the 4:3 screen: when the real aim point is in a
// widescreen side area (io::aim_extent), the aim is computed here with that place's x (the reading untouched: past
// its range the game takes the gun as pointed off the screen) -- the cursor, and the shot, go there. True: done.
bool wide_aim(Cpu& c) {
    constexpr uint32_t kStride = kGunStride;
    const uint32_t blk = c.esi;
    if (blk < kGunBlock || blk >= kGunBlock + 2 * kStride || (blk - kGunBlock) % kStride) return false;
    const int p = int((blk - kGunBlock) / kStride);
    // A saved calibration: the reading moved by its offset (once per new reading: the game doesn't write it again
    // while the gun stays put).
    int dx = 0, dy = 0;
    const bool cal = cal_offset(p, dx, dy);
    if (cal) {
        for (int i = 0; i < 2; ++i) {
            const uint32_t a = blk + (i ? 0x28 : 0x24);
            const int32_t v = rd<int32_t>(a);
            if (g_cal_wrote[p] && v == g_cal_written[p][i]) continue;
            g_cal_written[p][i] = v - (i ? dy : dx);
            wr<int32_t>(a, g_cal_written[p][i]);
        }
        g_cal_wrote[p] = true;
    } else {
        g_cal_wrote[p] = false;
    }
    if (io::aim_extent() <= 0.0f) return false;
    float ax, ay;
    io::aim_point(p, ax, ay);
    if (ax >= 0.0f && ax < 640.0f) return false;  // on the 4:3 screen: the game's own result
    if (cal) ax -= float(dx) * (ax < 0.0f ? rd<float>(blk + 0x74) : rd<float>(blk + 0x78));  // (the offset, in pixels)
    const int ry = rd<int32_t>(blk + 0x28), cy = int(rd<int16_t>(blk + 0x72));
    const float sy = ry < cy ? rd<float>(blk + 0x80) : rd<float>(blk + 0x7C);
    wr<int32_t>(blk + 0x14, int(std::lround(ax)) - 320);
    wr<int32_t>(blk + 0x18, int(double(ry - cy) * double(sy)));  // (truncated, as the game's)
    c.esp += 4;  // (returned)
    return true;
}

// ---- The XDK USB driver's TD completion (fn_002034c4, edx = a finished TD; the same driver bug as VC3's fn_001ac5a4).
// For a transfer it ends early (a short packet, a cancel) it frees the transfer's remaining TDs, from its ED's HeadP up
// to the one marked last (+0x1C bit 1), reading each TD's NextTD before it checks that mark. A rare crash ("unmapped
// guest memory 7ffffff8" in fn_002034c4, 2026-12-19, ~33 s after start) is that walk reaching a TD whose NextTD is
// 0xFFFFFFFF (the ED's empty placeholder TD with a stale "last" mark). The walk is followed first here: a NextTD
// outside RAM is pointed at the ED's tail (and that TD marked last), so the walk ends with the ED empty instead.
void usb_td_walk_guard(const Cpu& c) {
    const uint32_t base = rd<uint32_t>(0x005081E0);  // physical -> virtual
    auto ok = [&](uint32_t virt) { return virt - base < mem::kRamSize - 0x40; };
    if (static const bool tr = std::getenv("GSQUAD_TRACE_USB") != nullptr; tr) {  // (testing)
        static int n = 0;
        if (n++ < 20)
            std::fprintf(stderr, "[usb] %.2f s: TD done %08x (base %08x) status %08x ED %08x\n", log::uptime(), c.edx, base,
                         ok(c.edx) ? rd<uint32_t>(c.edx) : 0u, ok(c.edx) ? rd<uint32_t>(c.edx + 0x14) : 0u);
    }
    if (!base || !ok(c.edx)) return;
    const uint32_t ed = rd<uint32_t>(c.edx + 0x14);
    if (!ok(ed)) return;
    const uint32_t tail = rd<uint32_t>(ed + 4) & ~0xFu;
    uint32_t phys = rd<uint32_t>(ed + 8) & ~0xFu;
    for (int i = 0; i < 64 && phys < mem::kRamSize - 0x40; ++i) {
        const uint32_t td = base + phys;
        // GSQUAD_TEST_USB_BREAK=S (testing): once, after S seconds, the crash's state made on purpose.
        if (static const double brk = std::getenv("GSQUAD_TEST_USB_BREAK") ? std::atof(std::getenv("GSQUAD_TEST_USB_BREAK")) : 0;
            brk > 0 && log::uptime() > brk) {
            static bool done = false;
            if (!done) {
                done = true;
                wr<uint32_t>(td + 8, 0xFFFFFFFFu);
                wr<uint8_t>(td + 0x1C, uint8_t(rd<uint8_t>(td + 0x1C) | 2));
                std::fprintf(stderr, "[usb] test: TD %08x NextTD broken\n", phys);
            }
        }
        const bool last = rd<uint8_t>(td + 0x1C) & 2;
        const uint32_t next = rd<uint32_t>(td + 8);
        static const bool off = std::getenv("GSQUAD_USB_GUARD") && !std::strcmp(std::getenv("GSQUAD_USB_GUARD"), "0");  // (testing)
        if ((next & ~0xFu) >= mem::kRamSize - 0x40 && !off) {
            wr<uint32_t>(td + 8, tail);
            wr<uint8_t>(td + 0x1C, uint8_t(rd<uint8_t>(td + 0x1C) | 2));
            static int logged = 0;
            if (logged++ < 10)
                std::fprintf(stderr, "[usb] %.2f s: a broken transfer chain mended (TD %08x NextTD %08x -> tail %08x): crash avoided\n",
                             log::uptime(), phys, next, tail);
            return;
        }
        if (last) return;
        phys = next & ~0xFu;
    }
}

// fn_000c1be0(model, matrix): a model's world matrix (copied to model +0x340; 0: identity). Each frame the player
// update (fn_0009de60) passes the camera's for the player's first-person gun model (player object +0xE0), shown only
// while reloading. GSQUAD_TEST_GUN_SHOW (test): that matrix turned toward the aim and kicked by shots, written to
// +0x340 here with the copy's source pointed at it.
std::atomic<uint32_t> g_gun_src{0};  // the matrix the reload passes (the camera's, for the gun model)
void gun_pose(int p, uint32_t model, uint32_t src);
void gun_matrix(Cpu& c) {
    static const bool on = std::getenv("GSQUAD_TEST_GUN_SHOW") != nullptr;
    if (!on) return;
    const uint32_t model = rd<uint32_t>(c.esp + 4), src = rd<uint32_t>(c.esp + 8);
    if (!ram_addr(model) || !ram_addr(src)) return;
    for (int i = 0; i < kMaxPlayers; ++i)
        if (const uint32_t o = player_object(i); o && rd<uint32_t>(o + 0xE0) == model) g_gun_src.store(src);
}
// Player p's first-person gun model posed from the camera's matrix `src` (written to model +0x340, which its bones
// read; the game itself only sets it while reloading).
void gun_pose(int p, uint32_t model, uint32_t src) {
    // The pose: base rotation (pitch, yaw, roll, radians) about the pivot q, an offset t, the aim's turn at the
    // picture's edge (yaw, pitch) and the kick (back along z). GSQUAD_TEST_GUN_POSE=12 numbers, or
    // GSQUAD_TEST_GUN_POSE_FILE=file: a line of them each, one per second from GSQUAD_TEST_GUN_POSE_FROM (vblank).
    struct Pose { float bp, by, br, qx, qy, qz, tx, ty, tz, ky, kp, kick; };
    static const std::vector<Pose> poses = [] {
        std::vector<Pose> v;
        auto parse = [&](const char* l) {
            Pose q{};
            if (std::sscanf(l, "%f,%f,%f,%f,%f,%f,%f,%f,%f,%f,%f,%f", &q.bp, &q.by, &q.br, &q.qx, &q.qy, &q.qz, &q.tx, &q.ty,
                            &q.tz, &q.ky, &q.kp, &q.kick) == 12) v.push_back(q);
        };
        if (const char* e = std::getenv("GSQUAD_TEST_GUN_POSE")) parse(e);
        if (const char* f = std::getenv("GSQUAD_TEST_GUN_POSE_FILE"))
            if (std::FILE* fp = std::fopen(f, "r")) {
                char line[512];
                while (std::fgets(line, sizeof line, fp)) parse(line);
                std::fclose(fp);
            }
        if (v.empty()) v.push_back({0, 0, 0, 0, 0, 0, 0, 0, 0, 0.25f, 0.18f, 0.08f});
        return v;
    }();
    static const unsigned long from = std::getenv("GSQUAD_TEST_GUN_POSE_FROM") ? std::strtoul(std::getenv("GSQUAD_TEST_GUN_POSE_FROM"), nullptr, 10) : 0;
    const unsigned long now = g_vblanks.load(std::memory_order_relaxed);
    const Pose& P = poses[now < from ? 0 : ((now - from) / 60) % poses.size()];
    float x = 320, y = 240;
    game_aim(p, x, y);
    const float ax = std::clamp((x - 320.0f) / 320.0f, -1.5f, 1.5f), ay = std::clamp((240.0f - y) / 240.0f, -1.0f, 1.0f);
    const unsigned long since = now - g_gun_kick_vb[p].load(std::memory_order_relaxed);
    const float kick = since < 8 ? float(8 - since) / 8.0f : 0.0f;
    auto rx = [](float a, float m[3][3]) { const float c = std::cos(a), s = std::sin(a); float r[3][3] = {{1, 0, 0}, {0, c, s}, {0, -s, c}}; std::memcpy(m, r, sizeof r); };
    auto ry = [](float a, float m[3][3]) { const float c = std::cos(a), s = std::sin(a); float r[3][3] = {{c, 0, -s}, {0, 1, 0}, {s, 0, c}}; std::memcpy(m, r, sizeof r); };
    auto rz = [](float a, float m[3][3]) { const float c = std::cos(a), s = std::sin(a); float r[3][3] = {{c, s, 0}, {-s, c, 0}, {0, 0, 1}}; std::memcpy(m, r, sizeof r); };
    auto mul = [](const float a[3][3], const float b[3][3], float o[3][3]) {
        for (int i = 0; i < 3; ++i)
            for (int j = 0; j < 3; ++j) o[i][j] = a[i][0] * b[0][j] + a[i][1] * b[1][j] + a[i][2] * b[2][j];
    };
    // Row vectors (D3D): v' = v * L * M; L = T(-q) * Rz Rx Ry (base) * Rx Ry (aim, kick) * T(q + t + kick).
    float A[3][3], B[3][3], C[3][3], R[3][3], T1[3][3], T2[3][3];
    rz(P.br, A), rx(P.bp, B), mul(A, B, T1), ry(P.by, C), mul(T1, C, T2);
    rx(ay * P.kp + kick * 0.05f, A), ry(ax * P.ky, B), mul(A, B, T1), mul(T2, T1, R);
    const float q[3] = {P.qx, P.qy, P.qz};
    float t[3];
    for (int j = 0; j < 3; ++j) t[j] = q[j] - (q[0] * R[0][j] + q[1] * R[1][j] + q[2] * R[2][j]);
    t[0] += P.tx, t[1] += P.ty, t[2] += P.tz - kick * P.kick;
    float L[4][4] = {{R[0][0], R[0][1], R[0][2], 0}, {R[1][0], R[1][1], R[1][2], 0}, {R[2][0], R[2][1], R[2][2], 0},
                     {t[0], t[1], t[2], 1}};
    float M[4][4], O[4][4];
    for (int i = 0; i < 16; ++i) M[i / 4][i % 4] = rd<float>(src + uint32_t(i) * 4);
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) O[i][j] = L[i][0] * M[0][j] + L[i][1] * M[1][j] + L[i][2] * M[2][j] + L[i][3] * M[3][j];
    for (int i = 0; i < 16; ++i) wr<float>(model + 0x340 + uint32_t(i) * 4, O[i / 4][i % 4]);
}

bool guest_hook(Cpu& c, uint32_t entry) {
    switch (entry) {
        case 0x002034c4: usb_td_walk_guard(c); return false;
        case 0x00049770: case 0x00049bc0: game_print(c); return false;
        case 0x0009c9a0: player_hit(c); return false;
        case 0x0001b850: shot_fired(c); return false;
        case 0x000c1be0: gun_matrix(c); return false;
        case 0x0002bec0: card_forget(c); return false;
        case 0x00082210: return wide_aim(c);
        case 0x0007f110: return mission_max_level(c);
        case 0x0002c000: return card_record_copy(c);
        case 0x00082690: aim_calibrated(c); return false;
        case 0x000283d0: case 0x000284c0: g_cal_screen_vb = g_vblanks.load(std::memory_order_relaxed) + 1; return false;
        case 0x0004e5d0: {
            // fn_0004E5D0(fov, aspect, near, far) builds the frustum planes the game culls objects against (called
            // after the projection is set, with aspect 4:3). In widescreen, widen the culling aspect to the displayed
            // width so objects in the side areas are drawn instead of popping in at the old 4:3 edge.
            static const bool off = std::getenv("GSQUAD_WIDE_CULL") && std::getenv("GSQUAD_WIDE_CULL")[0] == '0';
            const double k = gpu::pgraph::glb::widescreen_factor();
            if (k < 1.0 && !off) wr<float>(c.esp + 8, float(double(rd<float>(c.esp + 8)) / k));
            return false;
        }
        case 0x000e98b7:
            // XAPI start-up (XDK 5788): patches kernel code by kernel version and, without a debug monitor,
            // narrows the GDT code segment to the kernel's INIT section, found through the kernel image's PE
            // header at 0x80010000. There's no kernel image or GDT here: skip it (a plain `ret`).
            c.esp += 4;
            return true;
    }
    return false;
}

}  // namespace gsq
