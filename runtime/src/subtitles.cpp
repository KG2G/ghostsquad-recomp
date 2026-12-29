// Translated subtitles (see subtitles.h).
#include "subtitles.h"

#include <imgui.h>
#include <miniz.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <list>
#include <set>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "gpu/nv2a.h"
#include "i18n.h"
#include "install.h"
#include "log.h"
#include "settings.h"
#include "updater.h"

namespace gsq::subtitles {
namespace {

#include "font_subr.inc"  // (kSubtitleFontRegular: third_party/fonts/NotoSans-subtitles-regular.ttf, embedded by CMake)
#include "font_words.inc"  // (kWordsFontBold / Black / Serif: third_party/fonts/Noto*-words-*.ttf)

namespace fs = std::filesystem;

// A line's ID as the game's capdat file keeps it: letter << 24 | scene << 16 | line << 8 | kind letter ('S', 'A', ...),
// written V010_000S.
bool parse_id(const std::string& s, uint32_t& id) {
    if (s.size() != 9 || s[0] < 'A' || s[0] > 'Z' || s[4] != '_' || s[8] < 'A' || s[8] > 'Z') return false;
    for (int i : {1, 2, 3, 5, 6, 7})
        if (s[size_t(i)] < '0' || s[size_t(i)] > '9') return false;
    const uint32_t scene = uint32_t(std::atoi(s.substr(1, 3).c_str())), line = uint32_t(std::atoi(s.substr(5, 3).c_str()));
    if (scene > 255 || line > 255) return false;
    id = uint32_t(uint8_t(s[0])) << 24 | scene << 16 | line << 8 | uint8_t(s[8]);
    return true;
}
std::string id_name(uint32_t id) {
    char b[16];
    std::snprintf(b, sizeof b, "%c%03u_%03u%c", char(id >> 24), (id >> 16) & 0xFF, (id >> 8) & 0xFF, char(id & 0xFF));
    return b;
}
// A word's name: capitals, digits and _ ("SKIP_PROMPT").
bool word_key(const std::string& s) {
    if (s.empty() || s[0] < 'A' || s[0] > 'Z') return false;
    for (char c : s)
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}
std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    return s.substr(i);
}

// Chinese (and Japanese) text has no spaces: the places a line may break there get a zero-width space (U+200B), which
// the layout breaks at without putting a space in. Not before closing punctuation, not after opening.
constexpr const char* kBreakUtf8 = "\xE2\x80\x8B";
bool ideograph(uint32_t c) { return (c >= 0x3040 && c <= 0x30FF) || (c >= 0x3400 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF); }
bool closing(uint32_t c) {
    for (const char32_t k : std::u32string_view(U"\uFF0C\u3002\uFF01\uFF1F\u3001\uFF1A\uFF1B\uFF09\u300D\u300F\u201D\u2019\u2026\uFF05\u00B7,.!?:;)%"))
        if (c == uint32_t(k)) return true;
    return false;
}
bool opening(uint32_t c) {
    for (const char32_t k : std::u32string_view(U"\uFF08\u300C\u300E\u201C\u2018("))
        if (c == uint32_t(k)) return true;
    return false;
}
std::string with_breaks(const std::string& s) {
    std::string out;
    uint32_t prev = 0;
    for (size_t i = 0; i < s.size();) {
        const uint8_t c = uint8_t(s[i]);
        const size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        uint32_t cp = n == 1 ? c : n == 2 ? c & 0x1F : n == 3 ? c & 0x0F : c & 0x07;
        for (size_t k = 1; k < n && i + k < s.size(); ++k) cp = cp << 6 | (uint8_t(s[i + k]) & 0x3F);
        if (prev && (ideograph(prev) || closing(prev)) && (ideograph(cp) || opening(cp)) && !closing(cp) && !opening(prev) &&
            (ideograph(prev) || ideograph(cp)))
            out += kBreakUtf8;
        out.append(s, i, n);
        prev = cp;
        i += n;
    }
    return out;
}

// Lines whose picture leaves gaps the game fills in (the code's colours after each arrow): a tab ("\t" in the file)
// moves on to the next stop, where the English picture has its next piece (picture pixels).
struct Stops {
    uint32_t id;
    float x[3];
};
constexpr Stops kStops[] = {
    {uint32_t('V') << 24 | 10u << 16 | 10u << 8 | 'S', {192, 231, 270}},  // V010_010S: a code, three arrows the game fills in
    {uint32_t('J') << 24 | 20u << 16 | 40u << 8 | 'S', {297, 355, 1e9f}},  // J020_040S: wire order, two arrows the game fills in
};

// The renderer's texture content hash (gl_backend.cpp hash_bytes: the same function, the same bytes).
uint64_t hash_bytes(const uint8_t* p, size_t n) {
    uint64_t h0 = 0x9E3779B97F4A7C15ull ^ n, h1 = 0xC2B2AE3D27D4EB4Full, h2 = 0x165667B19E3779F9ull, h3 = 0x27D4EB2F165667C5ull;
    size_t i = 0;
    auto mix = [](uint64_t h, uint64_t v) { h = (h ^ v) * 0xFF51AFD7ED558CCDull; return h ^ (h >> 29); };
    for (; i + 32 <= n; i += 32) {
        uint64_t v[4];
        std::memcpy(v, p + i, 32);
        h0 = mix(h0, v[0]);
        h1 = mix(h1, v[1]);
        h2 = mix(h2, v[2]);
        h3 = mix(h3, v[3]);
    }
    uint64_t h = mix(mix(mix(h0, h1), h2), h3);
    for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

std::unordered_map<uint32_t, std::string> g_lines;  // translations by ID (read-only once loaded)
std::string g_lang;
// The pictures of the translated lines, by content hash (filled by the loader thread, then read-only).
struct Pic {
    uint32_t id;
    int w, h;  // the picture's size (pixels)
    int top, left;  // where its text starts (the first row and column with ink, as shown: the data is bottom-up)
};
std::unordered_map<uint64_t, Pic> g_pics;
std::atomic<bool> g_ready{false};

// What the game shows now (renderer -> window loop).
std::mutex g_cur_m;
struct Cur {
    uint32_t id = 0;
    int w = 0, h = 0, top = 2, left = 2;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0, alpha = 1;
    uint64_t ns = 0;  // when the game last drew it
} g_cur;
constexpr uint64_t kStaleNs = 150'000'000;  // not drawn for this long: gone (the game draws it each frame)

ImGuiContext* g_ctx = nullptr;
std::mutex g_ui_m;
std::shared_ptr<const gpu::dev::UiDraw> g_ui;
std::map<int, std::shared_ptr<const gpu::dev::UiTexture>> g_textures;
int g_next_tex = 1 << 20;  // (ids apart from the pause menu's)
uint64_t g_ui_version = 0;
void publish(std::shared_ptr<const gpu::dev::UiDraw> d) {
    std::lock_guard lk(g_ui_m);
    g_ui = std::move(d);
}

fs::path game_dir() {
    const char* root = std::getenv("GSQUAD_GAME_DIR");
    return root && *root ? fs::path(root) : fs::path("work/fs");
}

// A gzip member's data (the capdat entries: gzip with a file name; `size` unpacked, from the entry). Empty: not one.
std::vector<uint8_t> gunzip(const uint8_t* p, size_t n, uint32_t size) {
    if (n < 18 || p[0] != 0x1F || p[1] != 0x8B || p[2] != 8) return {};
    const uint8_t flags = p[3];
    size_t i = 10;
    if (flags & 4) {
        if (i + 2 > n) return {};
        i += 2 + size_t(p[i] | p[i + 1] << 8);
    }
    for (int bit : {8, 16})
        if (flags & bit) {
            while (i < n && p[i]) ++i;
            ++i;
        }
    if (flags & 2) i += 2;
    if (i >= n) return {};
    std::vector<uint8_t> out(size);
    const size_t got = tinfl_decompress_mem_to_mem(out.data(), out.size(), p + i, n - i, 0);
    if (got == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED || got < 0x800) return {};
    out.resize(got);
    return out;
}

// The pictures of the translated lines in the game's capdat file: each entry {offset, ID, packed size, size} holds a
// gzipped XPR (one linear A8R8G8B8 texture, its data from 0x800) -- hashed as the renderer will see it in memory.
void index_pictures() {
    std::ifstream f(game_dir() / "media" / "capdat_e.bin", std::ios::binary);
    const std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    auto le32 = [&](size_t o) { return o + 4 <= d.size() ? uint32_t(d[o] | d[o + 1] << 8 | d[o + 2] << 16 | uint32_t(d[o + 3]) << 24) : 0u; };
    const uint32_t count = le32(4), table = le32(8);
    int found = 0;
    for (uint32_t k = 0; k < count && k < 4096; ++k) {
        const size_t e = table + size_t(k) * 16;
        const uint32_t off = le32(e), id = le32(e + 4), packed = le32(e + 8), size0 = le32(e + 12);
        if (!g_lines.count(id) || size_t(off) + packed > d.size()) continue;
        const std::vector<uint8_t> x = gunzip(d.data() + off, packed, std::min(size0, 1u << 22));
        if (x.size() < 0x800 || std::memcmp(x.data(), "XPR0", 4)) continue;
        // The texture resource at 12: common, data, lock, format, size (w-1 | (h-1) << 12 | (pitch/64-1) << 24).
        const uint32_t size = uint32_t(x[28] | x[29] << 8 | x[30] << 16 | uint32_t(x[31]) << 24);
        const int w = int(size & 0xFFF) + 1, h = int((size >> 12) & 0xFFF) + 1, pitch = int((size >> 24) + 1) * 64;
        if (size_t(0x800) + size_t(pitch) * size_t(h) > x.size()) continue;
        // Where the text starts: its pictures differ (the first capital's top 2 to 7 pixels down). Rows are stored
        // bottom-up (the game draws them flipped).
        const uint8_t* px = x.data() + 0x800;
        int top = 2, left = 2;
        for (int r = 0, found_row = 0; r < h && !found_row; ++r) {
            int n = 0;
            for (int c = 0; c < w; ++c) n += px[size_t(h - 1 - r) * size_t(pitch) + size_t(c) * 4 + 3] > 128;
            if (n > 2) top = r, found_row = 1;
        }
        for (int c = 0, found_col = 0; c < w && !found_col; ++c)
            for (int r = 0; r < h; ++r)
                if (px[size_t(r) * size_t(pitch) + size_t(c) * 4 + 3] > 128) { left = c; found_col = 1; break; }
        // (The renderer hashes the texture's bytes: pitch x height for a linear texture; w x 4 too, should it count so.)
        g_pics[hash_bytes(px, size_t(pitch) * size_t(h))] = {id, w, h, top, left};
        g_pics[hash_bytes(px, size_t(w) * 4 * size_t(h))] = {id, w, h, top, left};
        ++found;
    }
    std::fprintf(stderr, "[subtitles] %d of the game's %u subtitle pictures translated\n", found, count);
    if (found) g_ready = true;
}

// ---- Words in pictures (sprite files): which sprite says what, in which kind of lettering.
enum Style : uint8_t { kSans, kHeavy, kCard, kSerif, kSerifUp, kLogo, kPrint, kStamp, kNarrow, kNeon, kHud, kGold, kReload, kHollow };  // (kReload: RELOAD's gold letters; kHollow: its white outline copy)  // (kGold: the entry screen's GAME START / OK)  // (kNeon: the big green words, a set look)  // (kNarrow: regular, narrow)  // (kStamp: words in a tilted stamp)  // (kPrint: the printing font, tall and narrow)
struct Entry {
    uint8_t file;  // kSpriteFiles
    uint16_t sprite;
    const char* key;
    Style style;
    int8_t align = -1;  // (0 left, 1 centre, 2 right: a piece of a sentence made of pictures; -1 as measured)
};
constexpr const char* kSpriteFiles[] = {"spr_common.xts", "spr_game_en.xts", "spr_calibration.xts", "spr_select.xts", "spr_tutorial.xts",
                                        "spr_card.xts", "spr_anime_game.xts"};
constexpr Entry kEntries[] = {
    // (the big green words: MISSION over START when the player takes control, over CLEARED / ABORTED at the end)
    {6, 80, "BIG_MISSION", kNeon}, {6, 79, "BIG_START", kNeon}, {6, 86, "BIG_CLEARED", kNeon}, {6, 87, "BIG_ABORTED", kNeon},
    {6, 78, "TIME_UP", kNeon}, {6, 81, "YOU_GAVE_UP", kNeon}, {6, 82, "GAME_OVER", kNeon}, {6, 83, "GAME_OVER", kNeon},
    {6, 84, "CONTINUE", kNeon}, {6, 85, "CONTINUE", kNeon},
    {6, 154, "RELOAD", kReload}, {6, 156, "RELOAD", kHollow},  // (#155 its orange glow: no letters to read, left as it is)
    {6, 32, "MISSION_LEVEL", kHud},  // (the HUD's MISSION LEVEL, its number drawn by the game after it)
    // (the player data screen: entry, customize)
    {5, 60, "SELECT_WEAPON", kNarrow}, {5, 61, "SELECT_NAME", kNarrow}, {5, 62, "SELECT_COSTUME", kNarrow}, {5, 173, "ACCEPTING_ENTRY", kSerifUp},
    {5, 231, "PLEASE_WAIT", kSerifUp}, {5, 250, "CONFIG", kNarrow}, {5, 257, "SUBTITLES_ON", kNarrow}, {5, 258, "SUBTITLES_OFF", kNarrow},
    {5, 259, "APPEARANCE_SIMPLE", kNarrow}, {5, 261, "APPEARANCE_NORMAL", kNarrow}, {5, 262, "CHANGE_APPEARANCE", kNarrow},
    {5, 323, "CHARACTER_CHANGE", kHeavy}, {5, 325, "GAME_START", kGold}, {5, 326, "OK", kGold}, {5, 327, "NEXT", kNarrow},
    {5, 329, "CUSTOMIZE", kNarrow}, {5, 330, "BACK", kNarrow}, {5, 395, "TIME", kHeavy},
    // (the tutorial's firing modes)
    {4, 30, "MODE_3SHOT_BURST", kHeavy}, {4, 31, "MODE_SEMI_AUTO", kHeavy}, {4, 32, "MODE_FULL_AUTO", kHeavy},
    // (mission select)
    {3, 10, "CHOOSE_LEVEL", kHeavy}, {3, 87, "CHOOSE_LEVEL", kHeavy}, {3, 92, "CHOOSE_LEVEL_LINE", kSans},
    {3, 11, "MISSION_SELECT", kHeavy}, {3, 12, "CHOOSE_MISSION", kSans}, {3, 13, "MISSION_LEVEL_SELECT", kHeavy},
    {3, 27, "MISSION_3", kHeavy}, {3, 28, "MISSION_2", kHeavy}, {3, 29, "MISSION_1", kHeavy},
    {3, 34, "NAME_JUNGLE_BREAK", kSans}, {3, 36, "NAME_AIRFORCE_ONE", kSans}, {3, 38, "NAME_GRAND_VILLA", kSans},
    {3, 75, "ACHIEVEMENT_RATE", kSans}, {3, 89, "NOT_AVAILABLE", kHeavy}, {3, 78, "STAMP_CLEAR", kStamp}, {3, 91, "STAMP_ABORTED", kStamp},
    // (the tutorial)
    {4, 10, "TUT_ACTION_BUTTON", kSans, 0}, {4, 12, "TUT_PULL_THE", kSans, 2}, {4, 13, "TUT_USE_ACTION", kSans},
    {4, 15, "TUT_SHOT_MODE", kSans}, {4, 17, "TUT_GRIPS", kSans}, {4, 27, "SHOOTING_STANCE", kHeavy},
    {4, 37, "TUT_SIGHT_STABLE", kSans}, {4, 39, "SHOT_SELECTOR", kHeavy}, {4, 44, "ACTION_BUTTON", kHeavy},
    // (the aim calibration screen)
    {2, 1, "CALIB_HINT", kSans}, {2, 2, "CALIB_TITLE", kSans}, {2, 11, "PRESS_START_TO_SKIP", kHeavy}, {2, 14, "CALIBRATION", kHeavy},
    {0, 0, "CARD_CANT_USE", kCard}, {0, 13, "CONTINUE", kHeavy}, {0, 14, "SKIP_PROMPT", kHeavy},
    {0, 15, "CARD_READING", kCard}, {0, 17, "CARD_COUNT_LOW", kCard}, {0, 19, "CARD_TAKE_WITH_YOU", kCard},
    {0, 21, "CARD_ACCEPTING", kCard}, {0, 22, "CARD_TAKE_OUT", kCard}, {0, 24, "CARD_EXPIRED", kCard},
    {0, 26, "CARD_WRITE_FAILURE", kCard}, {0, 28, "CARD_PLAYABLE", kCard}, {0, 30, "CARD_UNUSABLE", kCard},
    {0, 32, "CARD_RECORDED", kCard}, {0, 34, "CARD_FULL", kCard}, {0, 36, "CARD_WRITING", kCard},
    {0, 38, "CARD_DAMAGED", kCard}, {0, 40, "CARD_ACCESSING", kCard}, {0, 44, "PRESS_START", kHeavy},
    {0, 45, "CARD_GAMES_LEFT", kCard}, {0, 47, "INSERT_MORE_COINS", kHeavy}, {0, 48, "INSERT_COINS", kHeavy},
    {0, 49, "HOLD_YOUR_FIRE", kHeavy}, {0, 50, "GAME_OVER", kHeavy}, {1, 1, "METER_RED_BACKUP", kSans},
    {1, 2, "HAND_TO_HAND_INFO", kSans}, {1, 3, "NIGHT_VISION_CONTROL", kSerif}, {1, 4, "SHOOT_PANEL_TACTIC", kSerifUp},
    {1, 14, "ALERT_INDICATOR", kSerif}, {1, 19, "KILL_BEFORE_RED", kSans}, {1, 20, "METER_RISES", kSans},
    {1, 21, "START_ACTION_PUSH", kSans}, {1, 22, "STOP_MISSILE", kSans}, {1, 23, "METER_MAX_BACKUP", kSans},
    {1, 24, "RELOAD_MISSILE", kSans}, {1, 25, "ENEMIES_THROUGH", kSans}, {1, 41, "TAC_DUEL", kSans},
    {1, 182, "TAC_DUEL", kSans}, {1, 229, "TAC_DUEL", kSans}, {1, 42, "SAVED_MCCOY", kSans},
    {1, 44, "SAVED_MCCOY", kSans}, {1, 45, "SAVED_MCCOY", kSans}, {1, 43, "TAC_RUIN", kSans},
    {1, 184, "TAC_RUIN", kSans}, {1, 233, "TAC_RUIN", kSans}, {1, 46, "NO_NOISE_KNIFE", kSans},
    {1, 47, "MINE_TIMER", kSans}, {1, 48, "BATTERY_RECHARGE", kSans}, {1, 49, "LIGHT_OFF_CHARGE", kSans},
    {1, 50, "METER_JUMP", kSans}, {1, 51, "MISSILE_LOCK", kSans}, {1, 52, "CUT_WIRES", kSans},
    {1, 59, "PUSH_REPEAT_MINE", kSerif}, {1, 60, "HANDCUFFS", kSerif}, {1, 66, "CONFERENCE_ROOM", kSans},
    {1, 69, "CONFERENCE_ROOM", kSans}, {1, 71, "CONFERENCE_ROOM", kSans}, {1, 67, "RELEASING_HOSTAGES", kSans},
    {1, 91, "RELEASING_HOSTAGES", kSans}, {1, 150, "RELEASING_HOSTAGES", kSans}, {1, 68, "LEFT_DOOR", kSans},
    {1, 226, "LEFT_DOOR", kSans}, {1, 285, "LEFT_DOOR", kSans}, {1, 70, "B_AREA_ON", kSans}, {1, 72, "A_AREA_ON", kSans},
    {1, 73, "KILL_WITHIN_SECONDS", kSans}, {1, 74, "WIPE_WITHIN_SECONDS", kSans}, {1, 75, "SWITCH_BREAKER", kSans},
    {1, 76, "DEFEAT_TIME_LIMIT", kSans}, {1, 77, "CIRCUIT_B_ON", kSerif}, {1, 78, "CIRCUIT_A_ON", kSerif},
    {1, 79, "SEARCH_THERMO", kSerif}, {1, 85, "TOOLS_LANDMINE", kSerif}, {1, 86, "PRESS_CUT_WIRE", kSerif},
    {1, 87, "TOOLS_WIRE", kSerif}, {1, 88, "HOLD_FLASHLIGHT", kSerif}, {1, 89, "TAC_TERRORIST_RAID", kSans},
    {1, 260, "TAC_TERRORIST_RAID", kSans}, {1, 273, "TAC_TERRORIST_RAID", kSans}, {1, 90, "TAC_DIVERSION", kSans},
    {1, 146, "TAC_DIVERSION", kSans}, {1, 149, "TAC_DIVERSION", kSans}, {1, 92, "TAC_ELECTRIC", kSans},
    {1, 185, "TAC_ELECTRIC", kSans}, {1, 188, "TAC_ELECTRIC", kSans}, {1, 93, "COVER_COMRADES", kSans},
    {1, 94, "FLASHLIGHT_CONTROL", kSerif}, {1, 95, "SECOND_FLOOR", kSerif}, {1, 106, "RELOAD_TAKES_TIME", kSerif},
    {1, 107, "FIRE_GRENADE", kSerif}, {1, 108, "PULL_TRIGGER_START", kSerif}, {1, 109, "HOLD_RELEASE_HOSTAGE", kSerif},
    {1, 113, "TAC_GIVE_COVER", kSans}, {1, 258, "TAC_GIVE_COVER", kSans}, {1, 262, "TAC_GIVE_COVER", kSans},
    {1, 268, "TAC_GIVE_COVER", kSans}, {1, 275, "TAC_GIVE_COVER", kSans}, {1, 281, "TAC_GIVE_COVER", kSans},
    {1, 114, "TAC_ASSAULT", kSans}, {1, 220, "TAC_ASSAULT", kSans}, {1, 265, "TAC_ASSAULT", kSans},
    {1, 269, "TAC_ASSAULT", kSans}, {1, 278, "TAC_ASSAULT", kSans}, {1, 283, "TAC_ASSAULT", kSans},
    {1, 115, "TAC_FLASHLIGHT", kSans}, {1, 148, "TAC_FLASHLIGHT", kSans}, {1, 151, "TAC_FLASHLIGHT", kSans},
    {1, 116, "B_AREA_OFF", kSans}, {1, 117, "KNIFE_CONTROL", kSans}, {1, 118, "REMOVE_LANDMINES", kSans},
    {1, 119, "SNIPE_THERMO", kSans}, {1, 120, "HEADSHOT_SINGLE", kSans}, {1, 121, "HEAD_SHOT", kSans},
    {1, 122, "LIGHT_BATTERY", kSans}, {1, 123, "TRIGGER_AFTER_SECONDS", kSans}, {1, 124, "DETAIN_HOSTAGES", kSans},
    {1, 125, "RELOAD_EACH_SHOT", kSans}, {1, 127, "SNIPE_THERMO_2", kSerif}, {1, 128, "JUNGLE", kSerif},
    {1, 129, "CONFIRMED", kSerif}, {1, 130, "BODYGUARDS", kSerif}, {1, 131, "CLEAR", kLogo},
    {1, 136, "GRENADES_AUTO", kSerif}, {1, 137, "ALERT_RED", kSerif}, {1, 139, "ALERT_RED", kSerif},
    {1, 138, "ALERT_BLUE", kSerif}, {1, 173, "ALERT_BLUE", kSerif}, {1, 143, "TAC_HAND_TO_HAND", kSans},
    {1, 264, "TAC_HAND_TO_HAND", kSans}, {1, 277, "TAC_HAND_TO_HAND", kSans}, {1, 144, "TAC_RIVER", kSans},
    {1, 183, "TAC_RIVER", kSans}, {1, 187, "TAC_RIVER", kSans}, {1, 145, "TAC_DETAIN", kSans},
    {1, 147, "TAC_DETAIN", kSans}, {1, 234, "TAC_DETAIN", kSans}, {1, 154, "POINT_OFFSCREEN", kHeavy},
    {1, 155, "SHOOT_DOWN", kSans}, {1, 156, "UNDERGROUND", kSerif}, {1, 157, "WIPE_RUINS", kSerif},
    {1, 158, "ESCAPE", kSerif}, {1, 159, "INTO_RUINS", kSerif}, {1, 160, "SNIPE_COVER", kSerif},
    {1, 161, "PRESIDENT_PRIORITY", kSerif}, {1, 162, "THERMO_CONTROL", kSerif}, {1, 163, "RESCUE_PASSENGER", kSerif},
    {1, 164, "WIPE_RESCUE", kSerif}, {1, 165, "DIVERSION_OUTSIDE", kSerif}, {1, 166, "BASEMENT", kSerif},
    {1, 167, "FIRST_FLOOR", kSerif}, {1, 168, "FIRST_FLOOR_2", kSerif}, {1, 170, "FAILED", kLogo},
    {1, 171, "EXCELLENT", kLogo}, {1, 172, "EXCELLENT", kLogo}, {1, 211, "EXCELLENT", kLogo},
    {1, 174, "SAFE_TIMING", kSerif}, {1, 176, "TAC_TRAP_DISARM", kSans}, {1, 221, "TAC_TRAP_DISARM", kSans},
    {1, 228, "TAC_TRAP_DISARM", kSans}, {1, 177, "TAC_SNIPE", kSans}, {1, 181, "TAC_SNIPE", kSans},
    {1, 186, "TAC_SNIPE", kSans}, {1, 178, "TAC_DYNAMIC_ENTRY", kSans}, {1, 222, "TAC_DYNAMIC_ENTRY", kSans},
    {1, 230, "TAC_DYNAMIC_ENTRY", kSans}, {1, 179, "TAC_KNIFE_GRAPPLE", kSans}, {1, 223, "TAC_KNIFE_GRAPPLE", kSans},
    {1, 231, "TAC_KNIFE_GRAPPLE", kSans}, {1, 180, "TAC_NIGHT_VISION", kSans}, {1, 224, "TAC_NIGHT_VISION", kSans},
    {1, 232, "TAC_NIGHT_VISION", kSans}, {1, 189, "ENEMY_HIDEOUT", kSerif}, {1, 190, "BREAK_RIGHT_DOOR", kSerif},
    {1, 191, "SEARCH_NIGHT", kSerif}, {1, 192, "SEARCH_PASSENGER", kSerif}, {1, 196, "SEARCH_PASSENGER", kSerif},
    {1, 193, "SEARCH_CONFERENCE", kSerif}, {1, 194, "CIRCUIT_A_OFF", kSerif}, {1, 195, "CIRCUIT_B_OFF", kSerif},
    {1, 197, "POWER_ROOM", kSerif}, {1, 198, "MAKE_ENTRY", kSerif}, {1, 200, "MAKE_ENTRY", kSerif},
    {1, 199, "BACKUP_OUTSIDE", kSerif}, {1, 201, "RESCUE_CAPTIVE", kSerif}, {1, 202, "WIPE_CONTROL", kSerif},
    {1, 203, "SMOKE_ENTRY", kSerif}, {1, 204, "TIME_BOMB", kSerif}, {1, 207, "DANGER", kHeavy},
    {1, 217, "TAC_STEALTH", kSans}, {1, 261, "TAC_STEALTH", kSans}, {1, 274, "TAC_STEALTH", kSans},
    {1, 218, "TAC_THERMO", kSans}, {1, 257, "TAC_THERMO", kSans}, {1, 266, "TAC_THERMO", kSans},
    {1, 267, "TAC_THERMO", kSans}, {1, 279, "TAC_THERMO", kSans}, {1, 280, "TAC_THERMO", kSans},
    {1, 219, "RIGHT_DOOR", kSans}, {1, 225, "RIGHT_DOOR", kSans}, {1, 282, "RIGHT_DOOR", kSans},
    {1, 227, "TAC_BACK_UP", kSans}, {1, 287, "TAC_BACK_UP", kSans}, {1, 288, "TAC_BACK_UP", kSans},
    {1, 241, "REMOVE_TRAPS", kSerif}, {1, 242, "RIGHT_COTTAGE", kSerif}, {1, 243, "CENTER_COTTAGE", kSerif},
    {1, 244, "LEFT_COTTAGE", kSerif}, {1, 245, "BREAK_LEFT_DOOR", kSerif}, {1, 246, "CARRY_ON", kSerif},
    {1, 248, "CAUTION", kHeavy}, {1, 249, "SAFETY", kHeavy}, {1, 253, "READY", kLogo}, {1, 254, "CHANGE", kHeavy},
    {1, 255, "BATTERY", kHeavy}, {1, 256, "SMOKE_GRENADE", kSans}, {1, 263, "SMOKE_GRENADE", kSans},
    {1, 276, "SMOKE_GRENADE", kSans}, {1, 259, "TAC_MINE_DEFUSE", kSans}, {1, 270, "TAC_MINE_DEFUSE", kSans},
    {1, 284, "TAC_MINE_DEFUSE", kSans}, {1, 271, "BOSS", kHeavy}, {1, 272, "BOSS", kHeavy}, {1, 286, "BOSS", kHeavy},
    {1, 289, "A_AREA_OFF", kSans},
};

std::unordered_map<std::string, std::string> g_words;  // translations by name (read-only once loaded)

// A picture's look, measured from its pixels (picture pixels, top-down): its rows of text, each with its colours
// (pieces of a row in other colours: segs), outline, the room left for a number the game draws, and the alignment.
struct Seg {
    float x0, x1;
    float top[3], bot[3];  // fill colour at the letters' top and bottom (a gradient)
};
struct Row {
    float y0 = 0, y1 = 0, cap_top = 0, base = 0, x0 = 0, x1 = 0;  // (base: the baseline, below the last ink row)
    std::vector<Seg> segs;
    bool outline = false;
    bool ring = false;  // the dark ink all around the letters (an outline; with shadow: thicker that way)
    float outline_col[3] = {};
    float shadow[2] = {};
    bool lower = false;
    float outline_w = 0;  // the outline's thickness (picture pixels; 0: from the letters' size)  // lower case: cap_top is the ascenders' top
    bool glow = false;  // a soft halo (see-through ink around the letters)
    float glow_col[3] = {};  // the dark ink mostly to one side: a drop shadow that way (-1, 0, 1 each), not an outline
    std::vector<std::pair<float, float>> gaps;  // wide empty runs inside the row (a number goes there)
    bool underline = false;  // a red bar under the row, fading out to the right (the HUD's MISSION LEVEL)
    bool hollow = false;  // only the outline (no letters filled in)
    bool inner = false;  // a thin line of its own colour between the outline and the letters
    float inner_col[3] = {};
};
struct Look {
    int w = 0, h = 0;
    int align = 1;  // 0 left, 1 centre, 2 right
    std::vector<Row> rows;
};
struct Sprite {
    const char* key;
    Style style;
    float u0, v0, u1, v1;  // its place in the texture (texture coordinates)
    float tol_u, tol_v;    // (1.5 texels)
    Look look;
    bool printed = false;  // a phrase the game prints letter by letter (its font's glyphs hidden, not a sprite)
    // (a stamp: its frame without the words, drawn under ours; the words' tilt, radians)
    std::shared_ptr<gpu::dev::UiTexture> frame;
    float angle = 0;
};
std::unordered_map<uint64_t, std::vector<Sprite>> g_word_tex;  // by texture content hash (loader thread, then read-only)
std::atomic<bool> g_words_ready{false};

// What the game shows now (renderer -> window loop): the translated sprites drawn lately.
struct Active {
    const Sprite* s;
    Quad q;
    uint64_t ns;
    uint64_t frame;  // the game's frame it was drawn in
    std::string suffix;  // (printed phrases) what the game prints after it: CREDIT(S)'s count
};
std::atomic<uint64_t> g_frame{0};  // the renderer's frame count
std::vector<Active> g_active;  // (g_cur_m)

// Phrases the game prints letter by letter with its fonts (spr_font.xts: texture 5, 10 x 16 cells from ' ', 16 a row;
// texture 8, 32 x 22 cells): CREDIT(S) and its count, FREEPLAY, the tutorial's PRESS THE START BUTTON TO SKIP. Each glyph is a quad of its own: a frame's glyphs are read back into lines
// (end_frame), a line saying one of these is translated, and from the next frame its glyphs are left out.
struct PrintText { const char* english; const char* key; bool prefix; };  // (prefix: a number follows)
const PrintText kPrintTexts[] = {{"CREDIT(S)", "CREDITS", true}, {"FREEPLAY", "FREE_PLAY", false},
                                 {"PRESS THE START BUTTON TO SKIP", "PRESS_START_TO_SKIP", false}};
struct PrintFont {
    int tex, w, h, cw, ch;  // its texture in spr_font.xts and size, a cell's size
    const char* sample;     // letters its look is measured from
    Style style;
    uint64_t hash = 0;  // the texture's (0: none; loader thread, then read-only)
    Row row;            // its look
};
PrintFont g_print_fonts[] = {{5, 256, 128, 10, 16, "CREDIT", kPrint}, {8, 512, 256, 20, 22, "START", kHeavy}};
bool g_print_font = false;  // any of them found
struct Glyph { Quad q; char a, b; int font; };  // (a / b: the character as the texture's v counts from either edge)
std::vector<Glyph> g_glyphs;          // this frame's (g_cur_m)
std::list<Sprite> g_print_sprites;    // a look per phrase and width (g_cur_m; addresses kept)

// DXT1/3/5 blocks -> RGBA (storage order: rows bottom-up as shown).
void decode_dxt(const uint8_t* p, int w, int h, int kind, std::vector<uint8_t>& out) {
    out.assign(size_t(w) * size_t(h) * 4, 0);
    for (int by = 0; by < h; by += 4)
        for (int bx = 0; bx < w; bx += 4) {
            uint8_t alpha[16];
            std::fill(alpha, alpha + 16, uint8_t(255));
            if (kind == 5) {
                const int a0 = p[0], a1 = p[1];
                uint64_t bits = 0;
                for (int i = 0; i < 6; ++i) bits |= uint64_t(p[2 + i]) << (8 * i);
                int al[8] = {a0, a1};
                if (a0 > a1)
                    for (int i = 1; i < 7; ++i) al[1 + i] = (a0 * (7 - i) + a1 * i) / 7;
                else {
                    for (int i = 1; i < 5; ++i) al[1 + i] = (a0 * (5 - i) + a1 * i) / 5;
                    al[6] = 0, al[7] = 255;
                }
                for (int i = 0; i < 16; ++i) alpha[i] = uint8_t(al[(bits >> (3 * i)) & 7]);
                p += 8;
            } else if (kind == 3) {
                uint64_t bits = 0;
                for (int i = 0; i < 8; ++i) bits |= uint64_t(p[i]) << (8 * i);
                for (int i = 0; i < 16; ++i) alpha[i] = uint8_t(((bits >> (4 * i)) & 15) * 17);
                p += 8;
            }
            const int c0 = p[0] | p[1] << 8, c1 = p[2] | p[3] << 8;
            const uint32_t idx = uint32_t(p[4] | p[5] << 8 | p[6] << 16) | uint32_t(p[7]) << 24;
            p += 8;
            int cs[4][4];
            auto rgb = [](int c, int* o) { o[0] = ((c >> 11) & 31) * 255 / 31, o[1] = ((c >> 5) & 63) * 255 / 63, o[2] = (c & 31) * 255 / 31, o[3] = 255; };
            rgb(c0, cs[0]);
            rgb(c1, cs[1]);
            const bool four = c0 > c1 || kind != 1;
            for (int k = 0; k < 3; ++k) {
                cs[2][k] = four ? (2 * cs[0][k] + cs[1][k]) / 3 : (cs[0][k] + cs[1][k]) / 2;
                cs[3][k] = four ? (cs[0][k] + 2 * cs[1][k]) / 3 : 0;
            }
            cs[2][3] = 255, cs[3][3] = four ? 255 : 0;
            for (int i = 0; i < 16; ++i) {
                const int x = bx + i % 4, y = by + i / 4, k = int((idx >> (2 * i)) & 3);
                if (x >= w || y >= h) continue;
                uint8_t* o = &out[(size_t(y) * size_t(w) + size_t(x)) * 4];
                o[0] = uint8_t(cs[k][0]), o[1] = uint8_t(cs[k][1]), o[2] = uint8_t(cs[k][2]);
                o[3] = uint8_t(std::min<int>(cs[k][3], alpha[i]));
            }
        }
}

// A picture of words (RGBA, top-down, w x h) measured.
Look analyse(const uint8_t* px, int w, int h) {
    Look L;
    L.w = w, L.h = h;
    auto at = [&](int x, int y) { return px + (size_t(y) * size_t(w) + size_t(x)) * 4; };
    auto ink = [&](int x, int y) { return at(x, y)[3] > 100; };
    auto lum = [&](int x, int y) { const uint8_t* c = at(x, y); return 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2]; };
    // Rows of text: runs of rows with ink (a gap of 2 empty rows or more apart).
    std::vector<std::pair<int, int>> runs;
    for (int y = 0, s = -1, p = -1; y <= h; ++y) {
        bool any = false;
        for (int x = 0; y < h && x < w && !any; ++x) any = ink(x, y);
        if (any) {
            if (s >= 0 && y > p + 2) runs.push_back({s, p}), s = y;
            if (s < 0) s = y;
            p = y;
        }
        if (y == h && s >= 0) runs.push_back({s, p});
    }
    for (const auto& [y0, y1] : runs) {
        const int rh = y1 - y0 + 1;
        if (rh < 4) continue;  // (a speck)
        Row r;
        r.y0 = float(y0), r.y1 = float(y1 + 1);
        std::vector<float> ls;
        for (int y = y0; y <= y1; ++y)
            for (int x = 0; x < w; ++x)
                if (ink(x, y)) ls.push_back(lum(x, y));
        std::nth_element(ls.begin(), ls.begin() + ptrdiff_t(ls.size() / 2), ls.end());
        const float thr = std::max(80.0f, ls[ls.size() / 2] * 0.6f);
        // The letters' own colour: inside them (opaque, bright, with bright neighbours: not the edges blended with an
        // outline or halo).
        auto bright = [&](int x, int y) { return x >= 0 && y >= 0 && x < w && y < h && at(x, y)[3] > 200 && lum(x, y) >= thr; };
        int nsolid = 0;
        for (int y = y0; y <= y1; ++y)
            for (int x = 0; x < w; ++x) nsolid += bright(x, y) && bright(x - 1, y) && bright(x + 1, y) && bright(x, y - 1) && bright(x, y + 1);
        const bool strict = nsolid > 20;
        auto solid = [&](int x, int y) {
            if (!strict) return ink(x, y) && lum(x, y) >= thr;
            return bright(x, y) && bright(x - 1, y) && bright(x + 1, y) && bright(x, y - 1) && bright(x, y + 1);
        };
        // The letters' fill (bright ink) and outline (dark ink).
        std::vector<int> proj(size_t(rh), 0), cols(size_t(w), 0);
        double dark[3] = {}, ndark = 0, dark_w = 0, nall = 0, fpos[2] = {}, dpos[2] = {}, nfill = 0;
        for (int y = y0; y <= y1; ++y)
            for (int x = 0; x < w; ++x) {
                const bool dk = at(x, y)[3] > 40 && lum(x, y) < thr * 0.7f;  // (a shadow may be see-through)
                if (dk) dpos[0] += x, dpos[1] += y, ++ndark;
                // The outline's colour: all ink not the fill's (a saturated red is darker than the fill but not "dark"),
                // weighted by opacity (a halo's faint edge is darker than the ink itself).
                if (at(x, y)[3] > 40 && lum(x, y) < thr * 0.85f) {
                    const double wa = double(at(x, y)[3]) * double(at(x, y)[3]) / (255.0 * 255.0);
                    for (int k = 0; k < 3; ++k) dark[k] += at(x, y)[k] * wa;
                    dark_w += wa;
                }
                if (!ink(x, y)) continue;
                ++cols[size_t(x)], ++nall;
                if (lum(x, y) >= thr && at(x, y)[3] > 200) {  // (not a halo's see-through edge)
                    ++proj[size_t(y - y0)];
                    fpos[0] += x, fpos[1] += y, ++nfill;
                }
            }
        if (ndark > 0.06 * nall && nfill > 0) {
            r.outline = true;
            for (int k = 0; k < 3; ++k) r.outline_col[k] = float(dark[k] / std::max(dark_w, 1e-6));
            // Thickness: the dark ink over the letters' edge length.
            int edge = 0;
            for (int y = y0; y <= y1; ++y)
                for (int x = 0; x < w; ++x) {
                    auto f = [&](int xx, int yy) { return xx >= 0 && yy >= 0 && xx < w && yy < h && ink(xx, yy) && lum(xx, yy) >= thr; };
                    if (f(x, y) && (!f(x - 1, y) || !f(x + 1, y) || !f(x, y - 1) || !f(x, y + 1))) ++edge;
                }
            if (edge > 0) r.outline_w = float(ndark / edge);
            // Per side: of the letters' edge pixels facing that way, how many have dark ink next to them (1-2 pixels
            // out). Dark on every side = an outline; one side much darker = (also) a drop shadow that way.
            static const int kD[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {1, 1}, {-1, -1}, {-1, 1}, {1, -1}};
            auto fill = [&](int xx, int yy) { return xx >= 0 && yy >= 0 && xx < w && yy < h && at(xx, yy)[3] > 200 && lum(xx, yy) >= thr; };
            auto dk = [&](int xx, int yy) { return xx >= 0 && yy >= 0 && xx < w && yy < h && at(xx, yy)[3] > 40 && lum(xx, yy) < thr * 0.7f; };
            float cover[8] = {};
            for (int d = 0; d < 8; ++d) {
                int ne = 0, nd = 0;
                for (int y = y0; y <= y1; ++y)
                    for (int x = 0; x < w; ++x) {
                        if (!fill(x, y) || fill(x + kD[d][0], y + kD[d][1])) continue;
                        ++ne;
                        nd += dk(x + kD[d][0], y + kD[d][1]) || dk(x + 2 * kD[d][0], y + 2 * kD[d][1]);
                    }
                cover[d] = ne ? float(nd) / float(ne) : 0.0f;
            }
            r.ring = std::min({cover[0], cover[1], cover[2], cover[3]}) >= 0.35f;
            int best = 0;
            for (int d = 1; d < 8; ++d)
                if (cover[d] - cover[d ^ 1] > cover[best] - cover[best ^ 1]) best = d;
            if (cover[best] - cover[best ^ 1] > 0.2f || !r.ring) r.shadow[0] = float(kD[best][0]), r.shadow[1] = float(kD[best][1]);
            (void)dpos, (void)fpos;
        }
        // A halo: see-through ink (above and below the row too), lit.
        {
            double g[3] = {}, ng = 0;
            for (int y = std::max(0, y0 - 3); y <= std::min(h - 1, y1 + 3); ++y)
                for (int x = 0; x < w; ++x) {
                    const uint8_t* c = at(x, y);
                    if (c[3] > 20 && c[3] <= 150) {
                        for (int k = 0; k < 3; ++k) g[k] += c[k];
                        ++ng;
                    }
                }
            if (ng > 0.3 * nall && (g[0] + g[1] + g[2]) / ng > 120) {
                r.glow = true;
                for (int k = 0; k < 3; ++k) r.glow_col[k] = float(g[k] / ng);
            }
        }
        // Capital height: the rows dense with fill (leaves descenders and the outline's rim out).
        const int pmax = *std::max_element(proj.begin(), proj.end());
        int ct = 0, cb = rh - 1;
        while (ct < rh - 1 && proj[size_t(ct)] < 0.12 * pmax) ++ct;  // (capitals and tall letters: few, in lower case)
        while (cb > ct && proj[size_t(cb)] < 0.35 * pmax) --cb;
        // Lower case: the tall letters' rows thin against the small letters' -- then that height is the ascenders'.
        {
            int ct2 = ct;
            while (ct2 < cb && proj[size_t(ct2)] < 0.35 * pmax) ++ct2;
            r.lower = float(cb - ct2) < 0.8f * float(cb - ct);
        }
        r.cap_top = float(y0 + ct), r.base = float(y0 + cb + 1);
        int x0 = 0, x1 = w - 1;
        while (x0 < w - 1 && !cols[size_t(x0)]) ++x0;
        while (x1 > x0 && !cols[size_t(x1)]) --x1;
        r.x0 = float(x0), r.x1 = float(x1 + 1);
        // Words (columns with ink, a gap of a third of the row apart) and their colours; neighbours alike joined.
        const float cap = r.base - r.cap_top;
        for (int x = x0; x <= x1;) {
            int e = x;
            for (int gap = 0; e <= x1; ++e) {
                gap = cols[size_t(e)] ? 0 : gap + 1;
                if (gap >= std::max(2, rh / 3)) { e -= gap - 1; break; }
            }
            e = std::min(e, x1 + 1);
            double t[3] = {}, b[3] = {}, a[3] = {}, nt = 0, nb = 0, na = 0;
            for (int y = y0; y <= y1; ++y)
                for (int xx = x; xx < e; ++xx) {
                    if (!solid(xx, y)) continue;
                    const uint8_t* c = at(xx, y);
                    for (int k = 0; k < 3; ++k) a[k] += c[k];
                    ++na;
                    if (y < r.cap_top + cap / 3) { for (int k = 0; k < 3; ++k) t[k] += c[k]; ++nt; }
                    if (y >= r.base - cap / 3) { for (int k = 0; k < 3; ++k) b[k] += c[k]; ++nb; }
                }
            if (na > 0) {
                Seg s{float(x), float(e), {}, {}};
                for (int k = 0; k < 3; ++k) {
                    s.top[k] = float(nt > 0 ? t[k] / nt : a[k] / na);
                    s.bot[k] = float(nb > 0 ? b[k] / nb : a[k] / na);
                }
                auto dist = [](const Seg& p, const Seg& q) {
                    float d = 0;
                    for (int k = 0; k < 3; ++k) d += std::fabs(p.top[k] + p.bot[k] - q.top[k] - q.bot[k]) * 0.5f;
                    return d;
                };
                if (!r.segs.empty() && dist(r.segs.back(), s) < 60.0f) r.segs.back().x1 = s.x1;
                else r.segs.push_back(s);
            }
            x = e;
            while (x <= x1 && !cols[size_t(x)]) ++x;
        }
        // Room for a number: an empty run as wide as the row is tall, inside it.
        for (int x = x0; x <= x1;) {
            if (cols[size_t(x)]) { ++x; continue; }
            int e = x;
            while (e <= x1 && !cols[size_t(e)]) ++e;
            if (e - x >= 0.9f * float(rh)) r.gaps.push_back({float(x), float(e)});
            x = e;
        }
        if (r.segs.empty()) continue;
        if (r.glow) {  // (see-through edges the letters' own colour: smoothing, not a halo)
            float d = 0;
            for (int k = 0; k < 3; ++k) d += std::fabs(r.glow_col[k] - (r.segs[0].top[k] + r.segs[0].bot[k]) / 2);
            if (d < 90.0f) r.glow = false;
        }
        L.rows.push_back(std::move(r));
    }
    if (!L.rows.empty()) {
        float lm = 1e9f, rm = 1e9f;
        for (const Row& r : L.rows) lm = std::min(lm, r.x0), rm = std::min(rm, float(w) - r.x1);
        L.align = std::fabs(lm - rm) <= std::max(3.0f, 0.04f * float(w)) ? 1 : lm < rm ? 0 : 2;
        if (L.rows.size() > 1) {  // (rows of different widths: the edge or middle they share)
            float s[3] = {};
            for (const Row& r : L.rows) {
                const Row& f = L.rows[0];
                s[0] = std::max(s[0], std::fabs(r.x0 - f.x0)), s[2] = std::max(s[2], std::fabs(r.x1 - f.x1));
                s[1] = std::max(s[1], std::fabs((r.x0 + r.x1) - (f.x0 + f.x1)) / 2);
            }
            const float tol = std::max(3.0f, 0.03f * float(w));
            const int best = s[0] <= s[1] && s[0] <= s[2] ? 0 : s[2] <= s[1] ? 2 : 1;
            if (s[best] <= tol && std::max({s[0], s[1], s[2]}) > tol) L.align = best;
        }
    }
    return L;
}

// Lines that touch (outlines, shadows, glow between them): cut apart where the letters' bright ink thins out, so they
// measure as rows (analyse() parts rows at 2 empty lines or more).
void cut_lines(std::vector<uint8_t>& pic, int w, int h, int from = 0, int to = -1) {
    if (to < 0) to = h - 1;
    std::vector<int> bright(size_t(h), 0);
    int ytop = h, ybot = -1;
    for (int y = from; y <= to; ++y)
        for (int x = 0; x < w; ++x) {
            const uint8_t* c = &pic[(size_t(y) * size_t(w) + size_t(x)) * 4];
            if (c[3] > 100 && std::max({c[0], c[1], c[2]}) > 120) ++bright[size_t(y)], ytop = std::min(ytop, y), ybot = std::max(ybot, y);
        }
    if (ybot - ytop < 20) return;
    int peak = 0;
    for (int y = ytop; y <= ybot; ++y) peak = std::max(peak, bright[size_t(y)]);
    int cut = -1;
    for (int y = ytop + (ybot - ytop) * 3 / 10; y <= ytop + (ybot - ytop) * 7 / 10; ++y)
        if (bright[size_t(y)] * 4 < peak && (cut < 0 || bright[size_t(y)] < bright[size_t(cut)])) cut = y;
    if (cut < 0) return;
    // (a line each side: dense rows there too -- not the tops of tall letters, or descenders, cut off one line)
    int above = 0, below = 0;
    for (int y = ytop; y < cut - 1; ++y) above = std::max(above, bright[size_t(y)]);
    for (int y = cut + 2; y <= ybot; ++y) below = std::max(below, bright[size_t(y)]);
    if (above * 2 < peak || below * 2 < peak) return;
    for (int y = std::max(0, cut - 1); y <= std::min(h - 1, cut + 1); ++y)  // (analyse() parts rows at 2 empty lines or more)
        for (int x = 0; x < w; ++x) pic[(size_t(y) * size_t(w) + size_t(x)) * 4 + 3] = 0;
    cut_lines(pic, w, h, ytop, cut - 2), cut_lines(pic, w, h, cut + 2, ybot);  // (more lines either side)
}

// A stamp (words inside a tilted frame, see-through between): `pic` becomes its words turned upright (to measure), `frame`
// the frame alone (a texture of its own), `angle` the tilt. The frame: the widest piece of solid ink; inside it: what
// can't be reached from the picture's edge without crossing the frame.
void split_stamp(std::vector<uint8_t>& pic, int w, int h, std::shared_ptr<gpu::dev::UiTexture>& frame, float& angle) {
    const size_t n = size_t(w) * size_t(h);
    std::vector<int> comp(n, -1);
    std::vector<size_t> size_of, stack;
    std::vector<std::array<int, 4>> box;  // each piece's x0, y0, x1, y1
    auto around = [&](size_t c, auto&& f) {
        const int x = int(c % size_t(w)), y = int(c / size_t(w));
        if (x > 0) f(c - 1);
        if (x + 1 < w) f(c + 1);
        if (y > 0) f(c - size_t(w));
        if (y + 1 < h) f(c + size_t(w));
    };
    for (size_t i = 0; i < n; ++i) {
        if (comp[i] >= 0 || pic[i * 4 + 3] <= 100) continue;
        const int id = int(size_of.size());
        size_of.push_back(0);
        box.push_back({w, h, -1, -1});
        stack.push_back(i), comp[i] = id;
        while (!stack.empty()) {
            const size_t c = stack.back();
            stack.pop_back();
            ++size_of[size_t(id)];
            std::array<int, 4>& bx = box[size_t(id)];
            const int cx = int(c % size_t(w)), cy = int(c / size_t(w));
            bx[0] = std::min(bx[0], cx), bx[1] = std::min(bx[1], cy), bx[2] = std::max(bx[2], cx), bx[3] = std::max(bx[3], cy);
            around(c, [&](size_t m) {
                if (comp[m] < 0 && pic[m * 4 + 3] > 100) comp[m] = id, stack.push_back(m);
            });
        }
    }
    if (size_of.empty()) return;
    // (the frame: the piece spanning the most -- the words, joined by their outlines, can hold more ink than a thin frame)
    int fr = 0;
    for (size_t k = 1; k < box.size(); ++k) {
        auto area = [&](size_t q) { return long(box[q][2] - box[q][0]) * long(box[q][3] - box[q][1]); };
        if (area(k) > area(size_t(fr))) fr = int(k);
    }
    std::vector<uint8_t> out(n, 0);  // 1: outside the frame
    for (int x = 0; x < w; ++x) stack.push_back(size_t(x)), stack.push_back(size_t(h - 1) * size_t(w) + size_t(x));
    for (int y = 0; y < h; ++y) stack.push_back(size_t(y) * size_t(w)), stack.push_back(size_t(y) * size_t(w) + size_t(w - 1));
    while (!stack.empty()) {
        const size_t c = stack.back();
        stack.pop_back();
        if (out[c] || comp[c] == fr) continue;
        out[c] = 1;
        around(c, [&](size_t m) { if (!out[m] && comp[m] != fr) stack.push_back(m); });
    }
    auto inner = [&](size_t i) { return !out[i] && comp[i] != fr; };
    // The inside's tilt: its long axis (principal axis of its pixels).
    double sx = 0, sy = 0, cnt = 0;
    for (size_t i = 0; i < n; ++i)
        if (inner(i)) sx += double(i % size_t(w)), sy += double(i / size_t(w)), ++cnt;
    if (cnt < 50) return;
    const double mx = sx / cnt, my = sy / cnt;
    double xx = 0, yy = 0, xy = 0;
    for (size_t i = 0; i < n; ++i)
        if (inner(i)) {
            const double dx = double(i % size_t(w)) - mx, dy = double(i / size_t(w)) - my;
            xx += dx * dx, yy += dy * dy, xy += dx * dy;
        }
    angle = float(0.5 * std::atan2(2 * xy, xx - yy));
    auto tex = std::make_shared<gpu::dev::UiTexture>();
    static int next_id = 1 << 21;
    tex->id = next_id++, tex->w = w, tex->h = h, tex->version = (1ull << 41) + uint64_t(tex->id);
    tex->px.resize(n);
    std::vector<uint8_t> words(n * 4, 0);
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* c = &pic[i * 4];
        tex->px[i] = inner(i) ? 0u : uint32_t(c[0]) | uint32_t(c[1]) << 8 | uint32_t(c[2]) << 16 | uint32_t(c[3]) << 24;
        if (inner(i)) std::memcpy(&words[i * 4], c, 4);
    }
    frame = std::move(tex);
    // The words turned upright (about the picture's middle, as ours are turned back), to measure their look.
    const float ca = std::cos(angle), sa = std::sin(angle), cx = float(w) / 2, cy = float(h) / 2;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const float dx = float(x) - cx, dy = float(y) - cy;
            const int ux = int(std::lround(cx + dx * ca - dy * sa)), uy = int(std::lround(cy + dx * sa + dy * ca));
            uint8_t* o = &pic[(size_t(y) * size_t(w) + size_t(x)) * 4];
            if (ux < 0 || uy < 0 || ux >= w || uy >= h) std::memset(o, 0, 4);
            else std::memcpy(o, &words[(size_t(uy) * size_t(w) + size_t(ux)) * 4], 4);
        }
}

