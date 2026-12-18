#include "io/cards.h"

#include <algorithm>
#include <atomic>
#include <ctime>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <system_error>

#include "settings.h"

namespace vc3::io::cards {

namespace fs = std::filesystem;

namespace {

std::mutex g_m;

struct Slot {
    bool loaded = false;      // choice read (from the environment, or select())
    std::string choice;       // "" / "new" / file name
    std::string file;         // the card's file ("" none yet)
    std::vector<uint8_t> data;
};
Slot g_slot[2];

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
void put_be32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v >> 24); p[1] = uint8_t(v >> 16); p[2] = uint8_t(v >> 8); p[3] = uint8_t(v); }

// The card's number (header: block 6's low 28 bits, at +0x34).
uint32_t number_of(const std::vector<uint8_t>& d) { return d.size() >= 0x38 ? be32(&d[0x34]) & 0x0FFFFFFF : 0; }

// CRC-32 as the game computes it (fn 0xe2320: the usual one without the final inversion).
uint32_t crc(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFF;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = c & 1 ? (c >> 1) ^ 0xEDB88320 : c >> 1;
    }
    return c;
}
uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
void put_le32(uint8_t* p, uint32_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24); }

// The save record (two copies: 0x40 and 0x140, 0x100 bytes each, CRC at +0xFC; a CRC of both at 0x240) counts the
// games left on the card (+0x24, 100 on a new card; at 0 the arcade wants a new card). Here a card never runs out:
// at 10 or fewer it's back to 100 when it goes in the reader.
constexpr int kGames = 100, kGamesLow = 10;
bool top_up(std::vector<uint8_t>& d) {
    if (d.size() != kCardSize || std::memcmp(&d[0x40], "SBHU", 4) || le32(&d[0x40 + 0xFC]) != crc(&d[0x40], 0xFC)) return false;
    if (int(le32(&d[0x40 + 0x24])) > kGamesLow) return false;
    for (size_t r : {size_t(0x40), size_t(0x140)}) {
        if (r != 0x40) std::memcpy(&d[r], &d[0x40], 0x100);  // (the game keeps both the same)
        put_le32(&d[r + 0x24], kGames);
        put_le32(&d[r + 0xFC], crc(&d[r], 0xFC));
    }
    put_le32(&d[0x240], crc(&d[0x40], 0x200));
    return true;
}

std::vector<uint8_t> load_file(const fs::path& path) {
    std::vector<uint8_t> d;
    if (std::FILE* f = std::fopen(path.string().c_str(), "rb")) {
        d.resize(kCardSize);
        if (std::fread(d.data(), 1, d.size(), f) != d.size()) d.clear();
        std::fclose(f);
    }
    return d;
}

bool save_file(const fs::path& path, const std::vector<uint8_t>& d) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const fs::path tmp = path.string() + ".tmp";
    std::FILE* f = std::fopen(tmp.string().c_str(), "wb");
    if (!f) { std::fprintf(stderr, "[cards] can't write %s\n", tmp.filename().string().c_str()); return false; }
    const bool ok = std::fwrite(d.data(), 1, d.size(), f) == d.size();
    if (std::fclose(f) != 0 || !ok) return false;
    fs::rename(tmp, path, ec);
    if (ec) { fs::remove(path, ec); fs::rename(tmp, path, ec); }
    return !ec;
}

// Backups (the cards folder's "backup" folder): each card as it was before a session first changes it, and a deleted
// card. The newest kBackups per card are kept. A card from a backup: copy it back into the cards folder (any name
// ending in .bin) -- the launcher lists it again.
constexpr size_t kBackups = 10;
fs::path backup_dir() { return fs::path(folder()) / "backup"; }
void backup(const std::string& file, const std::vector<uint8_t>& d, const char* why) {
    if (d.size() != kCardSize) return;
    const std::string stem = fs::path(file).stem().string();
    char ts[32];
    const std::time_t t = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    std::strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", &tm);
    const fs::path to = backup_dir() / (stem + "." + ts + (why && *why ? std::string(".") + why : "") + ".bin");
    if (!save_file(to, d)) return;
    std::fprintf(stderr, "[cards] backup of %s%s%s\n", stem.c_str(), why && *why ? ": " : "", why ? why : "");
    // (keep the newest: names sort by time)
    std::vector<fs::path> old;
    std::error_code ec;
    for (fs::directory_iterator it(backup_dir(), ec), end; !ec && it != end; it.increment(ec)) {
        const std::string n = it->path().filename().string();
        if (n.size() > stem.size() + 1 && !n.compare(0, stem.size() + 1, stem + ".") && it->path().extension() == ".bin")
            old.push_back(it->path());
    }
    std::sort(old.begin(), old.end());
    for (size_t i = 0; i + kBackups < old.size(); ++i) fs::remove(old[i], ec);
}
// Once per card per session, before the session's first change to it.
void backup_once(const std::string& file, const std::vector<uint8_t>& d) {
    static std::set<std::string> done;
    if (file.empty() || !done.insert(file).second) return;
    backup(file, d, "");
}

