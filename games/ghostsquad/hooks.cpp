// Ghost Squad: hooks into lifted guest functions (config/hooks.txt) and per-vblank game patches.
// Game options, cheats, outputs; developer tools (RAM poke / watch / dump, game debug prints).
#include <algorithm>
#include <iterator>
#include <initializer_list>
#include <array>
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
#include "ninja.h"
#include "training.h"
#include "kernel/mm.h"
#include "kernel/ps.h"
#include "scheduler.h"
#include "platform.h"
#include "log.h"
#include "io/cards.h"
#include "io/input.h"
#include "io/jvs.h"
#include "det.h"
#include "io/outputs.h"
#include "io/reaper.h"
#include "gpu/gl_backend.h"
#include "settings.h"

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

bool ram_addr(uint32_t a) { return a >= 0x1000 && a < mem::kMemSize; }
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

// The class (+0x60 of its parameters) of the weapon in player p's hands, -1 none (test scripts: "class1").
int weapon_class_in_hand(int p) {
    const uint32_t w = player_weapon(p);
    return w ? rd<int32_t>(rd<uint32_t>(w) + 0x60) : -1;
}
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
    // (Training mode: always free, as on the Wii)
    static const bool freeplay = (std::getenv("GSQUAD_FREEPLAY") && !std::strcmp(std::getenv("GSQUAD_FREEPLAY"), "1")) || training::on();
    if (freeplay) {
        if (rd<uint8_t>(0x4472DF) != 1) wr<uint8_t>(0x4472DF, 1);
        if (rd<uint8_t>(0x4B9E87) != 1) wr<uint8_t>(0x4B9E87, 1);
    }
}

void guest_call(Cpu& c, uint32_t fn, std::initializer_list<uint32_t> args);  // (below)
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
        if (shot) g_gun_kick_vb[p].store(g_vblanks.load(std::memory_order_relaxed), std::memory_order_relaxed);  // (the shown gun's kick)
        if (hit) io::input::rumble(p, 0.9f, 0.6f, 250);
        {  // RS3 Reaper light guns (io/reaper.h): a new weapon (its parameters, or the slot in hand) = a fresh magazine
            const uint32_t prm = w ? rd<uint32_t>(w) : 0;
            io::reaper::update(p, playing && w, mag, int(prm ^ w), shot, hit);
        }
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