// The translated sprites' pictures in the game's sprite files: each file holds textures (an XPR) and sprite records
// {texture, 0, u0, v0, u1, v1, x0, y0, x1, y1 (u16)}; the textures hashed as the renderer will see them.
void index_words() {
    int found = 0;
    for (size_t f = 0; f < std::size(kSpriteFiles); ++f) {
        std::ifstream in(game_dir() / "media" / kSpriteFiles[f], std::ios::binary);
        const std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        auto le32 = [&](size_t o) { return o + 4 <= d.size() ? uint32_t(d[o] | d[o + 1] << 8 | d[o + 2] << 16 | uint32_t(d[o + 3]) << 24) : 0u; };
        auto f32 = [&](size_t o) { const uint32_t v = le32(o); float x; std::memcpy(&x, &v, 4); return x; };
        auto le16 = [&](size_t o) { return o + 2 <= d.size() ? int(d[o] | d[o + 1] << 8) : 0; };
        const uint32_t xo = le32(4), ntex = le32(8), nspr = le32(0x10), rec = le32(0x14), hdr = le32(size_t(xo) + 8);
        if (d.size() < 0x20 || ntex > 1024 || nspr > 4096 || le32(xo) != 0x30525058u) continue;  // ("XPR0")
        struct Tex { int w = 0, h = 0, kind = 0; size_t px = 0, bytes = 0; uint64_t hash = 0; std::vector<uint8_t> rgba; };
        std::vector<Tex> texs(ntex);
        for (uint32_t i = 0; i < ntex; ++i) {
            const size_t o = size_t(xo) + 12 + size_t(i) * 20;
            const uint32_t data = le32(o + 4), fmt = le32(o + 12), cf = (fmt >> 8) & 0xFF;
            Tex& t = texs[i];
            t.w = 1 << ((fmt >> 20) & 15), t.h = 1 << ((fmt >> 24) & 15);
            t.kind = cf == 0x0C ? 1 : cf == 0x0E ? 3 : cf == 0x0F ? 5 : 0;
            t.px = size_t(xo) + hdr + data;
            t.bytes = size_t(t.w) * size_t(t.h) / (t.kind == 1 ? 2 : 1);
            if (!t.kind || t.px + t.bytes > d.size()) t.kind = 0;
            else t.hash = hash_bytes(d.data() + t.px, t.bytes);
        }
        for (const Entry& e : kEntries) {
            if (e.file != f || e.sprite >= nspr || !g_words.count(e.key)) continue;
            const size_t r = rec + size_t(e.sprite) * 0x20;
            const uint32_t ti = le32(r);
            if (ti >= ntex || !texs[ti].kind) continue;
            Tex& t = texs[ti];
            if (t.rgba.empty()) decode_dxt(d.data() + t.px, t.w, t.h, t.kind, t.rgba);
            const int x0 = std::min(le16(r + 24), t.w), y0 = std::min(le16(r + 26), t.h);
            const int x1 = std::clamp(le16(r + 28), x0, t.w), y1 = std::clamp(le16(r + 30), y0, t.h);
            if (x1 - x0 < 4 || y1 - y0 < 4) continue;
            // (the sprite's box counts rows as shown: the texture's are bottom-up)
            std::vector<uint8_t> pic(size_t(x1 - x0) * size_t(y1 - y0) * 4);
            for (int y = y0; y < y1; ++y)
                std::memcpy(&pic[size_t(y - y0) * size_t(x1 - x0) * 4], &t.rgba[(size_t(t.h - 1 - y) * size_t(t.w) + size_t(x0)) * 4],
                            size_t(x1 - x0) * 4);
            std::shared_ptr<gpu::dev::UiTexture> frame_tex;
            float angle = 0;
            if (e.style == kStamp) split_stamp(pic, x1 - x0, y1 - y0, frame_tex, angle);
            cut_lines(pic, x1 - x0, y1 - y0);
            if (e.style == kStamp) {
                // GSQUAD_TRACE_STAMP=dir (testing): the stamp's words turned upright and its frame, as pictures (PAM)
                if (const char* td = std::getenv("GSQUAD_TRACE_STAMP"); td && *td && frame_tex) {
                    auto save = [&](const std::string& name, const uint8_t* px) {
                        std::ofstream o(std::string(td) + "/" + e.key + name + ".pam", std::ios::binary);
                        o << "P7\nWIDTH " << (x1 - x0) << "\nHEIGHT " << (y1 - y0) << "\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n";
                        o.write(reinterpret_cast<const char*>(px), std::streamsize(size_t(x1 - x0) * size_t(y1 - y0) * 4));
                    };
                    save("_words", pic.data());
                    save("_frame", reinterpret_cast<const uint8_t*>(frame_tex->px.data()));
                    std::fprintf(stderr, "[subtitles] stamp %s angle %.1f deg\n", e.key, double(angle) * 57.29578);
                }
            }
            Sprite s{e.key, e.style, f32(r + 8), f32(r + 12), f32(r + 16), f32(r + 20), 1.5f / float(t.w), 1.5f / float(t.h),
                     analyse(pic.data(), x1 - x0, y1 - y0)};
            s.frame = std::move(frame_tex), s.angle = angle;
            if (e.align >= 0) s.look.align = e.align;
            // A lower-case row as tall in ink as the row above (descenders and all) is that row's size: its own ascenders
            // can be short ("entry": only the t), which measures it too small.
            for (size_t k = 1; k < s.look.rows.size(); ++k) {
                Row& r = s.look.rows[k];
                const Row& p = s.look.rows[k - 1];
                const float ch = r.base - r.cap_top, pch = p.base - p.cap_top;
                if (r.lower && ch < pch * 0.9f && (r.y1 - r.y0) >= (p.y1 - p.y0) * 0.85f) r.cap_top = r.base - pch;
            }
            if (e.style == kStamp)  // (its lines are one size and look; the lower ones, shaded darker, measure worse)
                for (size_t k = 1; k < s.look.rows.size(); ++k) {
                    const Row& r0 = s.look.rows[0];
                    Row& r = s.look.rows[k];
                    r.cap_top = r.y0 + (r0.cap_top - r0.y0), r.base = r.cap_top + (r0.base - r0.cap_top);
                    r.outline = r0.outline, r.ring = r0.ring, r.outline_w = r0.outline_w, r.lower = r0.lower;
                    std::memcpy(r.outline_col, r0.outline_col, sizeof r.outline_col), std::memcpy(r.shadow, r0.shadow, sizeof r.shadow);
                }
            if (e.style == kStamp && s.look.rows.size() > 1)  // (lines packed tight: a little smaller, for accents between them)
                for (Row& r : s.look.rows) {
                    const float mid = (r.cap_top + r.base) / 2, half = (r.base - r.cap_top) / 2 * 0.8f;
                    r.cap_top = mid - half, r.base = mid + half;
                }
            if (e.style == kNeon)  // (light rim, a thin dark line inside it, the fill bright green down to near black: set, as
                for (Row& r : s.look.rows) {  //  measuring takes the light rim for the letters)
                    Seg sg{r.x0, r.x1, {40, 250, 130}, {0, 90, 30}};
                    r.segs.assign(1, sg);
                    r.outline = r.ring = true;
                    const float rim[3] = {150, 208, 150}, line[3] = {6, 42, 20};
                    std::copy(rim, rim + 3, r.outline_col), std::copy(rim, rim + 3, r.glow_col), std::copy(line, line + 3, r.inner_col);
                    r.shadow[0] = r.shadow[1] = 0;
                    r.glow = r.inner = true;
                    r.outline_w = (r.base - r.cap_top) * 0.075f;
                    r.gaps.clear();
                }
            if (e.style == kReload || e.style == kHollow)  // (white to gold, a dark red edge and shadow; or a white outline only)
                for (Row& r : s.look.rows) {
                    Seg sg{r.x0, r.x1, {255, 250, 238}, {220, 162, 22}};
                    r.segs.assign(1, sg);
                    r.outline = r.ring = true, r.glow = r.inner = false;
                    const float red[3] = {104, 10, 8}, white[3] = {255, 255, 255};
                    std::copy(e.style == kHollow ? white : red, (e.style == kHollow ? white : red) + 3, r.outline_col);
                    r.shadow[0] = 0, r.shadow[1] = e.style == kHollow ? 0.0f : 1.0f;
                    r.outline_w = (r.base - r.cap_top) * (e.style == kHollow ? 0.05f : 0.08f);
                    r.hollow = e.style == kHollow;
                    r.gaps.clear();
                }
            if (e.style == kGold)  // (gold to orange, a dark outline, a soft light glow outside it: set)
                for (Row& r : s.look.rows) {
                    Seg sg{r.x0, r.x1, {255, 204, 44}, {232, 148, 12}};
                    r.segs.assign(1, sg);
                    r.outline = r.ring = r.glow = true, r.inner = false;
                    const float dark[3] = {28, 30, 22}, light[3] = {255, 246, 214};
                    std::copy(dark, dark + 3, r.outline_col), std::copy(light, light + 3, r.glow_col);
                    r.shadow[0] = r.shadow[1] = 0;
                    r.outline_w = (r.base - r.cap_top) * 0.1f;
                    r.gaps.clear();
                }
            if (e.style == kHud)  // (cream letters, a dark shadow down-right, the red bar under them: set, as measuring
                for (Row& r : s.look.rows) {  //  takes the bar for an outline)
                    Seg sg{r.x0, r.x1, {238, 228, 190}, {214, 210, 172}};
                    r.segs.assign(1, sg);
                    r.outline = true, r.ring = false, r.glow = false, r.inner = false;
                    const float dark[3] = {17, 19, 30};
                    std::copy(dark, dark + 3, r.outline_col);
                    r.shadow[0] = r.shadow[1] = 1;
                    r.outline_w = (r.base - r.cap_top) * 0.12f;
                    r.underline = true;
                    r.gaps.clear();
                }
            if (s.look.rows.empty()) continue;
            if (static const bool tl = std::getenv("GSQUAD_TRACE_WORDS_LAYOUT") != nullptr; tl)
                for (const Row& rw : s.look.rows)
                    std::fprintf(stderr, "[subtitles] look %s (%s #%u): %dx%d align %d row y %.0f-%.0f cap %.0f-%.0f%s fill %.0f,%.0f,%.0f/%.0f,%.0f,%.0f "
                                 "segs %zu outline %d ring %d %.0f,%.0f,%.0f w %.2f shadow %.0f,%.0f glow %d gaps %zu\n",
                                 e.key, kSpriteFiles[f], unsigned(e.sprite), s.look.w, s.look.h, s.look.align, rw.y0, rw.y1, rw.cap_top, rw.base,
                                 rw.lower ? " lower" : "", rw.segs[0].top[0], rw.segs[0].top[1], rw.segs[0].top[2], rw.segs[0].bot[0],
                                 rw.segs[0].bot[1], rw.segs[0].bot[2], rw.segs.size(), rw.outline, int(rw.ring), rw.outline_col[0], rw.outline_col[1],
                                 rw.outline_col[2], rw.outline_w, rw.shadow[0], rw.shadow[1], rw.glow, rw.gaps.size());
            g_word_tex[t.hash].push_back(std::move(s));
            ++found;
        }
    }
    // The printing fonts (A8R8G8B8, swizzled): their hashes, and their looks from a few of their letters.
    bool printed = false;
    for (const PrintText& t : kPrintTexts) printed = printed || g_words.count(t.key);
    if (printed) {
        std::ifstream in(game_dir() / "media" / "spr_font.xts", std::ios::binary);
        const std::vector<uint8_t> d((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        auto le32 = [&](size_t o) { return o + 4 <= d.size() ? uint32_t(d[o] | d[o + 1] << 8 | d[o + 2] << 16 | uint32_t(d[o + 3]) << 24) : 0u; };
        const uint32_t xo = le32(4), ntex = le32(8), hdr = le32(size_t(xo) + 8);
        for (PrintFont& pf : g_print_fonts) {
            if (d.size() <= 0x20 || le32(xo) != 0x30525058u || ntex <= uint32_t(pf.tex)) break;
            const size_t o = size_t(xo) + 12 + size_t(pf.tex) * 20;
            const uint32_t fmt = le32(o + 12);
            const int w = 1 << ((fmt >> 20) & 15), h = 1 << ((fmt >> 24) & 15);
            const size_t px = size_t(xo) + hdr + le32(o + 4), n = size_t(w) * size_t(h) * 4;
            if (((fmt >> 8) & 0xFF) != 0x06 || w != pf.w || h != pf.h || px + n > d.size()) continue;
            // (swizzled: x and y bits interleaved, x first; BGRA; rows bottom-up as shown)
            auto texel = [&](int x, int y) {
                size_t sw = 0;
                for (int b = 0, bit = 0; (1 << b) < w || (1 << b) < h; ++b) {
                    if ((1 << b) < w) sw |= size_t((x >> b) & 1) << bit++;
                    if ((1 << b) < h) sw |= size_t((y >> b) & 1) << bit++;
                }
                return &d[px + sw * 4];
            };
            const char* word = pf.sample;
            const int cw = pf.cw, ch = pf.ch, n_ch = int(std::strlen(word));
            std::vector<uint8_t> pic(size_t(cw * n_ch) * size_t(ch) * 4);
            for (int k = 0; k < n_ch; ++k) {
                const int c = word[k] - 0x20, cx = (c & 15) * cw, cy = (c >> 4) * ch;  // (cell rows as shown)
                for (int y = 0; y < ch; ++y)
                    for (int x = 0; x < cw; ++x) {
                        const uint8_t* t = texel(cx + x, h - 1 - (cy + y));
                        uint8_t* q = &pic[(size_t(y) * size_t(cw * n_ch) + size_t(k * cw + x)) * 4];
                        q[0] = t[2], q[1] = t[1], q[2] = t[0], q[3] = t[3];
                    }
            }
            const Look L = analyse(pic.data(), cw * n_ch, ch);
            if (L.rows.empty()) continue;
            pf.row = L.rows[0];
            pf.row.gaps.clear();
            pf.hash = hash_bytes(d.data() + px, n);
            g_print_font = true;
            if (static const bool tl = std::getenv("GSQUAD_TRACE_WORDS_LAYOUT") != nullptr; tl)
                std::fprintf(stderr, "[subtitles] print font %016llx: cap %.0f-%.0f fill %.0f outline %d %.0f w %.2f shadow %.0f,%.0f\n",
                             (unsigned long long)pf.hash, pf.row.cap_top, pf.row.base, pf.row.segs[0].top[0], pf.row.outline,
                             pf.row.outline_col[0], pf.row.outline_w, pf.row.shadow[0], pf.row.shadow[1]);
        }
    }
    std::fprintf(stderr, "[subtitles] %d pictures of words translated (%zu texts)\n", found, g_words.size());
    if (found || g_print_font) g_words_ready = true;
}

}  // namespace

// ---- Translation packs: downloaded from the translations repository's subtitles/<code>.txt (GSQUAD_TRANSLATIONS_URL:
// another https folder, testing) into <data folder>/translations/, checked (a translation file: enough "ID = text"
// lines) first.
namespace {
constexpr const char* kPackUrl = "https://raw.githubusercontent.com/KG2G/ghostsquad-recomp-translations/main/subtitles/";
std::atomic<int> g_pack_state{0};
std::mutex g_check_m;
std::map<std::string, int> g_check;  // per language: pack_check_state()
fs::path pack_path(const std::string& code) {  // (the folder's name is UTF-8: on Windows not the ANSI page)
    const std::string loc = install::location();
    return fs::path(std::u8string(loc.begin(), loc.end())) / "translations" / (code + ".txt");
}
fs::path suffixed(fs::path p, const char* ext) { return p += ext; }  // (no narrow round trip)
// A finished download in place of the old file (Windows: a rename onto an existing file can fail, so that goes first).
bool replace_file(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::rename(from, to, ec);
    if (!ec) return true;
    fs::remove(to, ec);
    fs::rename(from, to, ec);
    return !ec;
}
// The repository's version of a pack into `to` (true: a translation file, not an error page).
bool fetch_pack(const std::string& code, const fs::path& to) {
    const char* base = std::getenv("GSQUAD_TRANSLATIONS_URL");
    const std::string url = std::string(base && *base ? base : kPackUrl) + code + ".txt";
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    if (!updater::download(url, to)) return false;
    std::ifstream f(to, std::ios::binary);
    std::string line;
    int texts = 0;
    while (std::getline(f, line)) {
        const size_t eq = line.find(" = ");
        if (eq != std::string::npos && !line.empty() && line[0] != '#' && line.size() > eq + 3) ++texts;
    }
    return texts >= 5;
}
std::string file_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
}  // namespace

bool pack_exists(const std::string& code) {
    for (const char* c : {"de", "fr", "es", "it", "ko", "ru", "zh"})
        if (code == c) return true;
    return false;
}
bool pack_installed(const std::string& code) {
    std::error_code ec;
    return pack_exists(code) && fs::is_regular_file(pack_path(code), ec);
}
int pack_state() { return g_pack_state.load(); }
void remove_pack(const std::string& code) {
    std::error_code ec;
    if (pack_exists(code)) {
        fs::remove(pack_path(code), ec);
        fs::remove(suffixed(pack_path(code), ".new"), ec);
    }
    g_pack_state = 0;
    std::lock_guard lk(g_check_m);
    g_check.erase(code);
}

void start_pack_check(const std::string& code) {
    if (!pack_installed(code)) return;
    {
        std::lock_guard lk(g_check_m);
        if (g_check[code] != 0) return;  // (once per launcher run)
        g_check[code] = 1;
    }
    std::thread([code] {
        const fs::path to = pack_path(code), fresh = suffixed(to, ".new");
        int st = 4;
        if (fetch_pack(code, fresh)) st = file_text(fresh) == file_text(to) ? 2 : 3;
        std::error_code ec;
        if (st != 3) fs::remove(fresh, ec);
        std::fprintf(stderr, "[subtitles] translation pack %s: %s\n", code.c_str(),
                     st == 2 ? "up to date" : st == 3 ? "update available" : "update check failed");
        std::lock_guard lk(g_check_m);
        g_check[code] = st;
    }).detach();
}
int pack_check_state(const std::string& code) {
    std::lock_guard lk(g_check_m);
    const auto it = g_check.find(code);
    return it == g_check.end() ? 0 : it->second;
}
void apply_pack_update(const std::string& code) {
    const fs::path to = pack_path(code), fresh = suffixed(to, ".new");
    if (!replace_file(fresh, to)) return start_pack_download(code);
    std::lock_guard lk(g_check_m);
    g_check[code] = 2;
}
void start_pack_download(const std::string& code) {
    if (!pack_exists(code) || g_pack_state == 1) return;
    g_pack_state = 1;
    std::thread([code] {
        const fs::path to = pack_path(code), part = suffixed(to, ".part");
        std::error_code ec;
        bool ok = fetch_pack(code, part);
        if (ok) ok = replace_file(part, to);
        if (ok) {
            std::lock_guard lk(g_check_m);
            g_check[code] = 2;  // (just downloaded: the newest)
        }
        if (!ok) fs::remove(part, ec);
        std::fprintf(stderr, "[subtitles] translation pack %s: %s\n", code.c_str(), ok ? "installed" : "download failed");
        g_pack_state = ok ? 2 : 3;
    }).detach();
}

std::string game_text_code() {
    if (const char* env = std::getenv("GSQUAD_GAME_TEXT"); env && *env && std::strcmp(env, "auto")) return env;
    i18n::set_language(settings::get("language"));  // (before the menus have run: from the setting)
    const std::string l = i18n::language();
    static const char* const kMap[][2] = {{"german", "de"}, {"french", "fr"}, {"spanish", "es"}, {"italian", "it"}, {"japanese", "ja"},
                                                 {"korean", "ko"}, {"russian", "ru"}, {"chinese", "zh"}};
    for (const auto& m : kMap)
        if (l == m[0]) return m[1];
    return "en";
}

void load() {
    g_lang = game_text_code();
    if (g_lang == "off" || g_lang == "en" || g_lang == "ja") return;
    const std::string path = "translations/" + g_lang + ".txt";  // (the data folder is the current directory)
    std::ifstream f(path, std::ios::binary);
    if (!f) return;
    std::string line;
    int n = 0, bad = 0;
    while (std::getline(f, line)) {
        if (n == 0 && line.size() >= 3 && !std::memcmp(line.data(), "\xEF\xBB\xBF", 3)) line.erase(0, 3);  // (UTF-8 mark)
        ++n;
        if (const size_t c = line.find("    #"); c != std::string::npos) line.erase(c);  // (a note after the text)
        const std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;
        const size_t eq = t.find('=');
        uint32_t id = 0;
        const std::string key = eq == std::string::npos ? std::string() : trim(t.substr(0, eq));
        const bool line_id = parse_id(key, id), word = !line_id && word_key(key);
        if (!line_id && !word) { ++bad; continue; }
        std::string text = trim(t.substr(eq + 1)), out;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == 'n') out += '\n', ++i;
            else if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == 't') out += '\t', ++i;
            else out += text[i];
        }
        if (out.empty()) continue;
        if (line_id) g_lines[id] = with_breaks(out);
        else g_words[key] = out;
    }
    std::fprintf(stderr, "[subtitles] %s: %zu translated lines, %zu words%s\n", path.c_str(), g_lines.size(), g_words.size(),
                 bad ? (" (" + std::to_string(bad) + " lines not understood)").c_str() : "");
    if (!g_lines.empty() || !g_words.empty())
        std::thread([] {
            if (!g_lines.empty()) index_pictures();
            if (!g_words.empty()) index_words();
        }).detach();
}

