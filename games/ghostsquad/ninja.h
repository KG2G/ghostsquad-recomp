// Ninja / Paradise mode (the Wii version's): its enemy models converted for the arcade game, from the player's own Wii
// import (work/wiidata) and arcade files. Nothing of either game is in this source; the converted files are
// written to the data folder (work/wiidata/ninja or /paradise) and read in place of the arcade's (kernel/io.cpp).
#pragma once
#include <filesystem>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace gsq::ninja {
// The folder with the converted files when a Wii mode is on (GSQUAD_GAME_MODE=ninja / paradise) and the Wii content is
// imported, converting first if that wasn't done yet (or was done by an older version); empty otherwise.
std::filesystem::path overlay_dir();
// The game screen sprite texture the mode's weapon name / icon went into (convert_hud): its bytes as converted and as
// shipped (for the renderer's texture rules); false when the mode has none.
bool hud_texture(std::vector<uint8_t>& now, std::vector<uint8_t>& orig);
// A DXT5 block of 16 RGBA texels (rows of 4), as the converted textures are written.
void dxt5_block(const uint8_t (*t)[4], uint8_t* o);
// Sets the program's enemy part bone lists to the converted models' (once; when Ninja mode's files are in use).
void patch_program();
// A converted media file's name for now (Ninja's mission 2 takes its own swat set); swat_tono: that set is in use.
std::string media_name(const std::string& name);
bool swat_tono();
// Convert now (wii: the imported files folder, media: the arcade media folder, xbe: the arcade program; mode: the
// Wii mode, "ninja" or "paradise").
bool convert(const std::filesystem::path& wii, const std::filesystem::path& media, const std::filesystem::path& xbe,
             const std::filesystem::path& out, const std::string& mode, std::string* error);
// The Training firing range's room (Wii objset_stage_training.gos "training_stage") appended to mdl_stage1.bin /
// tex_stage1.bin, written to `dir`; returns the room's object index in the set. Throws on failure.
uint32_t convert_range(const std::filesystem::path& wii, const std::filesystem::path& media, const std::filesystem::path& dir);
// A Shooting Match target board (objset_oso_training.gos entry: 0 square, 40 tall): triangles in metres around its
// rings' centre (the model's own space: drawn 6 m in front of the camera, at its height), with each one's texture name (no extension) and vertex colours (RGBA8).
struct TargetTri { float x[3], y[3], z[3], u[3], v[3]; uint32_t col[3]; std::string tex; };
std::vector<TargetTri> range_target(const std::filesystem::path& wii, int entry);
// ... by the entry's name (the Quick Hit targets: training_quickhit_b_1 etc.).
std::vector<TargetTri> range_target(const std::filesystem::path& wii, const std::string& name);
// A Wii sound bank's (.csb) elements whose path has `tag`: file name -> mono PCM at 22.05 kHz.
std::map<std::string, std::vector<int16_t>> csb_sounds(const std::filesystem::path& file, const std::string& tag);
}  // namespace gsq::ninja
