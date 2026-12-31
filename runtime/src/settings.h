// User settings: one table of options, saved to settings.ini in the data folder (the per-user
// folder, or the player's own install folder: see settings.cpp), edited in the launcher. Each option is also an environment
// variable (GSQUAD_*): a variable set before starting wins over the file, and apply()
// exports the saved values as variables for the rest of the program to read.
#pragma once
#include <string>
#include <vector>

namespace gsq::settings {

struct Choice {
    const char* value;  // stored / exported value
    const char* label;  // shown in the launcher
};

struct Option {
    const char* key;      // name in the settings file
    const char* env;      // environment variable it maps to (nullptr: launcher-only)
    const char* section;  // launcher grouping
    const char* label;
    const char* help;
    std::vector<Choice> choices;
    const char* def;      // default value
};

const std::vector<Option>& options();
void load();  // from the settings file (missing file: defaults)
bool save();  // writes the settings file
// Make `dir` the data folder ("" = the default per-user folder): settings.ini moves there and is
// found there from now on. False if the folder can't be written (nothing changes then).
bool relocate(const std::string& dir);
// Remove the per-user folder if nothing is left in it (everything lives in the player's own folder).
void tidy_default_folder();
std::string get(const char* key);
// Game mode's choices other than Arcade (Training, Ninja, Paradise) only once the Wii files are imported (the row
// is hidden until then and the setting reads as Arcade).
bool game_modes_available();
// Under RecompLauncher: wii_imported in settings.ini = 1 once the Wii files are imported, else 0 (its page greys out
// Game mode until then); saved when it changes. Started any other way: nothing.
void sync_wii_marker();
// A difficulty preset's values (difficulty_preset's choices) for difficulty, life, collision and gun_looseness, in that
// order; nullptr for Custom.
const char* const* preset_values(const std::string& preset);
void set(const char* key, const std::string& value);
// The environment already sets this option (it can't be changed from the launcher).
bool overridden(const char* key);
// Crosshair rows that don't apply now (launcher and pause menu): all of them with the crosshair off,
// the colors unless the style is Standard (the image files: the launcher shows them only for Custom).
bool crosshair_row_hidden(const char* key);
// The difficulty preset's four rows (reaction time, lives, collision, gun looseness): shown only for Custom.
bool preset_row_hidden(const char* key);
// Both players use the same gamepad (and neither is off): it follows player 1's rumble / adaptive triggers settings.
bool players_share_pad();
// Exports every option that isn't overridden as its environment variable.
void apply();
void lock_env(const char* env);  // (netplay: a value forced after apply() stays forced)
// Undo apply()'s variables (not the ones set before starting): before starting the program again, so its
// launcher reads settings.ini instead of seeing every option as set from outside.
void unexport();
std::string file_path();

}  // namespace gsq::settings