bool enabled() { return g_ready.load(std::memory_order_acquire) || g_words_ready.load(std::memory_order_acquire); }

void end_frame() {
    if (g_print_font && g_words_ready.load(std::memory_order_acquire)) {
        std::lock_guard lk(g_cur_m);
        if (!g_glyphs.empty()) {
            // The frame's printed lines: glyphs in a row, each a little further on (a space: a wider step).
            const uint64_t f = g_frame.load(std::memory_order_relaxed), now = SDL_GetTicksNS();
            for (size_t i = 0; i < g_glyphs.size();) {
                size_t j = i + 1;
                while (j < g_glyphs.size() && g_glyphs[j].font == g_glyphs[i].font && std::fabs(g_glyphs[j].q.y0 - g_glyphs[i].q.y0) < 1.5f &&
                       g_glyphs[j].q.x0 > g_glyphs[j - 1].q.x0 &&
                       g_glyphs[j].q.x0 - g_glyphs[j - 1].q.x1 < 8.0f)
                    ++j;
                for (int pass = 0; pass < 2; ++pass) {
                    std::string text;  // (spaces left out)
                    for (size_t k = i; k < j; ++k) text += pass ? g_glyphs[k].b : g_glyphs[k].a;
                    const PrintText* hit = nullptr;
                    std::string rest;
                    for (const PrintText& t : kPrintTexts) {
                        std::string e;
                        for (const char* c = t.english; *c; ++c)
                            if (*c != ' ') e += *c;
                        if (t.prefix ? !text.compare(0, e.size(), e) : text == e) hit = &t, rest = text.substr(std::min(e.size(), text.size()));
                    }
                    if (static const bool tp = std::getenv("GSQUAD_TRACE_PRINT") != nullptr; tp) {  // (testing: each line read once)
                        static std::set<std::string> seen;
                        if (seen.size() < 200 && seen.insert(text).second)
                            std::fprintf(stderr, "[subtitles] printed line '%s' at %.0f,%.0f (first uv %.4f,%.4f-%.4f,%.4f)\n", text.c_str(), g_glyphs[i].q.x0,
                                         g_glyphs[i].q.y0, g_glyphs[i].q.u0, g_glyphs[i].q.v0, g_glyphs[i].q.u1, g_glyphs[i].q.v1);
                    }
                    if (!hit || !g_words.count(hit->key)) continue;
                    Quad q = g_glyphs[i].q;
                    for (size_t k = i; k < j; ++k) {
                        const Quad& g = g_glyphs[k].q;
                        q.x0 = std::min(q.x0, g.x0), q.y0 = std::min(q.y0, g.y0), q.x1 = std::max(q.x1, g.x1), q.y1 = std::max(q.y1, g.y1);
                        q.alpha = std::max(q.alpha, g.alpha);
                        for (int c = 0; c < 3; ++c) q.rgb[c] = std::max(q.rgb[c], g.rgb[c]);
                    }
                    // Its look: the font's, in a picture as wide as the line and as much again on each side (the room a
                    // longer translation may take: these lines stand alone).
                    const PrintFont& pf = g_print_fonts[g_glyphs[i].font];
                    const float lh = std::max(1.0f, q.y1 - q.y0), lw = (q.x1 - q.x0) * float(pf.ch) / lh;
                    const int pw = int(std::lround(lw * 3.0f));
                    Sprite* sp = nullptr;
                    for (Sprite& o : g_print_sprites)
                        if (!std::strcmp(o.key, hit->key) && o.look.w == pw) sp = &o;
                    if (!sp) {
                        if (g_print_sprites.size() > 64) g_print_sprites.clear(), g_active.clear();
                        Sprite n{hit->key, pf.style, 0, 0, 0, 0, 0, 0, {}};
                        n.printed = true;
                        n.look.w = pw, n.look.h = pf.ch, n.look.align = 1;
                        Row r = pf.row;
                        r.x0 = lw, r.x1 = lw * 2.0f;
                        n.look.rows.push_back(r);
                        sp = &g_print_sprites.emplace_back(std::move(n));
                    }
                    const float pad = q.x1 - q.x0;
                    Quad wide = q;
                    wide.x0 -= pad, wide.x1 += pad;
                    Active* a = nullptr;
                    for (Active& o : g_active)
                        if (o.s->printed && !std::strcmp(o.s->key, hit->key) && std::fabs(o.q.y0 - q.y0) < 2) a = &o;
                    if (!a) {
                        if (static const bool trace = std::getenv("GSQUAD_TRACE_SUBTITLES") != nullptr; trace)
                            std::fprintf(stderr, "[subtitles] printed %s (%s) at %.1f,%.1f-%.1f,%.1f\n", hit->key, text.c_str(), q.x0, q.y0, q.x1, q.y1);
                        a = &g_active.emplace_back();
                    }
                    *a = {sp, wide, now, f, rest};
                    break;
                }
                i = j;
            }
            g_glyphs.clear();
        }
    }
    g_frame.fetch_add(1, std::memory_order_relaxed);
}

