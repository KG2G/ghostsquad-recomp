// Ninja / Paradise mode (the Wii version's): its enemy models converted for the arcade game, from the player's own Wii
// import (work/wiidata) and arcade files. Nothing of either game is in this source; the converted files are
// written to the data folder (work/wiidata/ninja or /paradise) and read in place of the arcade's (kernel/io.cpp).
#pragma once
#include <filesystem>
#include <string>

namespace gsq::ninja {
// The folder with the converted files when a Wii mode is on (GSQUAD_WII_MODE=ninja / paradise) and the Wii content is
// imported, converting first if that wasn't done yet (or was done by an older version); empty otherwise.
std::filesystem::path overlay_dir();
// Sets the program's enemy part bone lists to the converted models' (once; when Ninja mode's files are in use).
void patch_program();
// Convert now (wii: the imported files folder, media: the arcade media folder, xbe: the arcade program; mode: the
// Wii mode, "ninja" or "paradise").
bool convert(const std::filesystem::path& wii, const std::filesystem::path& media, const std::filesystem::path& xbe,
             const std::filesystem::path& out, const std::string& mode, std::string* error);
}  // namespace gsq::ninja
