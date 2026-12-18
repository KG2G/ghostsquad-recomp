#pragma once
// The game's progress read from its memory (testing): the progress log (GSQUAD_PROGRESS=1) and the
// conditions of event-based input scripts (io/jvs.cpp, "wait ..." lines).
#include <cstdint>
#include <string>

namespace gsq::game {

// A value by name: stage, p1/p2 (player state byte: 0 not playing, 2 playing, 8 continue), life1/life2,
// score1/score2. False for an unknown name.
bool value(const std::string& key, long& out);
// A mission's name for a stage number ("" while not known).
std::string mission_name(long stage);
// Where the game is now, for the log.
std::string where();
// The game's own name of a state number ("" when unknown).
std::string state_name(int state);
// A condition "key=value", "key!=value", "key>=value", "key<=value", "key>value", "key<value"
// err set when it can't be read.
bool condition(const std::string& cond, std::string* err = nullptr);
// Each vblank: with GSQUAD_PROGRESS=1, a "[progress]" line for every change.
void progress_tick(uint64_t vblank);

}  // namespace gsq::game