bool word_texture(uint64_t hash) { return g_words_ready.load(std::memory_order_acquire) && g_word_tex.count(hash); }

bool hide(uint64_t hash, const Quad& q) {
    static const bool trace = std::getenv("GSQUAD_TRACE_SUBTITLES") != nullptr;
    if (g_ready.load(std::memory_order_acquire)) {
        const auto it = g_pics.find(hash);
        if (it != g_pics.end()) {
            std::lock_guard lk(g_cur_m);
            if (trace && (it->second.id != g_cur.id || SDL_GetTicksNS() - g_cur.ns >= kStaleNs))
                std::fprintf(stderr, "[subtitles] %.2f s: %s at %.1f,%.1f-%.1f,%.1f alpha %.2f\n", log::uptime(), id_name(it->second.id).c_str(),
                             q.x0, q.y0, q.x1, q.y1, q.alpha);
            g_cur = {it->second.id, it->second.w, it->second.h, it->second.top, it->second.left, q.x0, q.y0, q.x1, q.y1, q.alpha, SDL_GetTicksNS()};
            return true;
        }
    }
    if (!g_words_ready.load(std::memory_order_acquire)) return false;
    int font = -1;
    for (int k = 0; g_print_font && k < int(std::size(g_print_fonts)); ++k)
        if (g_print_fonts[k].hash == hash) font = k;
    if (font >= 0) {
        const PrintFont& pf = g_print_fonts[font];
        const float uc = (q.u0 + q.u1) * 0.5f, vc = (q.v0 + q.v1) * 0.5f, rows = float(pf.h) / float(pf.ch);
        const int col = std::clamp(int(uc * float(pf.w) / float(pf.cw)), 0, 15), ra = std::clamp(int(vc * rows), 0, 7),
                  rb = std::clamp(int((1.0f - vc) * rows), 0, 7);
        std::lock_guard lk(g_cur_m);
        if (g_glyphs.size() < 512) g_glyphs.push_back({q, char(0x20 + ra * 16 + col), char(0x20 + rb * 16 + col), font});
        // Left out where a translated line was printed lately (its box: the middle third of the one kept).
        const uint64_t f = g_frame.load(std::memory_order_relaxed);
        for (const Active& o : g_active) {
            if (!o.s->printed || o.frame + 2 < f) continue;
            const float w3 = (o.q.x1 - o.q.x0) / 3.0f;
            if (std::fabs(q.y0 - o.q.y0) < 2.0f && q.x0 >= o.q.x0 + w3 - 3.0f && q.x1 <= o.q.x1 - w3 + 3.0f) return true;
        }
        return false;
    }
    const auto it = g_word_tex.find(hash);
    if (it == g_word_tex.end()) {
        // (testing) another picture where a translated word is: its texture
        if (static const bool tm = std::getenv("GSQUAD_TRACE_WORDS_MISS") != nullptr; tm && q.x1 - q.x0 > 4) {
            std::lock_guard lk(g_cur_m);
            for (const Active& o : g_active)
                if (std::fabs(q.x0 - o.q.x0) < 4 && std::fabs(q.x1 - o.q.x1) < 4 && std::fabs(q.y0 - o.q.y0) < 4 && std::fabs(q.y1 - o.q.y1) < 4) {
                    static std::map<uint64_t, bool> seen;
                    if (!seen[hash]) {
                        seen[hash] = true;
                        std::fprintf(stderr, "[subtitles] texture %016llx drawn over word %s: uv %.4f,%.4f-%.4f,%.4f\n", (unsigned long long)hash,
                                     o.s->key, q.u0, q.v0, q.u1, q.v1);
                    }
                }
        }
        return false;
    }
    // GSQUAD_TRACE_WORDS_UV=<hash prefix> (testing): that texture's quads as drawn (box, texture box), each once.
    if (static const char* tu = std::getenv("GSQUAD_TRACE_WORDS_UV"); tu && *tu) {
        char h[17];
        std::snprintf(h, sizeof h, "%016llx", (unsigned long long)hash);
        static std::set<std::string> seen;
        char line[160];
        std::snprintf(line, sizeof line, "box %.0f,%.0f-%.0f,%.0f uv %.4f,%.4f-%.4f,%.4f", q.x0, q.y0, q.x1, q.y1, q.u0, q.v0, q.u1, q.v1);
        if (!std::strncmp(h, tu, std::strlen(tu)) && seen.size() < 300 && seen.insert(line).second) std::fprintf(stderr, "[subtitles] uv %s %s\n", h, line);
    }
    // Which sprite of the texture: by its box in it (the game's v may count from either edge).
    for (const Sprite& s : it->second) {
        const bool u = std::fabs(q.u0 - s.u0) < s.tol_u && std::fabs(q.u1 - s.u1) < s.tol_u;
        const bool v = (std::fabs(q.v0 - s.v0) < s.tol_v && std::fabs(q.v1 - s.v1) < s.tol_v) ||
                       (std::fabs(q.v0 - (1 - s.v1)) < s.tol_v && std::fabs(q.v1 - (1 - s.v0)) < s.tol_v);
        if (!u || !v) continue;
        const uint64_t now = SDL_GetTicksNS();
        std::lock_guard lk(g_cur_m);
        // The same sprite where it was (or moving: overlapping its last place) is the same one; elsewhere another
        // (each player's PRESS START).
        Active* a = nullptr;
        for (Active& o : g_active)
            if (o.s == &s && q.x0 < o.q.x1 && q.x1 > o.q.x0 && q.y0 < o.q.y1 && q.y1 > o.q.y0) a = &o;
        if (!a) {
            if (trace)
                std::fprintf(stderr, "[subtitles] %.2f s (frame %llu): word %s (fill %.0f) at %.1f,%.1f-%.1f,%.1f alpha %.2f rgb %.2f,%.2f,%.2f side %d%s\n",
                             log::uptime(), (unsigned long long)g_frame.load(), s.key,
                             s.look.rows.empty() || s.look.rows[0].segs.empty() ? -1.0f : s.look.rows[0].segs[0].top[0], q.x0, q.y0, q.x1, q.y1, q.alpha, q.rgb[0], q.rgb[1], q.rgb[2], q.side, q.add ? " add" : "");
            g_active.push_back({&s, q, now, g_frame.load(std::memory_order_relaxed)});
        } else {
            a->q = q, a->ns = now, a->frame = g_frame.load(std::memory_order_relaxed);
        }
        return true;
    }
    if (static const bool tm = std::getenv("GSQUAD_TRACE_WORDS_MISS") != nullptr; tm) {
        static std::map<std::tuple<uint64_t, int, int, int, int>, bool> seen;  // (each place once)
        auto& once = seen[{hash, int(q.u0 * 1000), int(q.v0 * 1000), int(q.u1 * 1000), int(q.v1 * 1000)}];
        if (!once && seen.size() < 2000 && (once = true))
            std::fprintf(stderr, "[subtitles] word texture %016llx: no sprite at uv %.4f,%.4f-%.4f,%.4f (box %.0f,%.0f-%.0f,%.0f)\n",
                         (unsigned long long)hash, q.u0, q.v0, q.u1, q.v1, q.x0, q.y0, q.x1, q.y1);
    }
    return false;
}