// The player's name saved on the card ("" none yet): the save record (at 0x40, "SBHU") +0x30, up to 16 characters.
std::string name_of(const std::vector<uint8_t>& d) {
    if (d.size() < 0x80 || std::memcmp(&d[0x40], "SBHU", 4)) return "";
    std::string n;
    for (size_t i = 0x70; i < 0x80 && d[i]; ++i) n += d[i] >= 0x20 && d[i] < 0x7F ? char(d[i]) : '?';
    while (!n.empty() && n.back() == ' ') n.pop_back();
    return n;
}

std::string label_of(const std::vector<uint8_t>& d, const std::string& file) {
    const std::string name = name_of(d);
    const uint32_t n = number_of(d);
    if (!name.empty()) return name + " (card " + std::to_string(n) + ")";
    return n ? "Card " + std::to_string(n) : file;
}

// A blank card (what a new card from the cabinet's card dispenser holds) with the next free number.
std::vector<uint8_t> blank_card(uint32_t number) {
    std::vector<uint8_t> d(kCardSize, 0);
    put_be32(&d[0x20], 0x95713640);              // (the card type the game accepts: top 28 bits)
    put_be32(&d[0x24], 0);
    put_be32(&d[0x34], number & 0x0FFFFFFF);  // the card's number
    return d;                                  // (the save records all zero: a new card)
}

void ensure_loaded(int p) {
    Slot& s = g_slot[p];
    if (s.loaded) return;
    s.loaded = true;
    const char* e = std::getenv(p == 0 ? "GSQUAD_CARD_P1" : "GSQUAD_CARD_P2");
    s.choice = e ? e : "";
    s.file.clear();
    s.data.clear();
    if (!s.choice.empty() && s.choice != "new") {
        s.data = load_file(fs::path(folder()) / s.choice);
        if (s.data.size() == kCardSize) {
            s.file = s.choice;
            if (top_up(s.data)) backup_once(s.file, load_file(fs::path(folder()) / s.file)), save_file(fs::path(folder()) / s.file, s.data);
        }
        else {
            std::fprintf(stderr, "[cards] player %d: card %s not found\n", p + 1, s.choice.c_str());
            s.data.clear();
        }
    }
}

// "new": make the card (the next number after the highest in the folder) and make it the player's setting.
void make_new(int p) {
    Slot& s = g_slot[p];
    uint32_t next = 1000;
    for (const auto& c : list()) next = std::max(next, number_of(load_file(fs::path(folder()) / c.file)) + 1);
    s.data = blank_card(next);
    s.file = "card-" + std::to_string(next) + ".bin";
    if (!save_file(fs::path(folder()) / s.file, s.data)) { s.data.clear(); s.file.clear(); return; }
    std::fprintf(stderr, "[cards] player %d: new card %u\n", p + 1, next);
    s.choice = s.file;
    settings::set(p == 0 ? "card_p1" : "card_p2", s.file);
    settings::save();
}

}  // namespace

std::string folder() {
    const char* e = std::getenv("GSQUAD_CARDS_DIR");
    return e && *e ? e : "work/cards";
}

bool remove(const std::string& file) {
    // (only a plain file name in the cards folder)
    if (file.empty() || file == "new" || file.find_first_of("/\\") != std::string::npos || file == "." || file == "..")
        return false;
    // (a copy stays in the backup folder)
    const auto d = load_file(fs::path(folder()) / file);
    if (d.size() == kCardSize) backup(file, d, "deleted");
    std::error_code ec;
    return fs::remove(fs::path(folder()) / file, ec) && !ec;
}

