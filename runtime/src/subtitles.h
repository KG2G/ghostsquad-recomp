// Translated subtitles: the game's subtitles are pictures (media/capdat_e.bin: one small picture of white text per
// line, 1 or 2 rows, drawn beside the speaker's portrait). With a translation file for the game-text language
// (<data folder>/translations/<code>.txt: "V010_000S = text" per line, \n for a new row, # comments), the picture of a
// translated line is left out where the game draws it and the translation is drawn in its place, as the game's text
// looks (white, a plain sans), on the window like the pause menu -- the game's own memory is never changed (netplay
// stays in step whatever language each player reads).
//
// Packs: downloaded from the translations repository (github.com/KG2G/ghostsquad-recomp-translations,
// subtitles/<code>.txt) by the launcher's Game files page. Japanese needs none: it is the game's own Japanese version.
#pragma once
#include <SDL3/SDL.h>

#include <cstdint>
#include <memory>
#include <string>

#include "gpu/device.h"

namespace gsq::subtitles {

// ---- Translation packs (the launcher)
bool pack_exists(const std::string& code);     // a pack is made for this language ("de", "fr", ...)
bool pack_installed(const std::string& code);  // downloaded
// The download (start_pack_download): 0 none, 1 downloading, 2 done, 3 failed.
int pack_state();
void start_pack_download(const std::string& code);
void remove_pack(const std::string& code);
// Is the installed pack the newest? (background, once per run) 0 not checked, 1 checking, 2 up to date, 3 newer one
// downloaded and waiting (apply_pack_update), 4 the check failed.
void start_pack_check(const std::string& code);
int pack_check_state(const std::string& code);
void apply_pack_update(const std::string& code);

// The game-text language's code: GSQUAD_GAME_TEXT (testing: a code, or "off"), else the menu language's
// ("en", "de", "fr", "es", "it", "ja").
std::string game_text_code();

// Before the game starts: the language's translation file read, the game's pictures of its lines found (background).
void load();

// ---- The renderer (its thread)
// Translated lines are ready (cheap: checked before anything else per draw).
bool enabled();
// A 2D draw whose first texture has this content hash, its screen box (640x480) and vertex alpha: true when it is a
// translated line's picture -- then the draw is left out and the translation shown there.
bool hide(uint64_t hash, float x0, float y0, float x1, float y1, float alpha);

// ---- The window loop
void frame(SDL_Window* win);  // after the pause menu's frame
std::shared_ptr<const gpu::dev::UiDraw> ui();  // what to draw over the picture (nullptr: nothing)

}  // namespace gsq::subtitles