namespace {
ImFont* g_font[5] = {};  // regular (subtitles), bold, black, serif bold, serif bold italic

// The game's lettering, by kind: the instructions in a plain regular sans, the card messages a bold one, the status
// lines a heavy condensed one, the mission orders a bold italic serif (upright on the tactic panel), the logos heavy
// and slanted.
ImFont* style_font(Style s) {
    ImFont* f = s == kHeavy || s == kLogo || s == kStamp || s == kNeon || s == kReload || s == kHollow ? g_font[2] : s == kSerif ? g_font[4] : s == kSerifUp ? g_font[3] : s == kCard || s == kPrint || s == kHud || s == kGold ? g_font[1] : g_font[0];
    return f ? f : g_font[0];
}
// Narrower than Noto (the game's faces are condensed): its letters' width.
float style_width(Style s) { return s == kNeon || s == kReload || s == kHollow ? 0.8f : s == kHud ? 0.92f : s == kGold ? 0.95f : s == kHeavy || s == kLogo || s == kStamp ? 0.86f : s == kSerif ? 0.9f : s == kPrint ? 0.76f : s == kNarrow ? 0.8f : 1.0f; }

// The subtitle line (picture pixels -> the game's 640x480 -> the window).
void draw_subtitle(ImDrawList* dl, const Cur& cur, const std::string& text, float gx, float gy, float gh) {
    // Laid out in the game's 640x480 pixels where its picture was (its top left; the picture's own scale), then mapped
    // onto the game's 4:3 part of the window. The game's look (its pictures, measured against Noto Sans): white, a
    // plain sans as wide as Noto Sans at 20.5 pixels to the em (ImGui's size counts ascent + descent: 1.362 em),
    // capitals 14.6 pixels tall, rows 24 apart; where the picture's own text starts.
    const float pic = cur.w > 0 ? (cur.x1 - cur.x0) / float(cur.w) : 1.0f;  // (the picture drawn at its size: 1)
    const float scale = gh / 480.0f;
    float size = 27.9f, line_h = 24.0f, stretch = 1.0f;
    // As far right as the panel goes (it ends past the 4:3 screen's edge; the text stays inside it).
    const float wrap = std::max(100.0f, (632.0f - cur.x0) / pic - float(cur.left));
    ImFont* font = g_font[0];
    const int v_first = dl->VtxBuffer.Size;
    std::vector<std::string> rows;
    // Too long for two rows: narrower letters first, then smaller ones; only then a third row.
    static const float kFit[][3] = {{27.9f, 1.0f, 24.0f}, {27.9f, 0.93f, 24.0f}, {26.0f, 0.9f, 22.0f}, {24.0f, 0.88f, 20.0f}};
    for (const auto& k : kFit) {
        size = k[0], stretch = k[1], line_h = k[2];
        auto width = [&](const std::string& r) { return font->CalcTextSizeA(size, 1e9f, 0.0f, r.c_str()).x * stretch; };
        rows.clear();
        for (size_t p = 0; p <= text.size();) {
            size_t e = text.find('\n', p);
            if (e == std::string::npos) e = text.size();
            std::string row, word;
            bool sep = true;  // (a space before the word: none after a break between characters)
            auto put = [&] {
                if (word.empty()) return;
                const std::string t = row.empty() ? word : row + (sep ? " " : "") + word;
                if (!row.empty() && width(t) > wrap) rows.push_back(row), row = word;
                else row = t;
                word.clear();
            };
            for (size_t i = p; i < e; ++i)
                if (text[i] == ' ') put(), sep = true;
                else if (!text.compare(i, 3, kBreakUtf8)) put(), sep = false, i += 2;
                else word += text[i];
            put();
            rows.push_back(row);
            p = e + 1;
        }
        if (rows.size() <= 2) break;
    }
    // Noto Sans: ascent 1.069 em, capitals 0.714 em -> the text's top so that the capitals start 2 pixels down.
    const float em = size / 1.362f;
    // (the first baseline where the game's is: its ink's top is the capitals' and tall letters' -- 0.73 em above it)
    float y = float(cur.top) + 0.73f * 20.5f - 1.069f * em;
    const float x = float(cur.left) - 1.0f;  // (Noto's left side bearing: about a pixel)
    const ImU32 col = IM_COL32(255, 255, 255, int(std::clamp(cur.alpha, 0.0f, 1.0f) * 255.0f + 0.5f));
    const Stops* stops = nullptr;
    for (const Stops& st : kStops)
        if (st.id == cur.id && text.find('\t') != std::string::npos) stops = &st;
    auto put_text = [&](float x0, float sx, const std::string& t) {
        const int v0 = dl->VtxBuffer.Size;
        dl->AddText(font, size, ImVec2(x0, y), col, t.c_str());
        for (int v = v0; v < dl->VtxBuffer.Size; ++v) dl->VtxBuffer[v].pos.x = x0 + (dl->VtxBuffer[v].pos.x - x0) * sx;
    };
    if (stops) {  // (one row: each piece at its stop, squeezed when it would run into the next)
        float at = x;
        size_t p = 0;
        for (int k = 0; p <= text.size() && k < 4; ++k) {
            size_t e = text.find('\t', p);
            if (e == std::string::npos) e = text.size();
            const std::string piece = text.substr(p, e - p);
            const float w = font->CalcTextSizeA(size, 1e9f, 0.0f, piece.c_str()).x;
            const float room = (k < 3 ? stops->x[k] : 1e9f) - 6.0f - at;
            put_text(at, w > room && room > 0 ? room / w : 1.0f, piece);
            if (k >= 3 || e >= text.size()) break;
            at = stops->x[k];
            p = e + 1;
        }
    } else {
        for (const std::string& r : rows) {
            put_text(x, stretch, r);
            y += line_h;
        }
    }
    for (int v = v_first; v < dl->VtxBuffer.Size; ++v) {  // (picture pixels -> game pixels -> window)
        ImVec2& q = dl->VtxBuffer[v].pos;
        q = ImVec2(gx + (cur.x0 + q.x * pic) * scale, gy + (cur.y0 + q.y * pic) * scale);
    }
}

std::vector<std::string> split(const std::string& s, char c) {
    std::vector<std::string> out;
    for (size_t p = 0;;) {
        const size_t e = s.find(c, p);
        out.push_back(s.substr(p, e == std::string::npos ? std::string::npos : e - p));
        if (e == std::string::npos) return out;
        p = e + 1;
    }
}

// A translated picture of words, in its look: each row of the translation on a row of the picture (more or fewer
// rows: spread over the picture's height), as tall as its capitals, its colours, outline and slant; narrower letters
// when longer than the picture has room for, then smaller ones.
void draw_word(ImDrawList* dl, const Active& a, const std::string& text, float gx, float gy, float scale, float shift) {
    const Look& L = a.s->look;
    ImFont* font = style_font(a.s->style);
    const float kx = (a.q.x1 - a.q.x0) / float(L.w), ky = (a.q.y1 - a.q.y0) / float(L.h);  // picture -> game pixels
    // Picture -> window pixels. The letters are made at the picture's own size and scaled up with it, as the game's
    // pictures are (small and drawn enlarged: soft, not sharp at the window's size). GSQUAD_WORDS_SHARPNESS (testing):
    // that many times the picture's size instead.
    static const float sharp = [] { const char* e = std::getenv("GSQUAD_WORDS_SHARPNESS"); return e ? std::max(0.5f, float(std::atof(e))) : 1.0f; }();
    const float K = std::max(0.25f, std::min(ky * scale, ky * sharp));
    ImFontBaked* baked = font->GetFontBaked(100.0f);
    const ImFontGlyph* H = baked ? baked->FindGlyph('H') : nullptr;
    const float cap_r = H && H->Y1 > H->Y0 ? (H->Y1 - H->Y0) / 100.0f : 0.52f, base_r = H ? H->Y1 / 100.0f : 0.78f;
    const ImFontGlyph* D = baked ? baked->FindGlyph('d') : nullptr;  // (ascender height: lower-case rows)
    const float asc_r = D && D->Y1 > D->Y0 ? (D->Y1 - D->Y0) / 100.0f : cap_r;
    // (slanted: the logos; the italic serif when its font is missing)
    const float shear = a.s->style == kLogo || (a.s->style == kSerif && !g_font[4]) ? 0.2f : 0.0f;
    const float condensed = style_width(a.s->style);
    const float alpha = std::clamp(a.q.alpha, 0.0f, 1.0f);
    const float tint[3] = {std::clamp(a.q.rgb[0], 0.0f, 1.0f), std::clamp(a.q.rgb[1], 0.0f, 1.0f), std::clamp(a.q.rgb[2], 0.0f, 1.0f)};
    const int v_first = dl->VtxBuffer.Size;
    if (a.s->frame)  // (a stamp: its frame, then our words over it)
        dl->AddImage(ImTextureRef(ImTextureID(a.s->frame->id)), ImVec2(0, 0), ImVec2(float(L.w), float(L.h)), ImVec2(0, 0), ImVec2(1, 1),
                     IM_COL32(255, 255, 255, int(std::clamp(a.q.alpha, 0.0f, 1.0f) * 255.0f + 0.5f)));
    const int v_text = dl->VtxBuffer.Size;
    const std::vector<std::string> trows = split(text, '\n');
    const size_t nt = trows.size(), np = L.rows.size();
    // Where each row goes: its baseline and capital height.
    std::vector<std::pair<float, float>> place(nt);
    if (nt == np) {
        for (size_t i = 0; i < nt; ++i) place[i] = {L.rows[i].base, std::max(3.0f, L.rows[i].base - L.rows[i].cap_top)};
    } else {
        float cap = 0;
        for (const Row& r : L.rows) cap += r.base - r.cap_top;
        cap = std::max(3.0f, cap / float(np));
        float pitch = np > 1 ? (L.rows.back().base - L.rows.front().base) / float(np - 1) : cap * 1.45f;
        float total = cap + float(nt - 1) * pitch;
        const float room = std::max(float(L.h) - 2.0f, L.rows.back().y1 - L.rows.front().y0);
        if (total > room) {
            const float f = room / total;
            cap *= f, pitch *= f, total = room;
        }
        const float mid = (L.rows.front().cap_top + L.rows.back().base) / 2;
        for (size_t i = 0; i < nt; ++i) place[i] = {mid - total / 2 + cap + float(i) * pitch, cap};
    }
    auto width = [&](float size, const std::string& t) {
        std::string s;
        for (char c : t)
            if (c != '|') s += c;
        return font->CalcTextSizeA(size * K, 1e9f, 0.0f, s.c_str()).x / K * condensed;
    };
    // Each row's letter size; rows as tall in ink as each other (descenders and all) are one size, as the game's lines
    // are (a capital-less row measures by its ascenders, another way).
    std::vector<float> sizes(nt);
    for (size_t i = 0; i < nt; ++i) sizes[i] = place[i].second / (L.rows[std::min(i, np - 1)].lower ? asc_r : cap_r);
    if (nt == np && nt > 1) {
        float lo = 1e9f, hi = 0, big = 0;
        for (const Row& r : L.rows) lo = std::min(lo, r.y1 - r.y0), hi = std::max(hi, r.y1 - r.y0);
        for (float z : sizes) big = std::max(big, z);
        if (hi <= lo * 1.15f)
            for (float& z : sizes) z = big;
    }
    for (size_t i = 0; i < nt; ++i) {
        const Row& pr = L.rows[std::min(i, np - 1)];
        const float base = place[i].first, cap = place[i].second;
        float size = sizes[i];
        // Pieces between the places the game draws its numbers ("\t"): the picture's gaps, or the room before / after
        // its text when the translation starts / ends there.
        std::vector<std::string> pieces = split(trows[i], '\t');
        std::vector<std::pair<float, float>> slots = pr.gaps;
        if (pieces.size() > 1) {
            if (pieces.front().empty() && slots.size() < pieces.size() - 1) slots.insert(slots.begin(), {0.0f, pr.x0});
            if (pieces.back().empty() && slots.size() < pieces.size() - 1) slots.push_back({pr.x1, float(L.w)});
            if (slots.size() < pieces.size() - 1) {  // (no room for them: spaces)
                std::string j;
                for (size_t k = 0; k < pieces.size(); ++k) j += (k ? " " : "") + pieces[k];
                pieces = {j};
            }
        }
        const size_t n = pieces.size();
        // (a little space beside a gap the picture has; none at the room before / after its text)
        auto inner = [&](size_t k) { return std::find(pr.gaps.begin(), pr.gaps.end(), slots[k]) != pr.gaps.end(); };
        const float gap_pad = cap * 0.3f;
        // Each piece's room and anchor (x, and 0 left / 1 centre / 2 right of it).
        std::vector<float> room(n), anchor(n);
        std::vector<int> how(n);
        float sq = 1.0f;
        for (size_t k = 0; k < n; ++k) {
            const float lo = k == 0 ? 0.0f : slots[k - 1].second + (inner(k - 1) ? gap_pad : 0.0f);
            const float hi = k + 1 == n ? float(L.w) : slots[k].first - (inner(k) ? gap_pad : 0.0f);
            if (n == 1 && a.s->frame) {  // (a stamp: inside its frame, as wide as the game's words)
                how[k] = 1, anchor[k] = (pr.x0 + pr.x1) / 2, room[k] = (pr.x1 - pr.x0) * 1.05f;
            } else if (n == 1) {
                const float spare = 0.0f;  // (the game fills its pictures to the edge: no more room past them)
                if (L.align == 1) how[k] = 1, anchor[k] = (pr.x0 + pr.x1) / 2,
                                  room[k] = 2 * std::min(anchor[k], float(L.w) - anchor[k]) + 2 * spare;
                else if (L.align == 0) how[k] = 0, anchor[k] = pr.x0,
                                       room[k] = a.s->style == kHud ? pr.x1 - pr.x0 : float(L.w) - pr.x0 + spare;  // (kHud: the game's number follows)
                else how[k] = 2, anchor[k] = pr.x1, room[k] = pr.x1 + spare;
            } else if (k == 0) {
                how[k] = 2, anchor[k] = hi, room[k] = hi - std::min(lo, pr.x0);
            } else {
                how[k] = 0, anchor[k] = lo, room[k] = (k + 1 == n ? std::max(hi, pr.x1) : hi) - lo;
            }
            const float w = width(size, pieces[k]);
            if (w > 0 && room[k] > 0) sq = std::min(sq, room[k] / w);
        }
        constexpr float kMinSq = 0.72f;
        if (static const bool tl = std::getenv("GSQUAD_TRACE_WORDS_LAYOUT") != nullptr; tl)
            std::fprintf(stderr, "[subtitles] layout %s row %zu: picture %dx%d, cap %.1f size %.1f, width %.1f room %.1f, squeeze %.2f, K %.2f\n",
                         a.s->key, i, L.w, L.h, cap, size, width(size, pieces[0]), room[0], sq, K);
        if (sq < kMinSq) size *= sq / kMinSq, sq = kMinSq;
        const float row_cap = size * (pr.lower ? asc_r : cap_r), top = base - row_cap;
        const float ow = pr.outline_w > 0 ? std::clamp(pr.outline_w * row_cap / std::max(1.0f, pr.base - pr.cap_top), std::max(0.7f, row_cap * (pr.ring ? 0.07f : 0.1f)), row_cap * 0.2f)
                                          : std::max(0.7f, row_cap * 0.12f);
        const int v_row = dl->VtxBuffer.Size;
        if (pr.underline) {  // (bright under the words' start, gone by the picture's right end or the text's, whichever is further)
            const float x0 = pr.x0 - row_cap * 0.15f, x1 = std::max(float(L.w), pr.x0 + width(size, pieces[0]) * sq + row_cap),
                        y0 = base - row_cap * 0.12f, y1 = base + row_cap * 0.3f;
            const int al = int(alpha * 255.0f + 0.5f);
            const ImU32 l = IM_COL32(int(220 * tint[0]), 0, 0, al), m = IM_COL32(int(150 * tint[0]), int(20 * tint[1]), int(30 * tint[2]), al / 2),
                        r = IM_COL32(int(110 * tint[0]), int(30 * tint[1]), int(60 * tint[2]), 0);
            const float xm = x0 + (x1 - x0) * 0.5f;
            dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(xm, y1), l, m, m, l);
            dl->AddRectFilledMultiColor(ImVec2(xm, y0), ImVec2(x1, y1), m, r, r, m);
        }
        int seg = 0;
        for (size_t k = 0; k < n; ++k) {
            const float w = width(size, pieces[k]) * sq;
            float x = how[k] == 0 ? anchor[k] : how[k] == 1 ? anchor[k] - w / 2 : anchor[k] - w;
            for (size_t c = 0; c < pieces[k].size();) {  // (runs of one colour: | moves on to the row's next)
                size_t e = pieces[k].find('|', c);
                if (e == std::string::npos) e = pieces[k].size();
                const std::string run = pieces[k].substr(c, e - c);
                const Seg& sg = pr.segs[size_t(std::min<int>(seg, int(pr.segs.size()) - 1))];
                auto put = [&](float ox, float oy, const float* top_c, const float* bot_c) {
                    const int v0 = dl->VtxBuffer.Size;
                    dl->AddText(font, size * K, ImVec2(0, 0), IM_COL32_WHITE, run.c_str());
                    for (int v = v0; v < dl->VtxBuffer.Size; ++v) {
                        ImDrawVert& dv = dl->VtxBuffer[v];
                        dv.pos = ImVec2(x + dv.pos.x / K * condensed * sq + ox, base - base_r * size + dv.pos.y / K + oy);
                        // (the colours were measured over the top and bottom thirds: at 1/6 and 5/6 of the letters' height)
                        const float t = std::clamp(((dv.pos.y - oy - top) / std::max(1.0f, row_cap) - 1.0f / 6.0f) * 1.5f, 0.0f, 1.0f);
                        int c8[3];
                        for (int q = 0; q < 3; ++q) c8[q] = int(std::clamp((top_c[q] + (bot_c[q] - top_c[q]) * t) * tint[q], 0.0f, 255.0f));
                        dv.col = IM_COL32(c8[0], c8[1], c8[2], int(alpha * 255.0f + 0.5f));
                    }
                };
                if (pr.glow) {
                    // (rings of faint copies, thicker near the letters: a smooth halo, not separate copies showing)
                    for (int ring = 0; ring < 5; ++ring) {
                        const float rr = (0.7f + 0.6f * float(ring)) * ow, fade = 0.17f * (1.0f - 0.16f * float(ring));
                        for (int d = 0; d < 16; ++d) {
                            const float an = (float(d) + (ring & 1 ? 0.5f : 0.0f)) * 0.3927f;
                            const int v0 = dl->VtxBuffer.Size;
                            put(std::cos(an) * rr, std::sin(an) * rr, pr.glow_col, pr.glow_col);
                            for (int v = v0; v < dl->VtxBuffer.Size; ++v) {
                                ImU32& c = dl->VtxBuffer[v].col;
                                c = (c & 0x00FFFFFFu) | (ImU32(float(c >> 24) * fade) << 24);
                            }
                        }
                    }
                }
                const bool shadow = pr.outline && (pr.shadow[0] != 0 || pr.shadow[1] != 0);
                if (shadow) {
                    const float sw = pr.ring ? ow * 1.6f : ow;  // (past the outline)
                    put(pr.shadow[0] * sw * 0.5f, pr.shadow[1] * sw * 0.5f, pr.outline_col, pr.outline_col);
                    put(pr.shadow[0] * sw, pr.shadow[1] * sw, pr.outline_col, pr.outline_col);
                }
                if (pr.outline && (pr.ring || !shadow))
                    for (int d = 0; d < 8; ++d) {
                        static const float kDir[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {.7f, .7f}, {-.7f, .7f}, {.7f, -.7f}, {-.7f, -.7f}};
                        put(kDir[d][0] * ow, kDir[d][1] * ow, pr.outline_col, pr.outline_col);
                    }
                if (pr.inner)
                    for (int d = 0; d < 8; ++d) {
                        static const float kDir[8][2] = {{1, 0}, {-1, 0}, {0, 1}, {0, -1}, {.7f, .7f}, {-.7f, .7f}, {.7f, -.7f}, {-.7f, -.7f}};
                        put(kDir[d][0] * ow * 0.4f, kDir[d][1] * ow * 0.4f, pr.inner_col, pr.inner_col);
                    }
                if (!pr.hollow) put(0, 0, sg.top, sg.bot);
                x += width(size, run) * sq;
                if (e < pieces[k].size()) ++seg;
                c = e + 1;
            }
        }
        if (shear != 0.0f)
            for (int v = v_row; v < dl->VtxBuffer.Size; ++v) dl->VtxBuffer[v].pos.x += (base - dl->VtxBuffer[v].pos.y) * shear;
    }
    if (a.s->angle != 0.0f) {  // (a stamp's words: tilted as its were, about the middle)
        const float ca = std::cos(a.s->angle), sa = std::sin(a.s->angle), cx = float(L.w) / 2, cy = float(L.h) / 2;
        for (int v = v_text; v < dl->VtxBuffer.Size; ++v) {
            ImVec2& q = dl->VtxBuffer[v].pos;
            const float dx = q.x - cx, dy = q.y - cy;
            q = ImVec2(cx + dx * ca - dy * sa, cy + dx * sa + dy * ca);
        }
    }
    for (int v = v_first; v < dl->VtxBuffer.Size; ++v) {  // (picture pixels -> game pixels -> window)
        ImVec2& q = dl->VtxBuffer[v].pos;
        q = ImVec2(gx + float(a.q.side) * shift + (a.q.x0 + q.x * kx) * scale, gy + (a.q.y0 + q.y * ky) * scale);
    }
}
}  // namespace