std::vector<Info> list() {
    std::vector<std::pair<uint32_t, Info>> v;
    std::error_code ec;
    for (fs::directory_iterator it(folder(), ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_regular_file(ec) || it->path().extension() != ".bin") continue;
        const auto d = load_file(it->path());
        if (d.size() != kCardSize) continue;
        const std::string file = it->path().filename().string();
        v.push_back({number_of(d), {file, label_of(d, file)}});
    }
    // (by number: the order they were made)
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    std::vector<Info> out;
    for (auto& e : v) out.push_back(std::move(e.second));
    return out;
}

std::string label(const std::string& value) {
    if (value.empty()) return "None";
    if (value == "new") return "New card";
    const auto d = load_file(fs::path(folder()) / value);
    return d.size() == kCardSize ? label_of(d, value) : value + " (missing)";
}

std::string selected(int p) {
    std::lock_guard lk(g_m);
    ensure_loaded(p & 1);
    return g_slot[p & 1].choice;
}

void select(int p, const std::string& value) {
    end_of_game(p);  // (a card chosen: it's in when the game asks)
    std::lock_guard lk(g_m);
    Slot& s = g_slot[p & 1];
    s.loaded = true;
    s.choice = value;
    s.file.clear();
    s.data.clear();
    if (!value.empty() && value != "new") {
        s.data = load_file(fs::path(folder()) / value);
        if (s.data.size() == kCardSize) {
            s.file = value;
            if (top_up(s.data)) backup_once(s.file, load_file(fs::path(folder()) / s.file)), save_file(fs::path(folder()) / s.file, s.data);
        }
        else s.data.clear();
    }
}

// Slot state (the game thread): open now, and whether the player took the card out (the game let go of it: "Remove
// card", or after saving at the end) -- out then until end_of_game() / select().
std::atomic<bool> g_slot_open[2] = {false, false}, g_taken_out[2] = {false, false};
void set_slot_open(int p, bool open) {
    p &= 1;
    if (open == g_slot_open[p].exchange(open, std::memory_order_relaxed)) return;
    if (std::getenv("GSQUAD_TRACE_USB")) std::fprintf(stderr, "[cards] player %d: slot %s\n", p + 1, open ? "open" : "closed");
}
void take_out(int p) {
    if (!g_taken_out[p & 1].exchange(true) && std::getenv("GSQUAD_TRACE_USB"))
        std::fprintf(stderr, "[cards] player %d: card taken out\n", (p & 1) + 1);
}
void end_of_game(int p) { g_taken_out[p & 1] = false; }
bool in_reader(int p) {
    return g_slot_open[p & 1].load(std::memory_order_relaxed) && !g_taken_out[p & 1].load(std::memory_order_relaxed) && present(p);
}

bool present(int p) {
    std::lock_guard lk(g_m);
    p &= 1;
    ensure_loaded(p);
    if (g_slot[p].choice == "new" && g_slot[p].data.empty()) make_new(p);
    return g_slot[p].data.size() == kCardSize;
}

void serial(int p, uint8_t out[8]) {
    std::lock_guard lk(g_m);
    const Slot& s = g_slot[p & 1];
    // (made up from the card's number: the same card always has the same serial)
    const uint32_t n = number_of(s.data);
    const uint8_t v[8] = {0x01, 0x2E, 0x53, 0x47, uint8_t(n >> 24), uint8_t(n >> 16), uint8_t(n >> 8), uint8_t(n)};
    std::memcpy(out, v, 8);
}

bool read(int p, size_t block, size_t count, uint8_t* out) {
    std::lock_guard lk(g_m);
    const Slot& s = g_slot[p & 1];
    if (s.data.size() != kCardSize || block + count > kBlocks) return false;
    std::memcpy(out, &s.data[block * kBlockSize], count * kBlockSize);
    return true;
}

bool write(int p, size_t block, size_t count, const uint8_t* data) {
    std::lock_guard lk(g_m);
    Slot& s = g_slot[p & 1];
    if (s.data.size() != kCardSize || block + count > kBlocks) return false;
    if (!std::memcmp(&s.data[block * kBlockSize], data, count * kBlockSize)) return true;  // (unchanged)
    backup_once(s.file, s.data);
    std::memcpy(&s.data[block * kBlockSize], data, count * kBlockSize);
    return s.file.empty() || save_file(fs::path(folder()) / s.file, s.data);
}

}  // namespace vc3::io::cards