// The Wii modes' weapon (setting game_mode), as the Wii hands it out: every player gets the mode's own weapon at play
// (Ninja: the SHURIKEN, Wii weapon 43; Paradise: a WATERGUN, 39). Its parameters come from the player's Wii program
// (ninja.cpp convert_weapon -> weapon.txt) into guest memory, served under the Wii's id by the arcade's id lookup
// fn_00019fc0 (eax id, ecx != 0: the type entry, else the parameters; arcade ids 0-36). Both are projectiles: the
// Wii's projectile entries of its class take the crossbow's (a throwing star / a water trail). Its type entry (HUD frame /
// name / icon sprites, shell casing, sounds) is the crossbow's with the Wii's name and icon (hud.txt). Event weapons
// (the sniper sections' CAC80, class 7+) stay.
struct WiiWeapon {
    uint32_t id = 0, param = 0, type = 0, row = 0;  // (row: its HUD row, wii_hud_row)
    bool snipe = false;  // (Paradise: the sniper sections' CAC80 as the Wii's water sniper, weapon 41)
    // The mode's weapon in this slot (or, Paradise, the CAC80 shooting water: it gets the water gun's look)?
    bool looks(uint32_t slot_id) const { return id && (slot_id == id || (snipe && slot_id == kCac80)); }
    static constexpr uint32_t kCac80 = 27;
};
const WiiWeapon& wii_weapon() {
    static const WiiWeapon w = [] {
        WiiWeapon r;
        const std::filesystem::path dir = ninja::overlay_dir();
        if (dir.empty()) return r;
        FILE* f = std::fopen((dir / "weapon.txt").string().c_str(), "r");
        if (!f) return r;
        uint32_t id = 0, words[25], look[16], motion[11], slook[16], smotion[11];
        bool ok = std::fscanf(f, "%x", &id) == 1 && id > 36 && id < 64;
        for (uint32_t& x : words) ok = ok && std::fscanf(f, "%x", &x) == 1;
        char tag[8] = {};
        bool shot = ok && std::fscanf(f, "%7s", tag) == 1 && !std::strcmp(tag, "shot");
        for (uint32_t& x : look) shot = shot && std::fscanf(f, "%x", &x) == 1;
        for (uint32_t& x : motion) shot = shot && std::fscanf(f, "%x", &x) == 1;
        char tag2[8] = {};
        bool snipe = shot && std::fscanf(f, "%7s", tag2) == 1 && !std::strcmp(tag2, "snipe");
        for (uint32_t& x : slook) snipe = snipe && std::fscanf(f, "%x", &x) == 1;
        for (uint32_t& x : smotion) snipe = snipe && std::fscanf(f, "%x", &x) == 1;
        std::fclose(f);
        if (!ok) return r;
        // Its shot: the Wii's projectile entries for its class into the arcade's crossbow class (6, which the weapon is
        // given): look 0x20C730 + class*0x40 (+0x38 flying object), motion 0x20C280 + class*0x3C (words 11-14 = code:
        // the arcade's kept). The Wii's water trail kind 3 is its own (the arcade's trails: 0-2) -> 1, the tracer.
        if (shot) {
            // (the Wii's water trail sizes are for its own water drawing: on the tracer they make a beam over half the
            // screen -> the crossbow tracer's length (+0x10), widths (+0x2C / +0x30) and alpha, the Wii's colour)
            auto water = [](uint32_t* lk) {
                if (lk[3] <= 2) return;
                const uint32_t e = 0x20C730u + 6 * 0x40;  // (the arcade's crossbow, before it is replaced below)
                lk[3] = 1;
                lk[4] = rd<uint32_t>(e + 0x10);
                lk[10] = (rd<uint32_t>(e + 0x28) & 0xFF000000u) | (lk[10] & 0xFFFFFFu);
                lk[11] = rd<uint32_t>(e + 0x2C);
                lk[12] = rd<uint32_t>(e + 0x30);
            };
            water(look);
            // Paradise's sniper sections: the CAC80 (weapon 27, the arcade's sniper class 8, its scope kept) shoots water
            // as the Wii's weapon 41 does; its name / sprites / sounds and magazine row are the water gun's (below).
            if (snipe) {
                water(slook);
                for (uint32_t k = 0; k < 16; ++k) wr<uint32_t>(0x20C730u + 8 * 0x40 + 4 * k, slook[k]);
                for (uint32_t k = 0; k < 11; ++k) wr<uint32_t>(0x20C280u + 8 * 0x3C + 4 * k, smotion[k]);
                r.snipe = true;
                std::fprintf(stderr, "[wii] the sniper sections' rifle shoots water (trail %u colour %08x)\n", slook[3], slook[10]);
            }
            for (uint32_t k = 0; k < 16; ++k) wr<uint32_t>(0x20C730u + 6 * 0x40 + 4 * k, look[k]);
            for (uint32_t k = 0; k < 11; ++k) wr<uint32_t>(0x20C280u + 6 * 0x3C + 4 * k, motion[k]);
            std::fprintf(stderr, "[wii] the mode's shot: object %x, trail %u colour %08x\n", look[14], look[3], look[10]);
        }
        // The gun in the player's hands (reload view): the held-gun list 0x2CE020 (0x40 each: +0 object, +4 weapon id,
        // +0x38 its parts {kind, object, x, y, z} up to object -1), looked up by weapon id (fn_000c77c0); an id not
        // there (the Wii's) takes entry 0, the XM-2119 (MG_PERI). The Wii draws that gun as the mode's (Paradise:
        // the dolphin water gun, common object 0x17; Ninja: the throwing star, 0x16) without its magazine (MAG_PERI).
        constexpr uint32_t kHeld = 0x2CE020u;
        if (rd<uint32_t>(kHeld) == 0x10061u) {
            wr<uint32_t>(kHeld, dir.filename() == "paradise" ? 0x10017u : 0x10016u);
            const uint32_t parts = rd<uint32_t>(kHeld + 0x38);
            if (const uint32_t mine = parts ? kernel::mm::pool_alloc(16 * 0x14) : 0) {
                uint32_t n = 0;
                for (uint32_t k = 0; k < 15; ++k) {
                    const uint32_t at = parts + k * 0x14;
                    if (rd<uint32_t>(at + 4) == 0xFFFFFFFFu) break;
                    if (rd<uint32_t>(at + 4) == 0x10096u) continue;
                    for (uint32_t b = 0; b < 0x14; b += 4) wr<uint32_t>(mine + n * 0x14 + b, rd<uint32_t>(at + b));
                    ++n;
                }
                wr<uint32_t>(mine + n * 0x14, 0xFFFFFFFFu);
                wr<uint32_t>(mine + n * 0x14 + 4, 0xFFFFFFFFu);
                wr<uint32_t>(kHeld + 0x38, mine);
            }
        }
        constexpr uint32_t kCrossbowType = 0x244E78u + 25u * 0x24u;
        const uint32_t mem = kernel::mm::pool_alloc(0x64 + 0x24);
        if (!mem) return r;
        for (uint32_t k = 0; k < 25; ++k) wr<uint32_t>(mem + 4 * k, words[k]);
        // (+0x5C, the firing modes the shot selector / HUD offer: the Wii's, bit n = n rounds a pull: the water gun 0x0A,
        // the shuriken 0x12. Single fire, plus the earned mode (+0x58: 3-round burst / full auto) while the player has
        // earned rounds of it, from the GS gauge's reward (wii_loadout_id) -- as the arcade's own guns do.)
        for (uint32_t k = 0; k < 0x24; k += 4) wr<uint32_t>(mem + 0x64 + k, rd<uint32_t>(kCrossbowType + k));
        // HUD name / icon: the Wii's sprites added to the arcade's set (ninja.cpp convert_hud -> hud.txt), else the
        // crossbow's
        if (FILE* h = std::fopen((dir / "hud.txt").string().c_str(), "r")) {
            uint32_t text = 0, icon = 0;
            if (std::fscanf(h, "%x %x", &text, &icon) == 2 && (text >> 16) == 0x113 && (icon >> 16) == 0x113)
                wr<uint32_t>(mem + 0x64 + 8, text), wr<uint32_t>(mem + 0x64 + 0x0C, icon);
            // its magazine's HUD row (round icons): the Wii's, with the round sprite added to the arcade's set
            char tag[8] = {};
            uint32_t w[6];
            bool ok_row = std::fscanf(h, "%7s", tag) == 1 && !std::strcmp(tag, "row");
            for (uint32_t& x : w) ok_row = ok_row && std::fscanf(h, "%x", &x) == 1;
            if (ok_row && (w[5] >> 16) == 0x113)
                if (const uint32_t m = kernel::mm::pool_alloc(0x18)) {
                    for (uint32_t k = 0; k < 6; ++k) wr<uint32_t>(m + 4 * k, w[k]);
                    r.row = m;
                }
            std::fclose(h);
        }
        // (the sprites' atlas keeps its place in the widescreen HUD rules, which know it by content)
        if (std::vector<uint8_t> now, orig; ninja::hud_texture(now, orig))
            gpu::pgraph::glb::alias_texture(now.data(), orig.data(), now.size());
        r.id = id, r.param = mem, r.type = mem + 0x64;
        std::fprintf(stderr, "[wii] the mode's weapon: Wii weapon %u (magazine %u)\n", id, words[1]);
        return r;
    }();
    return w;
}
// The HUD's weapon change fn_00019690 (ecx the player's HUD: +0x20 the weapon slot, +0xE8 its magazine row, picked
// as 0x2453B0 + weapon id * 0x18 -- rows for ids 0-36 only): run here, then the mode's weapon gets its own row.
bool g_hud_row_in_call = false;
bool wii_hud_row(Cpu& c) {
    if (g_hud_row_in_call) return false;
    const WiiWeapon& ww = wii_weapon();
    if (!ww.row) return false;
    const uint32_t hud = c.ecx;
    g_hud_row_in_call = true;
    const Cpu saved = c;
    jump_indirect(c, 0x00019690);
    c = saved;
    g_hud_row_in_call = false;
    const uint32_t slot = ram_addr(hud) ? rd<uint32_t>(hud + 0x20) : 0;
    if (ram_addr(slot) && ww.looks(rd<uint32_t>(slot + 8))) wr<uint32_t>(hud + 0xE8, ww.row);
    c.esp += 4;  // (returned)
    return true;
}
// The magazine's rounds drawn (fn_000197a0, eax the weapon slot: up to 50 icons, the row's spacing apart): the mode's
// weapon shows only as many as fit the arcade's bar (144 units: the XM-2119's 24 x 6) -- the shuriken's 1000 rounds
// would draw 50 stars far past it. Its rounds (+0x0C) lowered for the call only.
bool g_rounds_in_call = false;
bool wii_hud_rounds(Cpu& c) {
    if (g_rounds_in_call) return false;
    const WiiWeapon& ww = wii_weapon();
    const uint32_t slot = c.eax;
    if (!ww.row || !ram_addr(slot) || !ww.looks(rd<uint32_t>(slot + 8))) return false;
    float adv = rd<float>(ww.row);
    const int32_t fit = adv > 0.5f ? int32_t(144.0f / adv) : 50, n = rd<int32_t>(slot + 0x0C);
    if (n <= fit) return false;
    wr<int32_t>(slot + 0x0C, fit);
    g_rounds_in_call = true;
    const Cpu saved = c;
    jump_indirect(c, 0x000197a0);  // (its stack arguments after the caller's return address, as called)
    c = saved;
    g_rounds_in_call = false;
    wr<int32_t>(slot + 0x0C, n);
    c.esp += 4;  // (returned)
    return true;
}
// Ninja mode's kunoichi cry as women, as on the Wii: the enemy death code (fn around 0x70420-0x70600, edi the
// enemy's model, its +0x0A the enemy type: the table 0x2CC648, 0x24 each, the Wii's 0x803fbffc) plays the death cries
// 0x107A9 / 0x207A9 (bank 7 cues 1 / 2 = X000_006Q / 007Q, male). The Wii plays each type's own cry list there
// (list[0] / list[1]): the kunoichi types (63 / 64 = zimon set models 3 / 4, 67 = swat set model 2) have cues 3 / 4
// (008Q / 009Q), which Ninja mode's VO_GENQ.csb makes women's cries (ninja.cpp convert_sounds); every other type 1 / 2.
// Enemy cries in the Wii modes, as the Wii's death/hit handler (0x800bfb04 = arcade fn_0006fe40) picks them: by the
// enemy type's cry list (Wii type table 0x803fbffc +0x18; bank 3 = the arcade's bank 7 here). Women (types 63/64/67)
// cry cues 3/4 (Ninja: convert_sounds put the Wii's women's lines there), the men's types 65-83 / 105 cues 1/2; the
// Wii's other lists are its own boss banks (the arcade's cry stays), and a type with no list dies silently (the
// President, the leaders, Havoc, Zimon, the guards, McCoy, Dingo). Ninja's mission 2 has the lord (tono) in place of
// the kunoichi (ninja::swat_tono): a man's cry (the Wii: mode 2, stage 1, set 0x1b). The Wii also cries on a hit that
// doesn't kill (its list's first cue after the hit sound); the arcade there plays the hit sound only (return 0x70306).
int wii_cry_kind(uint8_t type) {  // 0 none, 1 man, 2 woman, 3 the arcade's own
    if (type == 63 || type == 64 || type == 67) return type == 67 && ninja::swat_tono() ? 1 : 2;
    if ((type >= 65 && type <= 83) || type == 105) return 1;
    if ((type >= 94 && type <= 99) || type == 102 || type == 103 || type == 104 || type == 106) return 0;
    return 3;
}
bool ninja_cry(Cpu& c) {
    static const std::string mode = ninja::overlay_dir().filename().string();
    if (mode != "ninja" && mode != "paradise") return false;
    const uint32_t ret = rd<uint32_t>(c.esp), id = rd<uint32_t>(c.esp + 4);
    static const bool trace = std::getenv("GSQUAD_TRACE_NINJA") != nullptr;
    // (a wound: hit sounds 0x3901A9 / 0x3A01A9 by the life left; 0x901A9 = the killing hit, its cry comes with the death)
    if (ret == 0x00070306 && (id == 0x3901a9 || id == 0x3a01a9) && ram_addr(c.edi)) {
        const uint8_t type = rd<uint8_t>(c.edi + 0x0A);
        const int k = wii_cry_kind(type);
        if (k == 1 || k == 2) {
            const uint32_t cry = k == 2 && mode == "ninja" ? 0x307a9 : 0x107a9;
            if (trace) std::fprintf(stderr, "[ninja] hit cry %x: enemy type %u\n", cry, type);
            guest_call(c, 0x000d6590, {id});  // (the hit sound first, as the Wii)
            guest_call(c, 0x000d6590, {cry});
            c.esp += 4;  // (returned)
            return true;
        }
        return false;
    }
    if ((ret != 0x000705fa && ret != 0x00070502 && ret != 0x00070539 && ret != 0x00070493) || (id != 0x107a9 && id != 0x207a9))
        return false;
    if (!ram_addr(c.edi)) return false;
    const uint8_t type = rd<uint8_t>(c.edi + 0x0A);
    const int k = wii_cry_kind(type);
    if (trace) std::fprintf(stderr, "[ninja] cry %x: enemy type %u kind %d\n", id, type, k);
    if (k == 0) {
        c.esp += 4;  // (silent; returned)
        return true;
    }
    if (k == 2 && mode == "ninja") wr<uint32_t>(c.esp + 4, id + 0x20000);
    return false;
}
// The "can't fire" click (sound 0x3201A9, played by the weapon update fn_0001b850 at 0x1b9e3 for a pull that fired
// nothing: an empty magazine, or a pull inside the fire interval): the mode's weapon keeps it for an empty magazine only.
// Its interval is long (the shuriken's 14 vblanks), so quick pulls -- turbo's every 4 -- clicked between the throws,
// heard as a reload sound (user). fn_000d6590(id), cdecl: skipped by popping the return address.
bool wii_dry_click(Cpu& c) {
    if (ninja_cry(c)) return true;
    // Ninja's shuriken never runs out (1000 rounds, kept), so its throws don't show as rounds used: the fire
    // routine's shot sound (fn_0001b850, return 0x1b928, the slot in ebp) counts them instead (outputs, held star).
    if (rd<uint32_t>(c.esp) == 0x0001b928) {
        static const bool ninja_mode = ninja::overlay_dir().filename() == "ninja";
        const WiiWeapon& ww = wii_weapon();
        if (ninja_mode && ww.id && ram_addr(c.ebp) && rd<uint32_t>(c.ebp + 8) == ww.id)
            for (int p = 0; p < kMaxPlayers; ++p)
                if (player_weapon(p) == c.ebp) g_out[p].fired = true;
    }
    if (rd<uint32_t>(c.esp) != 0x0001b9ed || rd<uint32_t>(c.esp + 4) != 0x003201a9) return false;
    const WiiWeapon& ww = wii_weapon();
    const uint32_t slot = c.ebp;  // (the weapon update's ebp = its block's +0x20, the slot)
    if (!ww.id || !ram_addr(slot) || rd<uint32_t>(slot + 8) != ww.id || rd<int32_t>(slot + 0x0C) <= 0) return false;
    c.esp += 4;  // (returned)
    return true;
}
bool wii_weapon_lookup(Cpu& c) {
    const WiiWeapon& w = wii_weapon();
    if (w.snipe && w.type && c.eax == WiiWeapon::kCac80 && c.ecx) {  // (Paradise: the CAC80's type entry = the water gun's)
        c.eax = w.type;
        c.esp += 4;  // (returned)
        return true;
    }
    if (!w.id || c.eax != w.id) return false;
    c.eax = c.ecx ? w.type : w.param;
    c.esp += 4;  // (returned)
    return true;
}
// The gun in the player's hands by weapon id (fn_000c77c0 -> held-gun list entry, -1 = entry 0): Paradise's sniper
// sections' rifle (CAC80, as the Wii's weapon 41) is held as the water gun (entry 0, the dolphin there), not the rifle.
bool wii_held_gun(Cpu& c) {
    const WiiWeapon& w = wii_weapon();
    if (!w.snipe || rd<uint32_t>(c.esp + 4) != WiiWeapon::kCac80) return false;
    if (static bool once = false; !once) once = true, std::fprintf(stderr, "[wii] the sniper sections' rifle held as the water gun\n");
    c.eax = 0xFFFFFFFFu;
    c.esp += 4;  // (returned)
    return true;
}
// The GS gauge's reward (fn_000cc630, every mode: a full gauge, 200 SWAT points, drops an item for the player that
// earns rounds of the loadout weapon's earned firing mode: params +0x58 2-6 -> items 39-42 / 46; picked up,
// fn_0001a200 adds the loadout params' +0x50 rounds) asks for the player's loadout weapon (fn_0009abd0: record +0xFC).
// The Wii's modes make that the mode's weapon (Wii 0x800cbf10: Paradise 39, Ninja 43): the water gun earns 50 rounds
// of 3-round burst, the shuriken 50 of full auto. Here only for those two calls (the others hand the loadout out).
bool wii_mode_on();
bool wii_loadout_id(Cpu& c) {
    if (!wii_mode_on() || std::getenv("GSQUAD_TEST_WEAPON")) return false;
    const uint32_t ret = rd<uint32_t>(c.esp);
    if (ret != 0x000cc64f && ret != 0x0001a21b) return false;
    const WiiWeapon& ww = wii_weapon();
    if (!ww.id) return false;
    static const bool trace = std::getenv("GSQUAD_TRACE_NINJA") != nullptr;
    if (trace) std::fprintf(stderr, "[wii] GS gauge reward: loadout weapon %u (%s)\n", ww.id, ret == 0x000cc64f ? "item" : "rounds");
    c.eax = ww.id;
    c.esp += 4;  // (returned)
    return true;
}
void wii_loadout() {
    static const bool on = !ninja::overlay_dir().empty() && !std::getenv("GSQUAD_TEST_WEAPON");  // (tests: that gun instead)
    if (!on) return;
    const WiiWeapon& ww = wii_weapon();
    if (!ww.id) return;
    if (static const bool tm = std::getenv("GSQUAD_TRACE_FIRE_MODE") != nullptr; tm) {  // (testing: player 1's rounds a pull)
        static int last = -1;
        const uint32_t w = player_weapon(0);
        const int m = w && player_state(0) == 2 ? rd<int32_t>(w + 0x20) : -1;
        if (m != last) std::fprintf(stderr, "[wii] player 1's firing mode: %d rounds a pull\n", m), last = m;
    }
    for (int p = 0; p < kMaxPlayers; ++p) {
        if (player_state(p) == 0) continue;
        const uint32_t w = player_weapon(p);
        if (player_state(p) != 2) continue;
        if (!w || rd<uint32_t>(w) == ww.param || rd<int32_t>(rd<uint32_t>(w) + 0x60) >= 7) continue;
        // The slot: +0 parameters, +4 type entry, +8 weapon id, +0x0C rounds in the magazine, +0x20 rounds a pull.
        wr<uint32_t>(w, ww.param);
        wr<uint32_t>(w + 4, ww.type);
        wr<uint32_t>(w + 8, ww.id);
        wr<int32_t>(w + 0x0C, rd<int32_t>(ww.param + 4));
        // (single fire to begin with, as on the Wii: the burst / full auto in the params is the earned mode, offered
        // by the shot selector only while the player has its rounds from the GS gauge's reward)
        wr<int32_t>(w + 0x20, 1);
        std::fprintf(stderr, "[wii] player %d's weapon -> the mode's (Wii weapon %u)\n", p + 1, ww.id);
    }
}