void frame(SDL_Window* win) {
    if (!enabled()) return;
    const uint64_t now = SDL_GetTicksNS();
    Cur cur;
    std::vector<Active> act;
    {
        std::lock_guard lk(g_cur_m);
        cur = g_cur;
        // Gone: not drawn in the game's last whole frame (or, the game held, for a while).
        const uint64_t f = g_frame.load(std::memory_order_relaxed);
        std::erase_if(g_active, [&](const Active& a) { return a.frame + 1 < f || now - a.ns >= kStaleNs; });
        act = g_active;
    }
    static uint64_t shown_sig = 0;
    static uint32_t shown_id = 0;
    const auto line = cur.id && now - cur.ns < kStaleNs ? g_lines.find(cur.id) : g_lines.end();
    const bool sub = line != g_lines.end();
    if (!sub && act.empty()) {
        if (shown_sig) publish(nullptr), shown_sig = 0;
        shown_id = 0;
        return;
    }
    int ww = 0, wh = 0;
    SDL_GetWindowSizeInPixels(win, &ww, &wh);
    if (ww <= 0 || wh <= 0) return;
    // (the same as drawn: kept)
    uint64_t sig = 0x9E3779B97F4A7C15ull;
    auto mix = [&](double v) { sig = (sig ^ uint64_t(int64_t(std::lround(v * 8.0)))) * 0x100000001B3ull; };
    mix(ww), mix(wh);
    if (sub) mix(cur.id), mix(cur.x0), mix(cur.y0), mix(cur.x1), mix(std::lround(std::clamp(cur.alpha, 0.0f, 1.0f) * 255.0f));
    for (const Active& a : act) {
        mix(double(reinterpret_cast<uintptr_t>(a.s) & 0xFFFFFFF)), mix(a.q.x0), mix(a.q.y0), mix(a.q.x1), mix(a.q.y1), mix(a.q.side);
        mix(std::lround(a.q.alpha * 255.0f));
        for (float c : a.q.rgb) mix(std::lround(c * 255.0f));
        for (char c : a.suffix) mix(c);
    }
    if (static const char* t = std::getenv("GSQUAD_TRACE_SUBTITLES"); t && !std::strcmp(t, "shot")) {
        static std::map<std::string, bool> shot;
        std::string name;
        // (a word once it has stood still a moment: its zoom-in done)
        static std::map<const Sprite*, std::pair<float, int>> still;
        for (const Active& a : act) {
            auto& st = still[a.s];
            const float k = a.q.x0 + a.q.y0 * 1000 + a.q.x1 * 7 + a.q.alpha * 3;
            st.second = st.first == k ? st.second + 1 : 0;
            st.first = k;
            if (name.empty() && st.second >= 20 && a.q.x1 - a.q.x0 > 4 && a.q.y1 - a.q.y0 > 4 && a.q.alpha > 0.9f && !shot["word_" + std::string(a.s->key)]) {
                name = "word_" + std::string(a.s->key);
                std::fprintf(stderr, "[subtitles] shot %s at %.1f,%.1f-%.1f,%.1f side %d\n", a.s->key, a.q.x0, a.q.y0, a.q.x1, a.q.y1, a.q.side);
            }
        }
        if (!name.empty() && !shot[name]) {
            shot[name] = true;
            std::error_code ec;
            fs::create_directories("work/captures", ec);
            gpu::request_window_shot("work/captures/" + name + ".ppm");
        }
    }
    // GSQUAD_TRACE_WORDS_SEQ=KEYPREFIX:step (testing): window pictures every step frames while a word whose key starts with
    // KEYPREFIX shows (words that keep moving, e.g. the big MISSION START banner).
    if (static const char* sq = std::getenv("GSQUAD_TRACE_WORDS_SEQ"); sq && std::strchr(sq, ':')) {
        static const std::string pre(sq, size_t(std::strchr(sq, ':') - sq));
        static const int step = std::max(1, std::atoi(std::strchr(sq, ':') + 1));
        static int n = 0, frame = 0;
        bool on = false;
        for (const Active& a : act)  // (prefixes split by '|')
            for (size_t i = 0; i <= pre.size();) {
                const size_t e = std::min(pre.find('|', i), pre.size());
                on |= e > i && !std::strncmp(a.s->key, pre.c_str() + i, e - i);
                i = e + 1;
            }
        if (on && frame++ % step == 0 && n < 400) {
            char name[96];
            std::snprintf(name, sizeof name, "work/captures/seq_%03d.ppm", n++);
            std::error_code ec;
            fs::create_directories("work/captures", ec);
            gpu::request_window_shot(name);
        }
    }
    if (sig == shown_sig) return;

    ImGuiContext* prev = ImGui::GetCurrentContext();
    if (!g_ctx) {
        g_ctx = ImGui::CreateContext();
        ImGui::SetCurrentContext(g_ctx);
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
        io.BackendRendererName = "gsq-subtitles";
        auto add = [&](const unsigned char* data, size_t n, const char* name) -> ImFont* {
            if (n <= 16) return nullptr;
            ImFontConfig cfg;
            cfg.FontDataOwnedByAtlas = false;  // (ours: static)
            std::snprintf(cfg.Name, sizeof cfg.Name, "%s", name);
            return io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(data), int(n), 0.0f, &cfg);
        };
        g_font[0] = add(kSubtitleFontRegular, sizeof kSubtitleFontRegular, "Noto Sans Regular (subset)");
        if (!g_font[0]) g_font[0] = io.Fonts->AddFontDefault();
        g_font[1] = add(kWordsFontBold, sizeof kWordsFontBold, "Noto Sans Bold (subset)");
        g_font[2] = add(kWordsFontBlack, sizeof kWordsFontBlack, "Noto Sans Black (subset)");
        g_font[3] = add(kWordsFontSerif, sizeof kWordsFontSerif, "Noto Serif Bold (subset)");
        g_font[4] = add(kWordsFontSerifItalic, sizeof kWordsFontSerifItalic, "Noto Serif Bold Italic (subset)");
    }
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(ww), float(wh));
    io.DeltaTime = 1.0f / 60.0f;
    ImGui::NewFrame();
    float gx, gy, gw, gh;
    gpu::game_rect_px(gx, gy, gw, gh);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    if (sub) draw_subtitle(dl, cur, line->second, gx, gy, gh);
    const float shift = gpu::hud_shift_px();
    // MISSION beside START / CLEARED / ABORTED (two pictures side by side, each copy of the banner as a pair): one line
    // across both, centred, as a translation's words seldom fit each picture's own width.
    std::set<const Active*> joined;
    for (const Active& a : act) {
        if (std::strcmp(a.s->key, "BIG_MISSION") != 0) continue;
        const Active* best = nullptr;
        for (const Active& o : act)
            if (!joined.count(&o) && o.q.add == a.q.add && o.q.x0 >= a.q.x0 &&
                std::fabs((o.q.y0 + o.q.y1) - (a.q.y0 + a.q.y1)) < 0.2f * (a.q.y1 - a.q.y0) &&
                std::fabs((o.q.y1 - o.q.y0) - (a.q.y1 - a.q.y0)) < 0.15f * (a.q.y1 - a.q.y0) && std::fabs(o.q.alpha - a.q.alpha) < 0.03f &&
                (!std::strcmp(o.s->key, "BIG_START") || !std::strcmp(o.s->key, "BIG_CLEARED") || !std::strcmp(o.s->key, "BIG_ABORTED")) &&
                (!best || o.q.x0 < best->q.x0))
                best = &o;
        const auto w1 = g_words.find(a.s->key);
        const auto w2 = best ? g_words.find(best->s->key) : g_words.end();
        if (!best || w1 == g_words.end() || w2 == g_words.end() || a.q.x1 - a.q.x0 < 1.0f || a.s->look.rows.empty()) continue;
        joined.insert(&a), joined.insert(best);
        Sprite both = *a.s;  // (MISSION's look, its picture widened to the pair at its own scale)
        const float per_px = float(both.look.w) / (a.q.x1 - a.q.x0);
        both.look.w = std::max(1, int(std::lround((best->q.x1 - a.q.x0) * per_px)));
        both.look.align = 1;
        for (Row& r : both.look.rows) {
            r.x1 = float(both.look.w) - r.x0;
            for (Seg& sg : r.segs) sg.x0 = r.x0, sg.x1 = r.x1;
        }
        Active pair = a;
        pair.s = &both;
        pair.q.x1 = best->q.x1;
        draw_word(dl, pair, w1->second + " " + w2->second, gx, gy, gh / 480.0f, shift);
    }
    for (const Active& a : act) {
        if (joined.count(&a)) continue;
        const auto w = g_words.find(a.s->key);
        if (w == g_words.end()) continue;
        // A layer the game adds over the word (a flash or glow: another picture of it): left out while the word itself
        // is there (our letters can't add light; drawn over they would hide its colours), else drawn faint.
        if (a.q.add) {
            bool under = false;
            for (const Active& o : act)
                under = under || (&o != &a && !o.q.add && !std::strcmp(o.s->key, a.s->key) && a.q.x0 < o.q.x1 && a.q.x1 > o.q.x0 &&
                                  a.q.y0 < o.q.y1 && a.q.y1 > o.q.y0);
            if (under) continue;
            Active f = a;
            f.q.alpha *= 0.5f;
            draw_word(dl, f, w->second, gx, gy, gh / 480.0f, shift);
            continue;
        }
        draw_word(dl, a, a.suffix.empty() ? w->second : w->second + " " + a.suffix, gx, gy, gh / 480.0f, shift);
    }
    ImGui::Render();

    for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {  // (the font atlas, under our own ids)
        if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
            if (t->Status == ImTextureStatus_WantCreate) t->SetTexID(ImTextureID(g_next_tex++));
            auto tex = std::make_shared<gpu::dev::UiTexture>();
            tex->id = int(t->TexID);
            tex->w = t->Width;
            tex->h = t->Height;
            tex->px.resize(size_t(t->Width) * size_t(t->Height));
            const unsigned char* src = static_cast<const unsigned char*>(t->GetPixels());
            if (t->Format == ImTextureFormat_Alpha8)
                for (size_t i = 0; i < tex->px.size(); ++i) tex->px[i] = uint32_t(src[i]) << 24 | 0x00FFFFFFu;
            else
                std::memcpy(tex->px.data(), src, tex->px.size() * 4);
            static uint64_t tex_version = 1ull << 40;
            tex->version = ++tex_version;
            g_textures[tex->id] = std::move(tex);
            t->SetStatus(ImTextureStatus_OK);
        } else if (t->Status == ImTextureStatus_WantDestroy && t->UnusedFrames > 0) {
            g_textures.erase(int(t->TexID));
            t->SetTexID(ImTextureID_Invalid);
            t->SetStatus(ImTextureStatus_Destroyed);
        }
    }
    for (const Active& a : act)  // (stamps' frames)
        if (a.s->frame) g_textures[a.s->frame->id] = a.s->frame;
    const ImDrawData* dd = ImGui::GetDrawData();
    auto d = std::make_shared<gpu::dev::UiDraw>();
    static_assert(sizeof(ImDrawVert) == sizeof(gpu::dev::UiVert) && sizeof(ImDrawIdx) == sizeof(uint16_t));
    for (const ImDrawList* l : dd->CmdLists) {
        const uint32_t vbase = uint32_t(d->vtx.size()), ibase = uint32_t(d->idx.size());
        d->vtx.resize(vbase + size_t(l->VtxBuffer.Size));
        std::memcpy(d->vtx.data() + vbase, l->VtxBuffer.Data, size_t(l->VtxBuffer.Size) * sizeof(ImDrawVert));
        d->idx.insert(d->idx.end(), l->IdxBuffer.Data, l->IdxBuffer.Data + l->IdxBuffer.Size);
        for (const ImDrawCmd& cmd : l->CmdBuffer) {
            if (cmd.UserCallback || !cmd.ElemCount) continue;
            gpu::dev::UiCmd uc{};
            uc.clip[0] = cmd.ClipRect.x, uc.clip[1] = cmd.ClipRect.y, uc.clip[2] = cmd.ClipRect.z, uc.clip[3] = cmd.ClipRect.w;
            uc.tex = int(cmd.GetTexID());
            uc.idx_off = ibase + cmd.IdxOffset;
            uc.idx_count = cmd.ElemCount;
            uc.vtx_off = vbase + cmd.VtxOffset;
            d->cmds.push_back(uc);
        }
    }
    for (const auto& [tid, t] : g_textures) d->textures.push_back(t);
    d->version = (1ull << 40) + ++g_ui_version;
    ImGui::SetCurrentContext(prev);
    publish(std::move(d));
    // GSQUAD_TRACE_SUBTITLES=shot (testing): the window a moment after each translated line or word comes up
    // (work/captures/subtitle_<ID>.ppm, word_<NAME>.ppm).
    if (static const char* t = std::getenv("GSQUAD_TRACE_SUBTITLES"); t && !std::strcmp(t, "shot")) {
        static std::map<std::string, bool> shot;
        std::string name;
        if (sub && cur.id != shown_id) name = "subtitle_" + id_name(cur.id);
        if (!name.empty() && !shot[name]) {
            shot[name] = true;
            std::error_code ec;
            fs::create_directories("work/captures", ec);
            gpu::request_window_shot("work/captures/" + name + ".ppm");
        }
    }
    shown_sig = sig;
    shown_id = sub ? cur.id : 0;
}

std::shared_ptr<const gpu::dev::UiDraw> ui() {
    std::lock_guard lk(g_ui_m);
    return g_ui;
}

}  // namespace gsq::subtitles
