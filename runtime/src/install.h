// Game file import: the player's own dump -> the files the recompiled game runs from.
//
//   ghostsqu.zip    MAME set holding the security PIC (317-0398-com.pic; the loose
//                   .pic file works too)
//   gdx-0012a.chd   the GD-ROM (MAME CHD)
//
// Both are checked by SHA-1 (the PIC file, and the CHD's own data hash from its header),
// the game file is read from the disc's high-density area (ISO 9660), decrypted (DES, key
// from the PIC), and its FATX file system is unpacked to work/fs; the executable's SHA-1
// must then match the one the code was recompiled from.
#pragma once
#include <atomic>
#include <mutex>
#include <string>

namespace gsq::install {

struct Files {
    std::string pic;  // zip (or .data file) with the PIC data
    std::string chd;
};
// Looks for the files next to the program (for convenience; the player can pick them too).
Files find();
// The folder the program is in (the .AppImage file's, or the executable's).
std::string program_dir();
// Where the game is installed (work/ and its caches live there): the chosen folder or, when
// none is chosen, the per-user data folder. use_location() makes it the current directory.
std::string default_location();
void set_default_location(const std::string& dir);  // main: where it starts (a project tree in development)
std::string location();  // from the settings (install_dir) or the default
bool use_location(const std::string& dir);

// The game is installed and is the version this build was recompiled from.
bool installed(std::string* problem = nullptr);

// Import in the background (start) or on this thread (run: returns false on failure).
struct Progress {
    std::atomic<int> state{0};  // 0 idle, 1 working, 2 done, 3 failed
    std::atomic<float> fraction{0};
    std::mutex m;
    std::string message;  // current step / error (guarded by m)
};
Progress& progress();
void start(const Files& f);  // into location()
bool run(const Files& f);
// RecompLauncher's setup step (ghostsquad --prepare): imports the game (and the Wii files, if a folder is given)
// unless already done, printing progress lines; returns the exit code (0 done or nothing to do).
int prepare(const std::string& chd, const std::string& pic, const std::string& wii_dir, bool save_settings);

// Optional: content from the player's own Ghost Squad for Wii (the Ninja and Paradise sets), imported from a folder
// the disc was extracted to with Dolphin (Properties > Filesystem > Extract Entire Disc; no disc image: those are
// encrypted, and no Nintendo key is shipped). The folder picked may be the extract itself, its DATA folder, or its
// files folder; sys/boot.bin must name the game (RGS...) and sys/main.dol is checked by SHA-1 (USA version known).
// Copied into work/wiidata (the mode sets of mdl/ tex/ snd/ and sys/main.dol), recorded in work/wiidata/import.txt.
namespace wii {
bool installed(std::string* what = nullptr);  // what: the version imported, region and disc id ("USA RGSE8P")
Progress& progress();
void start(const std::string& folder);
bool run(const std::string& folder);
}  // namespace wii

}  // namespace gsq::install