// The Wii modes go from Start straight to the mission select: the mode decides the weapon and costume, and the cards
// are left out. The flow state (0x458460, names at 0x28fee0: 2 GameInstruction, 3 GameCard, 4 GameCustom,
// 7 GameStageSelect) is changed by fn_0007e090 (ecx the state block, eax the next state; the game then runs the old
// state's exit and the new one's start). GameCustom (fn_0007e210) runs the profile task (fn_00082150), which opens
// each joined player's profile menu (fn_00038fa0: the weapon / costume choice, task CUS1/CUS2) and goes on (to the
// instructions) once none is open: the menu is not opened (wii_profile_menu), and the instructions become the
// mission select (wii_next_state; leaving the instructions once started leaves their sequence running: the mission
// then never starts). The card option (0x447265) is kept off.
bool wii_mode_on() {
    static const bool on = !ninja::overlay_dir().empty();
    return on;
}
void wii_flow() {
    if ((wii_mode_on() || training::on()) && rd<uint8_t>(0x447265) != 0) wr<uint8_t>(0x447265, 0);
}
bool wii_profile_menu(Cpu& c) {
    if (!wii_mode_on() && !training::on()) return false;
    c.esp += 4;  // (returned)
    return true;
}
void wii_next_state(Cpu& c) {
    if ((!wii_mode_on() && !training::on()) || c.eax != 2) return;
    const int32_t st = rd<int32_t>(c.ecx);
    if (st != 3 && st != 4) return;
    c.eax = 7;
    std::fprintf(stderr, "[wii] flow state %d -> 7 (mission select, not the instructions)\n", st);
}

