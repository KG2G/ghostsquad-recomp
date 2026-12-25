// Ghost Squad's progress read from its memory (testing): the progress log (GSQUAD_PROGRESS=1) and the conditions of
// event-based input scripts. RAM map: see hooks.cpp ("The players").
#include "game_state.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "gsq/helpers.h"
#include "gsq/memory.h"

namespace gsq {
int weapon_class_in_hand(int p);  // (hooks.cpp)
}
namespace gsq::game {

namespace {
constexpr uint32_t kPlayers = 0x465A20, kPlayerStride = 0x1AC, kStage = 0x458488;

uint32_t player_object(int p) {
    const uint32_t o = rd<uint32_t>(kPlayers + uint32_t(p) * kPlayerStride + 0xF4);
    return o >= 0x1000 && o < mem::kMemSize ? o : 0;
}
}  // namespace

// stage, p1/p2 (player state: 0 not playing, 2 playing, 8 continue), life1/life2, score1/score2, route1/route2 (route
// id), path1/path2 (frame along the route's path).
bool value(const std::string& key, long& out) {
    const int p = !key.empty() && key.back() == '2' ? 1 : 0;
    const uint32_t rec = kPlayers + uint32_t(p) * kPlayerStride;
    if (key == "stage") out = rd<int32_t>(kStage);
    else if (key == "game") out = rd<int32_t>(0x458460);  // (the flow state: 7 mission select, 14 playing)
    else if (key == "p1" || key == "p2") out = rd<uint8_t>(rec + 0x08);
    else if (key == "life1" || key == "life2") out = player_object(p) ? rd<int32_t>(player_object(p) + 0xB8) : 0;
    else if (key == "score1" || key == "score2") out = rd<int32_t>(rec + 0x30);
    else if (key == "class1" || key == "class2") out = weapon_class_in_hand(p);  // (8: the sniper sections' rifle)
    else if (key == "route1" || key == "route2") {  // (the player's route id: its record's first word)
        const uint32_t o = player_object(p), r = o ? rd<uint32_t>(o + 0x100) : 0;
        out = r >= 0x1000 && r < mem::kMemSize ? long(rd<uint32_t>(r)) : -1;
    } else if (key == "path1" || key == "path2") out = player_object(p) ? long(rd<float>(player_object(p) + 0x10C)) : 0;
    else return false;
    return true;
}
std::string mission_name(long) { return ""; }
std::string where() {
    char b[64];
    std::snprintf(b, sizeof b, "stage %d", rd<int32_t>(kStage));
    return b;
}
std::string state_name(int) { return ""; }
bool condition(const std::string& cond, std::string* err) {
    static const char* const ops[] = {"!=", ">=", "<=", "=", ">", "<"};
    for (const char* op : ops) {
        const size_t at = cond.find(op);
        if (at == std::string::npos) continue;
        const std::string key = cond.substr(0, at), want = cond.substr(at + std::strlen(op));
        long v = 0;
        if (!value(key, v)) {
            if (err) *err = "unknown value '" + key + "'";
            return false;
        }
        char* end = nullptr;
        const long w = std::strtol(want.c_str(), &end, 0);
        if (end == want.c_str() || *end) {
            if (err) *err = "not a number: '" + want + "'";
            return false;
        }
        if (!std::strcmp(op, "!=")) return v != w;
        if (!std::strcmp(op, ">=")) return v >= w;
        if (!std::strcmp(op, "<=")) return v <= w;
        if (!std::strcmp(op, "=")) return v == w;
        if (!std::strcmp(op, ">")) return v > w;
        return v < w;
    }
    if (err) *err = "no comparison in '" + cond + "'";
    return false;
}
// GSQUAD_PROGRESS=1: a "[progress]" line whenever the stage or a player's state changes.
void progress_tick(uint64_t vblank) {
    static const bool on = std::getenv("GSQUAD_PROGRESS") != nullptr;
    if (!on) return;
    static long last[3] = {-1, -1, -1};
    long now[3];
    value("stage", now[0]), value("p1", now[1]), value("p2", now[2]);
    if (std::memcmp(now, last, sizeof now)) {
        std::fprintf(stderr, "[progress] vblank %llu: stage %ld, P1 %ld, P2 %ld\n", (unsigned long long)vblank, now[0],
                     now[1], now[2]);
        std::memcpy(last, now, sizeof now);
    }
}

}  // namespace gsq::game
