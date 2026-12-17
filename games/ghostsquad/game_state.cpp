// Ghost Squad's progress read from its memory (testing): not mapped yet, so nothing is known.
#include "game_state.h"

namespace vc3::game {

bool value(const std::string&, long&) { return false; }
std::string mission_name(long) { return ""; }
std::string where() { return ""; }
std::string state_name(int) { return ""; }
bool condition(const std::string& cond, std::string* err) {
    if (err) *err = "game state not known yet (" + cond + ")";
    return false;
}
void progress_tick(uint64_t) {}

}  // namespace vc3::game