// Ninja mode's costume: every player wears the ninja one. The record's costume byte (player record +3, what a card
// saves) stays; only the two lookups that pick the player's models from it (fn_0009ab50: table 0x22C038,
// fn_0009ab90: 0x22C0B8, both [p + costume * 2], called with costume -1 = the record's) answer for costume 12, the
// ninja (costume table 0x20d558, entry 10).
bool ninja_costume(Cpu& c, uint32_t table) {
    static const bool on = ninja::overlay_dir().filename() == "ninja";
    if (!on || rd<int32_t>(c.esp + 8) >= 0) return false;
    const uint32_t p = rd<uint32_t>(c.esp + 4);
    if (p >= uint32_t(kMaxPlayers)) return false;
    constexpr uint32_t kNinja = 12;
    c.eax = rd<uint32_t>(table + (p + kNinja * 2) * 4);
    c.esp += 4;  // (returned)
    return true;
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
        if (w && rd<uint32_t>(w) != prm && rd<int32_t>(rd<uint32_t>(w) + 0x60) < 7) {  // (event weapons kept: the sniper sections' CAC80)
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
    if (!ammo || !ram_addr(c.eax)) return;
    const uint32_t slot = rd<uint32_t>(c.eax + 0x20), d = task_data(3);
    if (!ram_addr(slot) || !ram_addr(d)) return;
    int player = -1;
    for (int p = 0; p < kMaxPlayers; ++p) {
        const uint32_t b = d + uint32_t(p) * kWeaponsStride;
        if (slot >= b + 0x18 + 0x24 && slot < b + kWeaponsStride) player = p;
    }
    if (player < 0) return;
    // (testing: a weapon class left out, e.g. 8 = the sniper sections' rifle, to see its reloads)
    static const int skip_class = [] { const char* e = std::getenv("GSQUAD_TEST_AMMO_SKIP_CLASS"); return e ? std::atoi(e) : -1; }();
    if (skip_class >= 0 && ram_addr(rd<uint32_t>(slot)) && rd<int32_t>(rd<uint32_t>(slot) + 0x60) == skip_class) return;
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
    // The game's own heaps (table 0x4649C0, 0x2C each: +0 start, +4 size, +8 block list head; a block: +4 size,
    // +8 flags (1 = used), +0x10 next): the least free space seen, per heap (0 = main, 1 = textures).
    if (static const bool tr = std::getenv("GSQUAD_TRACE_HEAPS") != nullptr; tr && vb % 15 == 0) {
        static uint32_t least[2] = {~0u, ~0u};
        for (uint32_t h = 0; h < 2; ++h) {
            const uint32_t head = rd<uint32_t>(0x4649C0 + h * 0x2C + 8);
            if (!head) continue;
            uint32_t free_b = 0, big = 0, n = 0;
            for (uint32_t b = rd<uint32_t>(head + 0x10); b && b != head && n < 100000; b = rd<uint32_t>(b + 0x10), ++n)
                if (!(rd<uint8_t>(b + 8) & 1)) free_b += rd<uint32_t>(b + 4), big = std::max(big, rd<uint32_t>(b + 4));
            if (free_b < least[h]) {
                least[h] = free_b;
                std::fprintf(stderr, "[heap] vblank %lu: heap %u free %u KB (largest %u KB, %u blocks)\n", vb, h,
                             free_b / 1024, big / 1024, n);
            }
        }
    }
    game_outputs();
    wii_flow();
    wii_loadout();
    training::per_vblank(vb);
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
    static const bool off = std::getenv("GSQUAD_USB_GUARD") && !std::strcmp(std::getenv("GSQUAD_USB_GUARD"), "0");  // (testing)
    // The routine frees the finished TD first (its NextTD becomes 0xFFFFFFFF), then walks from the ED's HeadP. When a
    // cancel hands it a TD the controller never retired, that TD is still the HeadP: the walk comes back to it and
    // follows the freed NextTD (the same crash; Windows reports 2027-01-01, each after a 2 s stall: transfers timed
    // out and cancelled). The HeadP is moved past it first, as the controller would have on retiring it.
    const uint32_t done_phys = c.edx - base;
    // GSQUAD_TEST_USB_HEAD=S (testing): once, after S seconds, the cancel's state made on purpose (finished TD = HeadP).
    if (static const double th = std::getenv("GSQUAD_TEST_USB_HEAD") ? std::atof(std::getenv("GSQUAD_TEST_USB_HEAD")) : 0;
        th > 0 && log::uptime() > th && !(rd<uint8_t>(c.edx + 0x1C) & 2)) {
        static bool done = false;
        if (!done) {
            done = true;
            const uint32_t h = rd<uint32_t>(ed + 8);
            wr<uint32_t>(c.edx + 8, h & ~0xFu);  // (never retired: it still links to the rest of the list)
            wr<uint32_t>(ed + 8, done_phys | (h & 0xFu));
            std::fprintf(stderr, "[usb] test: TD %08x made its list's head\n", done_phys);
        }
    }
    const uint32_t head = rd<uint32_t>(ed + 8);
    if ((head & ~0xFu) == done_phys && !off) {
        const uint32_t next = rd<uint32_t>(c.edx + 8) & ~0xFu;
        const uint32_t to = next && next < mem::kRamSize - 0x40 ? next : tail;
        wr<uint32_t>(ed + 8, to | (head & 0xFu));
        static int logged = 0;
        if (logged++ < 10)
            std::fprintf(stderr, "[usb] %.2f s: a cancelled transfer's TD %08x was still its list's head: moved on to %08x (crash avoided)\n",
                         log::uptime(), done_phys, to);
    }
    // The walk as the routine does it: the finished TD freed first, then from the HeadP each TD freed in turn while the
    // one before wasn't marked last -- and each step reads the next TD's NextTD, even the step after the last. A link
    // that would lead out of RAM, back to a TD freed in this walk (a loop; the finished TD included), or to one already
    // on the free list ends the walk there instead: that TD's NextTD -> the ED's tail, marked last (the ED left empty).
    uint32_t seen[66];
    int n_seen = 0;
    seen[n_seen++] = done_phys;
    auto freed_before = [&](uint32_t ph) {
        for (int k = 0; k < n_seen; ++k)
            if (seen[k] == ph) return true;
        return false;
    };
    uint32_t phys = rd<uint32_t>(ed + 8) & ~0xFu;
    bool last_before = rd<uint8_t>(c.edx + 0x1C) & 2;  // (the finished TD's mark: the walk stops after it)
    uint32_t prev = done_phys;                          // (whose link led here)
    std::string chain;
    auto note = [&](uint32_t ph) {
        if (chain.size() < 400) {
            char t[24];
            std::snprintf(t, sizeof t, " %08x", ph);
            chain += t;
        }
    };
    note(done_phys);
    for (int i = 0; i < 64; ++i) {
        // GSQUAD_TEST_USB_BREAK=S (testing): once, after S seconds, the crash's state made on purpose.
        if (static const double brk = std::getenv("GSQUAD_TEST_USB_BREAK") ? std::atof(std::getenv("GSQUAD_TEST_USB_BREAK")) : 0;
            brk > 0 && log::uptime() > brk && phys < mem::kRamSize - 0x40) {
            static bool done = false;
            if (!done) {
                done = true;
                wr<uint32_t>(base + phys + 8, 0xFFFFFFFFu);
                wr<uint8_t>(base + phys + 0x1C, uint8_t(rd<uint8_t>(base + phys + 0x1C) | 2));
                std::fprintf(stderr, "[usb] test: TD %08x NextTD broken\n", phys);
            }
        }
        const bool out = phys >= mem::kRamSize - 0x40;
        const bool loop = !out && freed_before(phys) && !last_before;
        // (this TD is read -- its NextTD -- even when the walk ends with the one before; a bad address crashes there)
        const uint32_t next = out ? 0xFFFFFFFFu : rd<uint32_t>(base + phys + 8);
        const bool bad_next = !out && !loop && (next & ~0xFu) >= mem::kRamSize - 0x40 && !last_before;
        if ((out || loop || bad_next) && !off) {
            // End the walk at the TD whose link leads on: `prev` for a bad address or a loop, this one for a bad NextTD.
            // (the first link is the ED's HeadP, read before the walk: mended there, the finished TD marked last)
            const uint32_t at = bad_next ? phys : prev;
            if (at == done_phys && !bad_next) wr<uint32_t>(ed + 8, tail | (rd<uint32_t>(ed + 8) & 0xFu));
            else wr<uint32_t>(base + at + 8, tail);
            wr<uint8_t>(base + at + 0x1C, uint8_t(rd<uint8_t>(base + at + 0x1C) | 2));
            note(phys);
            static int logged = 0;
            if (logged++ < 10)
                std::fprintf(stderr, "[usb] %.2f s: a broken transfer chain mended (%s at TD %08x; walk%s): TD %08x -> tail %08x, crash avoided\n",
                             log::uptime(), out ? "a link out of memory" : loop ? "a loop back to a freed TD" : "a broken NextTD", phys,
                             chain.c_str(), at, tail);
            return;
        }
        if (out || last_before) return;
        note(phys);
        if (n_seen < 66) seen[n_seen++] = phys;
        last_before = rd<uint8_t>(base + phys + 0x1C) & 2;
        prev = phys;
        phys = next & ~0xFu;
    }
}

// ---- USB transfers cancelled after they finished (Linux reports 2027-01-01: "unmapped guest memory 7ffffff8" in
// fn_002034c4 from the cancel fn_00203664, at costume select / mission loads, the fast-forward key held). XAPI's
// synchronous request (the caller at 0x2056eb) waits 100 ms for its transfer; on a timeout it re-initialises its
// event (KeInitializeEvent, not signalled), asks for a cancel (fn_00201c01(controller, urb)) and waits for the event
// without a limit. A slow file open with the lock held (~0.1 s; the IC card reader's control requests every few frames)
// lets the transfer finish just after the wait gave up: its completion's signal is wiped, and the cancel can't find the
// transfer on its ED's list -- the search stops at the ED's tail, the empty placeholder TD, and cancels that one: HeadP =
// its NextTD (0xFFFFFFFF), a stale transfer completed, and the next walk of that list crashes. Reproduced with
// GSQUAD_TEST_IO_STALL=5:150:mdl_chr GSQUAD_FAST_UNTIL=9000 GSQUAD_FAST_FACTOR=8 (20 s in; GSQUAD_USB_GUARD=0 = crash).
// Here: a cancel request for a transfer already completed (+0x22 bit 0x08) is dropped, and the synchronous request's
// waiter woken (its completion routine 0x204ee0 = KeSetEvent(context) run again): it returns its timeout error and
// the game asks again, as after any timeout.
void guest_call(Cpu& c, uint32_t fn, std::initializer_list<uint32_t> args);
bool usb_cancel_request(Cpu& c) {
    static const bool off = std::getenv("GSQUAD_USB_GUARD") && !std::strcmp(std::getenv("GSQUAD_USB_GUARD"), "0");  // (testing)
    if (off) return false;
    const uint32_t urb = rd<uint32_t>(c.esp + 8);  // (args: the controller, the URB)
    if ((urb & 0x7FFFFFFFu) >= mem::kMemSize - 0x40) return false;
    const uint16_t flags = rd<uint16_t>(urb + 0x22);
    if (!(flags & 0x08) || (flags & 0x03)) return false;  // (not completed, or queued / already being cancelled: the driver's own way)
    const uint32_t done_fn = rd<uint32_t>(urb + 8), ctx = rd<uint32_t>(urb + 0xC);
    static int logged = 0;
    if (logged++ < 10)
        std::fprintf(stderr, "[usb] %.2f s: a cancel asked for a transfer that had already finished (status %08x%s): dropped, crash avoided\n",
                     log::uptime(), rd<uint32_t>(urb + 4), done_fn == 0x00204ee0 ? ", its waiter woken" : "");
    if (done_fn == 0x00204ee0) guest_call(c, done_fn, {urb, ctx});
    c.eax = 0;
    c.esp += 4 + 8;  // (returned; stdcall, 2 arguments)
    return true;
}

// The cancel itself (fn_00203664) with a transfer not on its ED's list (finished meanwhile, its TDs in the done queue)
// calls fn_002035b8 with the ED's tail, as above: skipped, the HeadP put back on the tail (the list as it was); the
// transfer completes through the done queue.
bool usb_cancel_guard(Cpu& c) {
    static const bool off = std::getenv("GSQUAD_USB_GUARD") && !std::strcmp(std::getenv("GSQUAD_USB_GUARD"), "0");  // (testing)
    if (off || rd<uint32_t>(c.esp) != 0x00203711) return false;  // (only the cancel's call; esi = the ED there)
    const uint32_t base = rd<uint32_t>(0x005081E0);
    const uint32_t ed = c.esi;
    if (!base || ed - base >= mem::kRamSize - 0x40) return false;
    const uint32_t tail = rd<uint32_t>(ed + 4) & ~0xFu;
    if (c.edx - base != tail) return false;
    const uint32_t head = rd<uint32_t>(ed + 8);
    wr<uint32_t>(ed + 8, tail | (head & 0xFu));
    static int logged = 0;
    if (logged++ < 10)
        std::fprintf(stderr, "[usb] %.2f s: a cancel found its transfer already finished (ED %08x, HeadP was %08x): skipped, crash avoided\n",
                     log::uptime(), ed - base, head);
    c.esp += 4;  // (returned)
    return true;
}

// A guest function called from a hook (cdecl; arguments left to right), the registers kept as they were.
void guest_call(Cpu& c, uint32_t fn, std::initializer_list<uint32_t> args) {
    const Cpu saved = c;
    for (auto it = args.end(); it != args.begin();) push32(c, *--it);
    call_indirect(c, fn, 0);
    c = saved;
}

// The first-person gun (option show_gun). The player update fn_0009de60(record) runs the reload's view of
// the gun (player object +0xF4 of the record; its +0x1B0 the step, +0xE0 the gun model): 1 shows the model, starts
// the reload motion and picks the weapon's mesh, 2 slides it up (+0xF8 frames), 3 waits for the motion's end, 4
// slides it down, 5 hides it; 1-4 place it before the camera every frame (fn_000c1be0, fn_000c3810 position,
// fn_000c3840 rotation). Here, while the player plays and isn't reloading: the gun brought up once (steps 1, 2) and
// then held in step 3 with its motion stopped (speed 0) -- the step only set for the update's call, the game
// itself sees 0 (not reloading) as before. A reload takes over as usual; the gun comes back up after it.
// The held gun turned toward the aim and kicked by shots: the position (+0x2A4, copy +0x2F8; camera space, y up)
// and rotation (+0x2C8, copy +0x304; radians) the update just set. GSQUAD_TEST_GUN_AIM=px,py,yaw,pitch,kick_z,kick_pitch.
// Player 2's displayed weapon = player 1's mirrored (user: it moved over a much wider range than player 1's): posed
// as player 1's, then mirrored whole by its frame -- the matrix the player update hands the gun model (fn_000c1be0's
// 0x446190, identity) negated in x for player 2's update call; the renderer winds mirrored triangles the other way
// round (glb::flip_mirrored). (Mirroring only its place left the right-handed model turning about a pivot on its
// wrong side.) GSQUAD_TEST_GUN_P2_OLD=1: the old placement.
const bool kP2Mirror = std::getenv("GSQUAD_TEST_GUN_P2_OLD") == nullptr;
struct GunMirror {
    bool on = false;
    explicit GunMirror(int p) {
        constexpr uint32_t kFrame = 0x446190;
        if (p != 1 || !kP2Mirror || rd<float>(kFrame) != 1.0f) return;
        gpu::pgraph::glb::flip_mirrored(true);
        wr<float>(kFrame, -1.0f), on = true;
    }
    ~GunMirror() {
        if (on) wr<float>(0x446190, 1.0f);
    }
};
void gun_follow(int p, uint32_t model, bool reloading) {
    struct K { float px, py, yaw, pitch, kz, kp; };
    static const K k = [] {
        // (Small moves: the gun stays on its player's side. Turns: -y is toward the right, +x lifts the muzzle.)
        K v{0.035f, 0.06f, -0.12f, 0.15f, 0.035f, 0.03f};  // (user: less sideways travel, subtle kick toward the camera)
        if (const char* e = std::getenv("GSQUAD_TEST_GUN_AIM"))
            std::sscanf(e, "%f,%f,%f,%f,%f,%f", &v.px, &v.py, &v.yaw, &v.pitch, &v.kz, &v.kp);
        return v;
    }();
    float x = 320, y = 240;
    game_aim(p, x, y);
    // The gun trails the aim a little (eased each frame) instead of being bolted to it.
    static float sax[kMaxPlayers], say[kMaxPlayers];
    sax[p] += (std::clamp((x - 320.0f) / 320.0f, -1.2f, 1.2f) - sax[p]) * 0.35f;
    say[p] += (std::clamp((240.0f - y) / 240.0f, -1.0f, 1.0f) - say[p]) * 0.35f;
    const float ax = sax[p], ay = say[p];
    // Recoil: a shot snaps the gun back and the muzzle up at once, then a damped spring brings it home in about five
    // frames with a slight settle past rest; each shot also nudges it a little sideways and rolls it at random (more
    // for shotguns, snipers and the grenade launcher, less for handguns and automatic fire).
    struct Recoil { float x = 0, v = 0, yaw = 0, roll = 0; unsigned long seen = 0; uint32_t rng = 0x9E3779B9u; };
    static Recoil rc[kMaxPlayers];
    Recoil& r = rc[p];
    const unsigned long shot = g_gun_kick_vb[p].load(std::memory_order_relaxed);
    if (shot != r.seen) {
        r.seen = shot;
        const uint32_t w = player_weapon(p), prm = w ? rd<uint32_t>(w) : 0;
        const int cls = prm ? rd<int32_t>(prm + 0x60) : -1;
        const float scale = cls == 4 || cls == 5 || cls == 6 ? 1.6f : cls == 3 ? 0.8f : 0.6f;
        auto rnd = [&r] { r.rng = r.rng * 1664525u + 1013904223u; return float(r.rng >> 8) / float(1u << 24) * 2.0f - 1.0f; };
        r.x = std::min(r.x + scale, 1.6f), r.v = 0;
        r.yaw = rnd() * 0.25f * scale, r.roll = rnd() * 0.4f * scale;
        static const bool trace_k = std::getenv("GSQUAD_TRACE_GUN") != nullptr;
        if (trace_k) std::fprintf(stderr, "[gun] P%d shot at vblank %lu: kick %.2f\n", p + 1, shot, scale);
    } else {
        r.v = r.v * 0.5f - r.x * 0.25f;
        r.x += r.v;
        r.yaw *= 0.7f, r.roll *= 0.7f;
        if (std::fabs(r.x) < 0.002f && std::fabs(r.v) < 0.002f) r.x = r.v = 0;
    }
    // A thrown weapon (Ninja mode's shuriken) has no kick: each throw cocks the hand back (wrist up), flicks it out
    // toward the middle and the aim (wrist down, turned in), then it dips and comes back up with the next star.
    // GSQUAD_TEST_GUN_THROW=reach,lift,cock,flick,drop,frames (test).
    struct Throw { float reach, lift, cock, flick, drop; int frames; };
    static const Throw tk = [] {
        Throw v{0.08f, 0.04f, 0.12f, 0.12f, 0.04f, 14};
        if (const char* e = std::getenv("GSQUAD_TEST_GUN_THROW"))
            std::sscanf(e, "%f,%f,%f,%f,%f,%d", &v.reach, &v.lift, &v.cock, &v.flick, &v.drop, &v.frames);
        return v;
    }();
    static int throw_f[kMaxPlayers] = {-1, -1};
    static unsigned long throw_seen[kMaxPlayers];
    float tp[3] = {}, tr[3] = {};
    {
        const WiiWeapon& ww = wii_weapon();
        const uint32_t w = player_weapon(p);
        static const bool ninja_mode = ninja::overlay_dir().filename() == "ninja";
        const bool thrown = ninja_mode && ww.id && w && rd<uint32_t>(w + 8) == ww.id;
        if (thrown) {
            r.x = r.v = r.yaw = r.roll = 0;
            if (shot != throw_seen[p]) throw_seen[p] = shot, throw_f[p] = 0;
        } else throw_f[p] = -1, throw_seen[p] = shot;
        if (throw_f[p] >= 0) {
            const int f = throw_f[p]++, n = std::max(tk.frames, 8);
            const float side = p == 0 ? 1.0f : -1.0f;
            auto ease = [](float t) { t = std::clamp(t, 0.0f, 1.0f); return t * t * (3 - 2 * t); };
            float out = 0, cock = 0, dip = 0;  // (out: 0..1 along the flick; cock: wrist up 1 .. down -1)
            if (f < 2) cock = ease(float(f + 1) / 2);                                   // cocked back
            else if (f < 5) { const float t = ease(float(f - 1) / 3); out = t, cock = 1 - 2 * t; }  // the flick
            else {                                                                        // back, the next star
                const float t = ease(float(f - 4) / float(n - 4));
                out = 1 - t, cock = -(1 - t), dip = std::sin(t * 3.14159f);
            }
            tp[0] = side * tk.reach * 0.6f * out + ax * tk.reach * 0.3f * out;
            tp[1] = tk.lift * out + ay * tk.reach * 0.3f * out - tk.drop * dip + (cock > 0 ? tk.lift * 0.3f * cock : 0);
            tp[2] = -tk.reach * out + (cock > 0 ? tk.reach * 0.3f * cock : 0);
            tr[0] = (cock > 0 ? tk.cock : tk.flick) * cock;
            tr[1] = -side * 0.25f * out;
            if (f + 1 >= n) throw_f[p] = -1;
        }
    }
    const float kick = r.x;
    // During a reload the gun eases back toward the player a little (down a touch, tipped in), and out again after it.
    static float back[kMaxPlayers];
    back[p] += ((reloading ? 1.0f : 0.0f) - back[p]) * 0.12f;
    static const bool reload_shot = std::getenv("GSQUAD_TEST_GUN_RELOAD_SHOT") != nullptr;  // (test: pictures)
    if (reload_shot && p == 0) {
        static float lastb = 0;
        static int n = 0;
        if (back[p] > 0.9f && lastb <= 0.9f && n < 3) io::request_shot("reload_back" + std::to_string(n++));
        lastb = back[p];
    }

    // GSQUAD_TEST_GUN_RECOIL_SHOT=1 (test): a picture at a shot's strongest kick, and one at rest just before.
    static const bool recoil_shot = std::getenv("GSQUAD_TEST_GUN_RECOIL_SHOT") != nullptr;
    static int recoil_shots = 0;
    if (recoil_shot && p == 0 && recoil_shots < 6) {
        static float last = 0;
        if (kick < 0.01f && last < 0.01f && recoil_shots % 2 == 0 && (g_vblanks.load() % 30) == 0) io::request_shot("recoil_rest"), ++recoil_shots;
        else if (kick > 0.5f && last <= 0.5f && recoil_shots % 2 == 1) io::request_shot("recoil_kick" + std::to_string(recoil_shots)), ++recoil_shots;
        last = kick;
    }
    // GSQUAD_TEST_GUN_BASE_FILE=file (test): lines of 6 numbers (position x y z, rotation x y z) added to the pose,
    // one line per second from vblank GSQUAD_TEST_GUN_BASE_FROM.
    static const std::vector<std::array<float, 7>> base = [] {
        std::vector<std::array<float, 7>> v;
        if (const char* f = std::getenv("GSQUAD_TEST_GUN_BASE_FILE"))
            if (std::FILE* fp = std::fopen(f, "r")) {
                char line[256];
                std::array<float, 7> b{};
                while (std::fgets(line, sizeof line, fp)) {
                    b[6] = 0;  // (7th: player 2's x moved by that much more, outward)
                    if (std::sscanf(line, "%f %f %f %f %f %f %f", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &b[6]) >= 6) v.push_back(b);
                }
                std::fclose(fp);
            }
        // (Later, user: "it would line up with the reload animation" -- the reload's own place and angle, where the
        // arm is whole: turned toward the middle its open sleeve showed. A little to the right.)
        // (User, later still: player 2's should look like player 1's: as far in from the right edge as player 1's from
        // the left -- the gun view's centre isn't x 0, so the mirror needs 0.24 more inward, with its turn kP2Yaw below.)
        if (v.empty()) v.push_back({0.05f, -0.03f, 0.15f, 0, 0, 0, -0.24f});
        return v;
    }();
    static const unsigned long from = std::getenv("GSQUAD_TEST_GUN_BASE_FROM") ? std::strtoul(std::getenv("GSQUAD_TEST_GUN_BASE_FROM"), nullptr, 10) : 0;
    const unsigned long now = g_vblanks.load(std::memory_order_relaxed);
    const auto& B = base[now < from ? 0 : ((now - from) / 60) % base.size()];
    // GSQUAD_TEST_GUN_TIME_STEP=n (test): the held reload motion's clock (+0x14, +0x18 of both its tracks; 0..89)
    // put at n * (second since GSQUAD_TEST_GUN_BASE_FROM), a picture each (gunpose_NN).
    static const int tstep = std::getenv("GSQUAD_TEST_GUN_TIME_STEP") ? std::atoi(std::getenv("GSQUAD_TEST_GUN_TIME_STEP")) : 0;
    if (tstep > 0 && now >= from) {
        const float t = float(((now - from) / 60) * unsigned(tstep) % 90);
        const int32_t an = rd<int32_t>(model + 0xA88);
        const uint32_t set = an >= 0 ? rd<uint32_t>(0x46764C) + uint32_t(an) * 0xCE0 : 0;
        for (uint32_t k2 : {8u, 12u}) {
            const int32_t tr = set ? rd<int32_t>(set + k2) : -1;
            const uint32_t tt = tr >= 0 ? rd<uint32_t>(0x46763C) + uint32_t(tr) * 0xFC : 0;
            if (ram_addr(tt)) wr<float>(tt + 0x14, t), wr<float>(tt + 0x18, t);
        }
        if ((now - from) % 60 == 40 && (now - from) / 60 < 12) {
            char name[32];
            std::snprintf(name, sizeof name, "gunpose_%02lu", (now - from) / 60);
            io::request_shot(name);
        }
    }
    static const int shot_every = std::getenv("GSQUAD_TEST_GUN_SHOT_EVERY") ? std::atoi(std::getenv("GSQUAD_TEST_GUN_SHOT_EVERY")) : 60;
    if (std::getenv("GSQUAD_TEST_GUN_BASE_FILE") && now >= from && (now - from) % unsigned(shot_every) == unsigned(shot_every) * 2 / 3 && (now - from) / 60 < base.size() && !std::getenv("GSQUAD_TEST_GUN_TIME_STEP")) {
        char name[32];
        std::snprintf(name, sizeof name, "gunpose_%02lu", (now - from) / unsigned(shot_every));
        io::request_shot(name);
    }
    // Player 2's gun: player 1's place and turn mirrored onto the right half. (The game's own puts it near the middle:
    // per weapon kind a table of position (0x2B6860, 0x2B6830, 0x2B6800) and rotation (0x18 before) per player, 12
    // bytes each; the entry used is found by its x.)
    if (p == 1)
        for (uint32_t tab : {0x2B6860u, 0x2B6830u, 0x2B6800u})
            if (rd<float>(tab + 12) - rd<float>(0x2B67DC) == rd<float>(model + 0x2A4)) {
                const uint32_t rot = tab - 0x18;
                // (The game takes 0x2B67DC off the table's position.)
                // (kP2Mirror: player 1's own place and turn -- the whole gun mirrored by its frame, gun_mirror_p2)
                const float sx = kP2Mirror ? 1.0f : -1.0f;
                const float pos1[3] = {sx * (rd<float>(tab) - rd<float>(0x2B67DC)), rd<float>(model + 0x2A8), rd<float>(tab + 8) - rd<float>(0x2B67E4)},
                            rot1[3] = {rd<float>(rot), sx * rd<float>(rot + 4), sx * rd<float>(rot + 8)};
                for (uint32_t b : {0x2A4u, 0x2F8u})
                    for (uint32_t i = 0; i < 3; ++i) wr<float>(model + b + i * 4, pos1[i]);
                for (uint32_t b : {0x2C8u, 0x304u})
                    for (uint32_t i = 0; i < 3; ++i) wr<float>(model + b + i * 4, rot1[i]);
                break;
            }
    // (Player 2's sits a little lower than player 1's mirror otherwise: lifted to the same muzzle height.)
    // (and turned less toward the middle: the same right-handed model turned the mirrored way shows its side, looking
    // bigger and swinging further than player 1's)
    static const float kP2Yaw = std::getenv("GSQUAD_TEST_GUN_P2_YAW") ? float(std::atof(std::getenv("GSQUAD_TEST_GUN_P2_YAW"))) : 0.25f;
    static const float kP2Aim = std::getenv("GSQUAD_TEST_GUN_P2_AIM") ? float(std::atof(std::getenv("GSQUAD_TEST_GUN_P2_AIM"))) : 1.0f;  // (its follow of the aim, sideways)
    static const float kP2Turn = std::getenv("GSQUAD_TEST_GUN_P2_TURN") ? float(std::atof(std::getenv("GSQUAD_TEST_GUN_P2_TURN"))) : 0.5f;  // (its turn with the aim)
    static const float kP2Lift = std::getenv("GSQUAD_TEST_GUN_P2_LIFT") ? float(std::atof(std::getenv("GSQUAD_TEST_GUN_P2_LIFT"))) : 0.008f;
    // Each player's gun on their own side: player 2's turn toward the middle mirrored too. (kP2Mirror: player 2's
    // posed as player 1's, its aim mirrored -- the mirror of the whole gun does the rest, so it moves as player 1's.)
    const bool own = p == 0 || kP2Mirror;  // (posed as player 1's)
    const float side = own ? 1.0f : -1.0f;
    const float axs = p == 0 ? ax : kP2Mirror ? -ax : ax * kP2Aim;
    const float axt = p == 0 ? ax : kP2Mirror ? -ax : ax * kP2Turn;
    const float d_pos[3] = {side * B[0] - (own ? 0.0f : B[6]) * side + axs * k.px, B[1] + (own ? 0.0f : kP2Lift) + ay * k.py + kick * 0.003f - back[p] * 0.02f, B[2] + kick * k.kz + back[p] * 0.05f},
                d_rot[3] = {B[3] + ay * k.pitch + kick * k.kp, side * B[4] + (own ? 0.0f : kP2Yaw) + axt * k.yaw + (p && kP2Mirror ? -1.0f : 1.0f) * r.yaw * k.kp * 0.5f,
                            side * (B[5] + back[p] * 0.08f) + r.roll * k.kp * 0.5f};
    for (uint32_t base : {0x2A4u, 0x2F8u})
        for (uint32_t i = 0; i < 3; ++i) wr<float>(model + base + i * 4, rd<float>(model + base + i * 4) + d_pos[i] + tp[i]);
    for (uint32_t base : {0x2C8u, 0x304u})
        for (uint32_t i = 0; i < 3; ++i) wr<float>(model + base + i * 4, rd<float>(model + base + i * 4) + d_rot[i] + tr[i]);
}
struct GunView { int step = 0; uint32_t weapon = 0, model = 0; float held_y = 0; bool held = false; uint32_t kind = 0; };  // (kind: the slot's weapon parameters)
// The gun model's motion put back to its first frame and stopped (clock +0x14/+0x18 of both tracks, its "ended" bit
// 0x80 of +4 cleared -- fn_000c1cc0 reads it), as the held gun has it.
void gun_motion_rewind(Cpu& c, uint32_t model) {
    const int32_t an = rd<int32_t>(model + 0xA88);
    const uint32_t set = an >= 0 ? rd<uint32_t>(0x46764C) + uint32_t(an) * 0xCE0 : 0;
    for (uint32_t k : {8u, 12u}) {
        const int32_t tr = ram_addr(set) ? rd<int32_t>(set + k) : -1;
        const uint32_t t = tr >= 0 ? rd<uint32_t>(0x46763C) + uint32_t(tr) * 0xFC : 0;
        if (!ram_addr(t)) continue;
        wr<float>(t + 0x14, 0);
        wr<float>(t + 0x18, 0);
        wr<uint32_t>(t + 4, rd<uint32_t>(t + 4) & ~0x80u);
    }
    guest_call(c, 0x000c13e0, {model, 0});
}
void gun_set_y(uint32_t model, float y) { wr<float>(model + 0x2A8, y), wr<float>(model + 0x2FC, y); }
GunView g_gun[kMaxPlayers];
bool g_gun_in_call = false;
bool gun_update(Cpu& c) {
    if (g_gun_in_call) return false;
    // Launcher / pause menu option show_gun (GSQUAD_SHOW_GUN): 0 off, both, p1, p2 (read each time: the pause menu
    // can switch it).
    const std::string opt = settings::get("show_gun");
    if (opt.empty() || opt == "0") {
        for (int i = 0; i < kMaxPlayers; ++i)
            if (g_gun[i].step) {  // (switched off while shown: put away by the game's update, as when not in control)
                const uint32_t o = player_object(i);
                if (ram_addr(o) && rd<uint32_t>(o + 0x1B0) == 0 && ram_addr(rd<uint32_t>(o + 0xE0))) guest_call(c, 0x000c2b70, {rd<uint32_t>(o + 0xE0), 1});
                g_gun[i].step = 0, g_gun[i].held = false;
            }
        return false;
    }
    const uint32_t rec = rd<uint32_t>(c.esp + 4);
    if (!ram_addr(rec)) return false;
    const uint32_t obj = rd<uint32_t>(rec + 0xF4);
    if (!ram_addr(obj)) return false;
    int p = -1;
    for (int i = 0; i < kMaxPlayers; ++i)
        if (player_object(i) == obj) p = i;
    const uint32_t model = rd<uint32_t>(obj + 0xE0);
    if (p < 0 || !ram_addr(model)) return false;
    GunView& g = g_gun[p];
    static const bool trace0 = std::getenv("GSQUAD_TRACE_GUN") != nullptr;
    if (trace0 && g_vblanks.load(std::memory_order_relaxed) % 120 == 1)
        std::fprintf(stderr, "[gun] P%d update: reload step %u, game %d, player %d, view step %d\n", p + 1, rd<uint32_t>(obj + 0x1B0),
                     rd<int32_t>(0x458460), player_state(p), g.step);
    if (trace0 && rd<uint32_t>(obj + 0x1B0) != 0) {  // (the reload motion's track, to find its clock)
        const int32_t an = rd<int32_t>(model + 0xA88);
        const uint32_t set = an >= 0 ? rd<uint32_t>(0x46764C) + uint32_t(an) * 0xCE0 : 0;
        const int32_t tr = set ? rd<int32_t>(set + 8) : -1;
        const uint32_t t = tr >= 0 ? rd<uint32_t>(0x46763C) + uint32_t(tr) * 0xFC : 0;
        if (ram_addr(t)) {
            std::fprintf(stderr, "[gun] track %d:", tr);
            for (uint32_t o = 0; o < 0x40; o += 4) std::fprintf(stderr, " %x=%g", o, rd<float>(t + o));
            std::fprintf(stderr, " | step %u\n", rd<uint32_t>(obj + 0x1B0));
        }
    }
    const bool wanted = (opt == "both" || (opt == "p1" && p == 0) || (opt == "p2" && p == 1)) && !training::gun_hidden(p);
    if (!wanted && !g.step) return false;  // (this player's gun not shown: the game's own reload view as it is)
    if (rd<uint32_t>(obj + 0x1B0) != 0) {  // the game's own reload: run as it is, then put where the held gun is
        g.step = 0;
        g_gun_in_call = true;
        {
            GunMirror m(p);
            guest_call(c, 0x0009de60, {rec});
        }
        g_gun_in_call = false;
        uint32_t st = rd<uint32_t>(obj + 0x1B0);
        // From a held gun no slide up (it is up already) and none down at the end: the motion's end goes straight
        // back to holding it (user: the gun should line up with the reload animation).
        if (g.held && gameplay_active() && player_state(p) == 2) {
            if (st == 2) wr<uint32_t>(obj + 0xF8, 0);  // (slid up by the next update)
            if (st == 4 || st == 5) {
                wr<uint32_t>(obj + 0x1B0, 0);
                gun_motion_rewind(c, model);
                g = {3, player_weapon(p), model, g.held_y, true, player_weapon(p) ? rd<uint32_t>(player_weapon(p)) : 0};
                st = 3;
            }
            if (st == 2 || st == 3) gun_set_y(model, g.held_y);
        }
        if (st >= 1 && st <= 4) gun_follow(p, model, true);
        c.esp += 4;  // (returned)
        return true;
    }
    // Not in the sniper sections (user; mission 3's jungle after the first enemies): the game hands the player its
    // own scoped rifle there, the CAC80 (weapon 27, class +0x60 = 8; ids 26-31 are such event weapons) -- not the
    // sniper rifles players pick (class 4), which keep the gun shown.
    const uint32_t wp = player_weapon(p), wprm = wp ? rd<uint32_t>(wp) : 0;
    const bool sniper = ram_addr(wprm) && rd<int32_t>(wprm + 0x60) == 8;
    if (!gameplay_active() || player_state(p) != 2 || sniper || !wanted) {
        if (g.step) guest_call(c, 0x000c2b70, {model, 1});  // hidden
        g.step = 0;
        g.held = false;
        return false;
    }
    const uint32_t w = player_weapon(p);
    // Another gun, or hidden meanwhile (the mission's start hides it): brought up again.
    // (a gun swapped within the slot too: Training's Shooting Match hands everyone the M209)
    const uint32_t kind = w ? rd<uint32_t>(w) : 0;
    if (g.step && (w != g.weapon || kind != g.kind || model != g.model || (rd<uint32_t>(model) & 0x4000))) g.step = 0, g.held = false;
    if (!g.step) g = {1, w, model, g.held_y, false, kind};
    const int step = g.step;
    wr<uint32_t>(obj + 0x1B0, uint32_t(step));
    g_gun_in_call = true;
    {
        GunMirror m(p);
        guest_call(c, 0x0009de60, {rec});
    }
    g_gun_in_call = false;
    const uint32_t after = rd<uint32_t>(obj + 0x1B0);
    if (step == 1 && after) guest_call(c, 0x000c13e0, {model, 0});  // the motion stopped where it starts
    if (after == 3) g.held_y = rd<float>(model + 0x2A8), g.held = true;  // (its height before the aim's move)
    static const bool trace_pos = std::getenv("GSQUAD_TRACE_GUN") != nullptr;
    if (trace_pos && after && g_vblanks.load(std::memory_order_relaxed) % 240 < 2)
        std::fprintf(stderr, "[gun] P%d obj+8 %u game pos %.3f %.3f %.3f rot %.3f %.3f %.3f\n", p + 1, rd<uint32_t>(obj + 8), rd<float>(model + 0x2A4),
                     rd<float>(model + 0x2A8), rd<float>(model + 0x2AC), rd<float>(model + 0x2C8), rd<float>(model + 0x2CC), rd<float>(model + 0x2D0));
    if (after) gun_follow(p, model, false);
    if (trace_pos && after && g_vblanks.load(std::memory_order_relaxed) % 240 < 2)
        std::fprintf(stderr, "[gun] P%d final pos %.3f %.3f %.3f rot %.3f %.3f %.3f\n", p + 1, rd<float>(model + 0x2A4), rd<float>(model + 0x2A8),
                     rd<float>(model + 0x2AC), rd<float>(model + 0x2C8), rd<float>(model + 0x2CC), rd<float>(model + 0x2D0));
    // 0: the update put it away itself (fn_000220f0 at its start: the player not in control, e.g. a camera
    // scene) -- tried again next time. Past 3 (the motion ended after all): held at 3.
    g.step = after == 0 ? 0 : after <= 3 ? int(after) : 3;
    wr<uint32_t>(obj + 0x1B0, 0);
    static const bool trace = std::getenv("GSQUAD_TRACE_GUN") != nullptr;
    if (trace && step != g.step) std::fprintf(stderr, "[gun] P%d step %d -> %d (weapon %08x, model %08x flags %08x)\n", p + 1, step, g.step, w, model, rd<uint32_t>(model));
    if (trace && g_vblanks.load(std::memory_order_relaxed) % 120 == 0)
        std::fprintf(stderr, "[gun] P%d pos %.3f %.3f %.3f rot %.3f %.3f %.3f\n", p + 1, rd<float>(model + 0x2A4), rd<float>(model + 0x2A8),
                     rd<float>(model + 0x2AC), rd<float>(model + 0x2C8), rd<float>(model + 0x2CC), rd<float>(model + 0x2D0));
    c.esp += 4;  // (returned)
    return true;
}

bool guest_hook(Cpu& c, uint32_t entry) {
    switch (entry) {
        case 0x002034c4: usb_td_walk_guard(c); return false;
        case 0x002035b8: return usb_cancel_guard(c);
        case 0x00201c01: return usb_cancel_request(c);
        case 0x00049770: case 0x00049bc0: game_print(c); return false;
        case 0x0009c9a0: player_hit(c); return false;
        case 0x0001b850: shot_fired(c); return false;
        case 0x0009de60: return gun_update(c);
        case 0x0002bec0: card_forget(c); return false;
        case 0x00082210: return wide_aim(c);
        case 0x0007f110: return mission_max_level(c);
        case 0x0002c000: return card_record_copy(c);
        case 0x00019fc0: return wii_weapon_lookup(c);
        case 0x0009abd0: return wii_loadout_id(c);
        case 0x000c77c0: return wii_held_gun(c);
        case 0x00019690: return wii_hud_row(c);
        case 0x000197a0: return wii_hud_rounds(c);
        case 0x000d6590: return wii_dry_click(c);  // (and ninja_cry)
        case 0x00038fa0: return wii_profile_menu(c);
        case 0x0007e090: wii_next_state(c); return false;
        case 0x000d07e0: case 0x00099ad0: case 0x000999d0: case 0x0006c680: case 0x0009c280: case 0x000b84f0:
        case 0x00095a30: case 0x00028c00: case 0x00028dc0: case 0x00029730: return training::guest_hook(c, entry);
        case 0x0009ab50: return ninja_costume(c, 0x22C038);
        case 0x0009ab90: return ninja_costume(c, 0x22C0B8);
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
