#include "platform.h"
#include "install.h"
#include "i18n.h"
#include "privacy.h"
#include "settings.h"

#include <SDL3/SDL.h>
#include <libchdr/chd.h>
#include <miniz.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace gsq::install {
namespace {
// Picked paths are UTF-8 (file dialog, launcher); a std::string path would be read in the ANSI
// code page on Windows and fail for names outside it, so convert explicitly.
fs::path u8path(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
std::string u8str(const fs::path& p) { const std::u8string u = p.u8string(); return {u.begin(), u.end()}; }
std::string file_name(const std::string& p) { return u8str(u8path(p).filename()); }

using u8 = uint8_t;
using u32 = uint32_t;
using u64 = uint64_t;

// Known-good SHA-1s.
constexpr const char* kPicSha1 = "eaa6663cfc49a7bda0ee60844f9d710c99a2b48a";  // 317-0398-com.pic
constexpr const char* kChdSha1 = "d14adac9cdfd8095362fa9600c50bf038d4e5a99";  // gdx-0012a (CHD data SHA-1)
constexpr const char* kXbeSha1 = "0359561d1f4a1638e52c0dd10a03651c8ad39782";  // vsg.xbe (the recompiled one)
constexpr const char* kXbeName = "vsg.xbe";
constexpr const char* kPicName = "317-0398-com.pic";
constexpr const char* kChdName = "gdx-0012a.chd";
constexpr const char* kZipName = "ghostsqu.zip";

Progress g_progress;
// prepare(): each step also printed as a progress line for RecompLauncher ("progress 0.42 Text"), its fraction mapped
// into [g_line_from, g_line_from + g_line_span] of the whole setup step.
bool g_lines = false;
float g_line_from = 0, g_line_span = 1;
void progress_line(const std::string& m, float frac) {
    if (!g_lines || frac < 0) return;
    std::printf("progress %.3f %s\n", double(g_line_from + g_line_span * std::clamp(frac, 0.0f, 1.0f)), privacy::scrub(m).c_str());
    std::fflush(stdout);
}
int g_bad = 0;  // which of the player's files the last failure was about: 1 the PIC (zip), 2 the CHD (0: neither)

void set_status(const std::string& m, float frac = -1) {
    std::lock_guard lk(g_progress.m);
    g_progress.message = m;
    if (frac >= 0) g_progress.fraction = frac;
    std::fprintf(stderr, "[install] %s\n", privacy::scrub(m).c_str());
    progress_line(m, frac);
}

// ---------------------------------------------------------------- SHA-1
struct Sha1 {
    u32 h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    u8 buf[64];
    size_t n = 0;
    u64 total = 0;
    static u32 rol(u32 x, int s) { return (x << s) | (x >> (32 - s)); }
    void block(const u8* p) {
        u32 w[80];
        for (int i = 0; i < 16; ++i) w[i] = u32(p[4 * i]) << 24 | u32(p[4 * i + 1]) << 16 | u32(p[4 * i + 2]) << 8 | p[4 * i + 3];
        for (int i = 16; i < 80; ++i) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        u32 a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            u32 f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            const u32 t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    void update(const void* data, size_t len) {
        const u8* p = static_cast<const u8*>(data);
        total += len;
        while (len) {
            const size_t k = std::min(len, 64 - n);
            std::memcpy(buf + n, p, k);
            n += k; p += k; len -= k;
            if (n == 64) { block(buf); n = 0; }
        }
    }
    std::string hex() {
        const u64 bits = total * 8;
        const u8 pad = 0x80;
        update(&pad, 1);
        const u8 z = 0;
        while (n != 56) update(&z, 1);
        u8 lenb[8];
        for (int i = 0; i < 8; ++i) lenb[i] = u8(bits >> (56 - 8 * i));
        update(lenb, 8);
        char out[41];
        for (int i = 0; i < 5; ++i) std::snprintf(out + 8 * i, 9, "%08x", h[i]);
        return out;
    }
};
std::string sha1_of(const void* p, size_t n) { Sha1 s; s.update(p, n); return s.hex(); }
std::string sha1_file(const std::string& path) {
    std::ifstream f(u8path(path), std::ios::binary);
    if (!f) return "";
    Sha1 s;
    std::vector<char> buf(1 << 20);
    while (f) {
        f.read(buf.data(), std::streamsize(buf.size()));
        s.update(buf.data(), size_t(f.gcount()));
    }
    return s.hex();
}

// ---------------------------------------------------------------- DES (decrypt)
// Table-driven: IP/FP through per-byte lookup tables, rounds through combined S+P tables.
constexpr u8 kIP[64] = {58, 50, 42, 34, 26, 18, 10, 2, 60, 52, 44, 36, 28, 20, 12, 4, 62, 54, 46, 38, 30, 22,
                        14, 6, 64, 56, 48, 40, 32, 24, 16, 8, 57, 49, 41, 33, 25, 17, 9, 1, 59, 51, 43, 35,
                        27, 19, 11, 3, 61, 53, 45, 37, 29, 21, 13, 5, 63, 55, 47, 39, 31, 23, 15, 7};
constexpr u8 kFP[64] = {40, 8, 48, 16, 56, 24, 64, 32, 39, 7, 47, 15, 55, 23, 63, 31, 38, 6, 46, 14, 54, 22,
                        62, 30, 37, 5, 45, 13, 53, 21, 61, 29, 36, 4, 44, 12, 52, 20, 60, 28, 35, 3, 43, 11,
                        51, 19, 59, 27, 34, 2, 42, 10, 50, 18, 58, 26, 33, 1, 41, 9, 49, 17, 57, 25};
constexpr u8 kP[32] = {16, 7, 20, 21, 29, 12, 28, 17, 1, 15, 23, 26, 5, 18, 31, 10,
                       2, 8, 24, 14, 32, 27, 3, 9, 19, 13, 30, 6, 22, 11, 4, 25};
constexpr u8 kPC1[56] = {57, 49, 41, 33, 25, 17, 9, 1, 58, 50, 42, 34, 26, 18, 10, 2, 59, 51, 43, 35, 27,
                         19, 11, 3, 60, 52, 44, 36, 63, 55, 47, 39, 31, 23, 15, 7, 62, 54, 46, 38, 30, 22,
                         14, 6, 61, 53, 45, 37, 29, 21, 13, 5, 28, 20, 12, 4};
constexpr u8 kPC2[48] = {14, 17, 11, 24, 1, 5, 3, 28, 15, 6, 21, 10, 23, 19, 12, 4, 26, 8, 16, 7, 27, 20, 13, 2,
                         41, 52, 31, 37, 47, 55, 30, 40, 51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32};
constexpr u8 kShifts[16] = {1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1};
constexpr u8 kS[8][64] = {
    {14, 4, 13, 1, 2, 15, 11, 8, 3, 10, 6, 12, 5, 9, 0, 7, 0, 15, 7, 4, 14, 2, 13, 1, 10, 6, 12, 11, 9, 5, 3, 8,
     4, 1, 14, 8, 13, 6, 2, 11, 15, 12, 9, 7, 3, 10, 5, 0, 15, 12, 8, 2, 4, 9, 1, 7, 5, 11, 3, 14, 10, 0, 6, 13},
    {15, 1, 8, 14, 6, 11, 3, 4, 9, 7, 2, 13, 12, 0, 5, 10, 3, 13, 4, 7, 15, 2, 8, 14, 12, 0, 1, 10, 6, 9, 11, 5,
     0, 14, 7, 11, 10, 4, 13, 1, 5, 8, 12, 6, 9, 3, 2, 15, 13, 8, 10, 1, 3, 15, 4, 2, 11, 6, 7, 12, 0, 5, 14, 9},
    {10, 0, 9, 14, 6, 3, 15, 5, 1, 13, 12, 7, 11, 4, 2, 8, 13, 7, 0, 9, 3, 4, 6, 10, 2, 8, 5, 14, 12, 11, 15, 1,
     13, 6, 4, 9, 8, 15, 3, 0, 11, 1, 2, 12, 5, 10, 14, 7, 1, 10, 13, 0, 6, 9, 8, 7, 4, 15, 14, 3, 11, 5, 2, 12},
    {7, 13, 14, 3, 0, 6, 9, 10, 1, 2, 8, 5, 11, 12, 4, 15, 13, 8, 11, 5, 6, 15, 0, 3, 4, 7, 2, 12, 1, 10, 14, 9,
     10, 6, 9, 0, 12, 11, 7, 13, 15, 1, 3, 14, 5, 2, 8, 4, 3, 15, 0, 6, 10, 1, 13, 8, 9, 4, 5, 11, 12, 7, 2, 14},
    {2, 12, 4, 1, 7, 10, 11, 6, 8, 5, 3, 15, 13, 0, 14, 9, 14, 11, 2, 12, 4, 7, 13, 1, 5, 0, 15, 10, 3, 9, 8, 6,
     4, 2, 1, 11, 10, 13, 7, 8, 15, 9, 12, 5, 6, 3, 0, 14, 11, 8, 12, 7, 1, 14, 2, 13, 6, 15, 0, 9, 10, 4, 5, 3},
    {12, 1, 10, 15, 9, 2, 6, 8, 0, 13, 3, 4, 14, 7, 5, 11, 10, 15, 4, 2, 7, 12, 9, 5, 6, 1, 13, 14, 0, 11, 3, 8,
     9, 14, 15, 5, 2, 8, 12, 3, 7, 0, 4, 10, 1, 13, 11, 6, 4, 3, 2, 12, 9, 5, 15, 10, 11, 14, 1, 7, 6, 0, 8, 13},
    {4, 11, 2, 14, 15, 0, 8, 13, 3, 12, 9, 7, 5, 10, 6, 1, 13, 0, 11, 7, 4, 9, 1, 10, 14, 3, 5, 12, 2, 15, 8, 6,
     1, 4, 11, 13, 12, 3, 7, 14, 10, 15, 6, 8, 0, 5, 9, 2, 6, 11, 13, 8, 1, 4, 10, 7, 9, 5, 0, 15, 14, 2, 3, 12},
    {13, 2, 8, 4, 6, 15, 11, 1, 10, 9, 3, 14, 5, 0, 12, 7, 1, 15, 13, 8, 10, 3, 7, 4, 12, 5, 6, 11, 0, 14, 9, 2,
     7, 11, 4, 1, 9, 12, 14, 2, 0, 6, 10, 13, 15, 3, 5, 8, 2, 1, 14, 7, 4, 10, 8, 13, 15, 12, 9, 0, 3, 5, 6, 11}};

// out bit i (MSB first, of n) = in bit table[i] (1-based, MSB first, of in_bits)
u64 permute(u64 in, const u8* table, int n, int in_bits) {
    u64 out = 0;
    for (int i = 0; i < n; ++i) out = (out << 1) | ((in >> (in_bits - table[i])) & 1);
    return out;
}

struct Des {
    u64 ip[8][256], fp[8][256];
    u32 sp[8][64];
    u64 sub[16];  // 48-bit round keys
    explicit Des(const u8 key[8]) {
        for (int b = 0; b < 8; ++b)
            for (int v = 0; v < 256; ++v) {
                const u64 in = u64(v) << (56 - 8 * b);
                ip[b][v] = permute(in, kIP, 64, 64);
                fp[b][v] = permute(in, kFP, 64, 64);
            }
        for (int j = 0; j < 8; ++j)
            for (int v = 0; v < 64; ++v) {
                const int row = ((v >> 4) & 2) | (v & 1), col = (v >> 1) & 15;
                sp[j][v] = u32(permute(u64(kS[j][row * 16 + col]) << (28 - 4 * j), kP, 32, 32));
            }
        u64 k = 0;
        for (int i = 0; i < 8; ++i) k = (k << 8) | key[i];
        const u64 cd = permute(k, kPC1, 56, 64);
        u32 c = u32(cd >> 28) & 0xFFFFFFF, d = u32(cd) & 0xFFFFFFF;
        for (int r = 0; r < 16; ++r) {
            for (int s = 0; s < kShifts[r]; ++s) {
                c = ((c << 1) | (c >> 27)) & 0xFFFFFFF;
                d = ((d << 1) | (d >> 27)) & 0xFFFFFFF;
            }
            sub[r] = permute((u64(c) << 28) | d, kPC2, 48, 56);
        }
    }
    u64 perm(const u64 (&t)[8][256], u64 x) const {
        u64 o = 0;
        for (int b = 0; b < 8; ++b) o |= t[b][(x >> (56 - 8 * b)) & 0xFF];
        return o;
    }
    u32 f(u32 r, u64 k) const {
        const u32 rr = (r >> 1) | (r << 31);
        const u64 x = (u64(rr) << 32) | rr;
        u32 out = 0;
        for (int j = 0; j < 8; ++j) out |= sp[j][((x >> (58 - 4 * j)) ^ (k >> (42 - 6 * j))) & 0x3F];
        return out;
    }
    u64 crypt(u64 block, bool decrypt) const {
        const u64 t = perm(ip, block);
        u32 l = u32(t >> 32), r = u32(t);
        for (int i = 0; i < 16; ++i) {
            const u32 nl = r;
            r = l ^ f(r, sub[decrypt ? 15 - i : i]);
            l = nl;
        }
        return perm(fp, (u64(r) << 32) | l);
    }
};

// ---------------------------------------------------------------- zip / PIC
bool read_pic(const std::string& path, std::vector<u8>& out, std::string& err) {
    std::string low = path;
    std::transform(low.begin(), low.end(), low.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    if (low.size() >= 4 && low.substr(low.size() - 4) == ".pic") {
        std::ifstream f(u8path(path), std::ios::binary);
        out.assign(std::istreambuf_iterator<char>(f), {});
        return !out.empty() || (err = "can't read " + file_name(path), false);
    }
    mz_zip_archive z{};
    if (!mz_zip_reader_init_file(&z, path.c_str(), 0)) {  // (miniz opens UTF-8 paths itself)
        err = mz_zip_get_last_error(&z) == MZ_ZIP_FILE_OPEN_FAILED
                  ? "can't open " + file_name(path)
                  : file_name(path) + " is not a zip file (7z isn't supported: repack it as zip)";
        return false;
    }
    bool ok = false;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&z); ++i) {
        char name[512];
        mz_zip_reader_get_filename(&z, i, name, sizeof name);
        std::string n = name;
        std::transform(n.begin(), n.end(), n.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        if (n.size() < std::strlen(kPicName) || n.substr(n.size() - std::strlen(kPicName)) != kPicName) continue;
        size_t size = 0;
        if (void* p = mz_zip_reader_extract_to_heap(&z, i, &size, 0)) {
            out.assign(static_cast<u8*>(p), static_cast<u8*>(p) + size);
            mz_free(p);
            ok = true;
        }
        break;
    }
    mz_zip_reader_end(&z);
    if (!ok) err = file_name(path) + " doesn't contain " + kPicName + " (the ghostsqu set from MAME)";
    return ok;
}

// ---------------------------------------------------------------- CHD / GD-ROM
struct Disc {
    chd_file* chd = nullptr;
    u32 hunk_bytes = 0, frames_per_hunk = 0;
    u32 hd_chd_frame = 0;  // CHD frame of the high-density area's first sector
    u32 hd_lba = 45000;    // its disc LBA
    std::vector<u8> hunk;
    u32 cur_hunk = ~0u;
    std::FILE* file = nullptr;  // (Windows: opened here, libchdr's fopen can't take UTF-8 paths)
    ~Disc() {
        if (chd) chd_close(chd);
        if (file) std::fclose(file);
    }
    // 2048 user bytes of the Mode 1 sector at disc LBA `lba` (high-density area).
    bool sector(u32 lba, u8* out) {
        const u32 frame = hd_chd_frame + (lba - hd_lba);
        const u32 h = frame / frames_per_hunk;
        if (h != cur_hunk) {
            if (chd_read(chd, h, hunk.data()) != CHDERR_NONE) return false;
            cur_hunk = h;
        }
        std::memcpy(out, hunk.data() + (frame % frames_per_hunk) * 2448 + 16, 2048);
        return true;
    }
    bool read(u32 lba, u64 offset, u64 len, u8* out) {
        u8 sec[2048];
        while (len) {
            const u32 s = u32(offset / 2048), o = u32(offset % 2048);
            if (!sector(lba + s, sec)) return false;
            const u64 n = std::min<u64>(len, 2048 - o);
            std::memcpy(out, sec + o, n);
            out += n; offset += n; len -= n;
        }
        return true;
    }
};

bool open_disc(const std::string& path, Disc& d, std::string& err) {
#ifdef _WIN32
    d.file = _wfopen(u8path(path).c_str(), L"rb");
    const chd_error e = d.file ? chd_open_file(d.file, CHD_OPEN_READ, nullptr, &d.chd) : CHDERR_FILE_NOT_FOUND;
#else
    const chd_error e = chd_open(path.c_str(), CHD_OPEN_READ, nullptr, &d.chd);
#endif
    if (e != CHDERR_NONE) {
        if (e == CHDERR_FILE_NOT_FOUND) {
            err = "can't open " + file_name(path);
            return false;
        }
        err = "can't open " + file_name(path) + " as a CHD (" + chd_error_string(e) + ")";
        return false;
    }
    const chd_header* h = chd_get_header(d.chd);
    char sha[41];
    for (int i = 0; i < 20; ++i) std::snprintf(sha + 2 * i, 3, "%02x", h->sha1[i]);
    if (std::string(sha) != kChdSha1) {
        err = file_name(path) + ": SHA-1 " + sha + " is not the Ghost Squad GD-ROM (gdx-0012a, expected " + kChdSha1 + ")";
        return false;
    }
    d.hunk_bytes = h->hunkbytes;
    d.frames_per_hunk = h->hunkbytes / 2448;
    d.hunk.resize(h->hunkbytes);
    // GD-ROM track table: tracks are stored one after another, each padded to 4 frames; the
    // high-density area is the last data track and starts at LBA 45000.
    u32 chd_frame = 0, hd = ~0u;
    for (u32 i = 0;; ++i) {
        char meta[256] = {};
        u32 len = 0, tag = 0;
        u8 flags = 0;
        if (chd_get_metadata(d.chd, GDROM_TRACK_METADATA_TAG, i, meta, sizeof meta - 1, &len, &tag, &flags) != CHDERR_NONE) break;
        int track = 0, frames = 0;
        char type[32] = {};
        std::sscanf(meta, "TRACK:%d TYPE:%31s", &track, type);
        if (const char* f = std::strstr(meta, "FRAMES:")) frames = std::atoi(f + 7);
        if (std::strcmp(type, "AUDIO")) hd = chd_frame;  // data track (the last one wins)
        chd_frame += u32((frames + 3) & ~3);
    }
    if (hd == ~0u) {
        err = file_name(path) + ": no GD-ROM track table";
        return false;
    }
    d.hd_chd_frame = hd;
    u8 pvd[2048];
    if (!d.sector(d.hd_lba + 16, pvd) || std::memcmp(pvd + 1, "CD001", 5)) {
        err = file_name(path) + ": no ISO 9660 volume in the high-density area";
        return false;
    }
    return true;
}

struct IsoFile { u32 lba, size; };
std::map<std::string, IsoFile> iso_root(Disc& d) {
    std::map<std::string, IsoFile> files;
    u8 pvd[2048] = {};
    d.sector(d.hd_lba + 16, pvd);
    u32 root_lba, root_size;
    std::memcpy(&root_lba, pvd + 158, 4);
    std::memcpy(&root_size, pvd + 166, 4);
    std::vector<u8> dir(root_size);
    d.read(root_lba, 0, root_size, dir.data());
    for (size_t o = 0; o < dir.size();) {
        const u8 len = dir[o];
        if (!len) { o = (o / 2048 + 1) * 2048; continue; }
        IsoFile f;
        std::memcpy(&f.lba, &dir[o + 2], 4);
        std::memcpy(&f.size, &dir[o + 10], 4);
        std::string name(reinterpret_cast<const char*>(&dir[o + 33]), dir[o + 32]);
        name = name.substr(0, name.find(';'));
        if (name.size() > 1 || (name[0] != 0 && name[0] != 1)) files[name] = f;
        o += len;
    }
    return files;
}

// ---------------------------------------------------------------- FATX
struct Fatx {
    std::ifstream f;
    u64 size = 0, cluster = 0, fat_off = 0x1000, data_off = 0;
    u32 root = 0, entry = 2, eoc = 0;
    std::vector<u8> fat;
    bool open(const std::string& path) {
        f.open(path, std::ios::binary);
        if (!f) return false;
        f.seekg(0, std::ios::end);
        size = u64(f.tellg());
        u8 sb[16];
        f.seekg(0);
        f.read(reinterpret_cast<char*>(sb), 16);
        if (std::memcmp(sb, "FATX", 4)) return false;
        u32 spc;
        std::memcpy(&spc, sb + 8, 4);
        std::memcpy(&root, sb + 12, 4);
        cluster = u64(spc) * 512;
        // The FAT is sized for the nominal partition, not the image: probe sizes.
        std::vector<u64> cand = {size};
        for (int b = 20; b < 34; ++b) if ((1ull << b) >= size) cand.push_back(1ull << b);
        for (u64 part : cand) {
            const u64 n = part / cluster;
            entry = n < 0xFFF0 ? 2 : 4;
            eoc = entry == 2 ? 0xFFF8 : 0xFFFFFFF8;
            const u64 fat_bytes = (n * entry + 0xFFF) & ~u64(0xFFF);
            data_off = 0x1000 + fat_bytes;
            u8 d[44];
            f.seekg(std::streamoff(data_off + (root - 1) * cluster));
            f.read(reinterpret_cast<char*>(d), 44);
            const u8 nl = d[0], attr = d[1];
            bool ok = nl > 0 && nl <= 42 && (attr == 0 || attr == 1 || attr == 2 || attr == 0x10 || attr == 0x20);
            for (int i = 0; ok && i < nl; ++i) ok = d[2 + i] >= 0x20 && d[2 + i] < 0x7F;
            if (ok) {
                fat.resize(fat_bytes);
                f.seekg(0x1000);
                f.read(reinterpret_cast<char*>(fat.data()), std::streamsize(fat_bytes));
                return true;
            }
        }
        return false;
    }
    u32 next(u32 c) const {
        if (u64(c) * entry + entry > fat.size()) return eoc;
        if (entry == 2) { uint16_t v; std::memcpy(&v, &fat[c * 2], 2); return v; }
        u32 v; std::memcpy(&v, &fat[u64(c) * 4], 4); return v;
    }
    std::vector<u32> chain(u32 c) const {
        std::vector<u32> out;
        while (c > 0 && c < eoc && out.size() < 1000000) { out.push_back(c); c = next(c); }
        return out;
    }
    std::vector<u8> read(u32 first, u64 len) {
        std::vector<u8> out;
        for (u32 c : chain(first)) {
            const size_t at = out.size();
            out.resize(at + cluster);
            f.seekg(std::streamoff(data_off + (c - 1) * cluster));
            f.read(reinterpret_cast<char*>(out.data() + at), std::streamsize(cluster));
            if (len && out.size() >= len) break;
        }
        if (len) out.resize(std::min<u64>(out.size(), len));
        return out;
    }
    // Writes the directory tree under `dst`; counts bytes for progress.
    bool extract(u32 dir, const fs::path& dst, u64& done) {
        const std::vector<u8> raw = read(dir, 0);
        for (size_t o = 0; o + 64 <= raw.size(); o += 64) {
            const u8 nl = raw[o], attr = raw[o + 1];
            if (nl == 0x00 || nl == 0xFF) break;
            if (nl == 0xE5 || nl > 42) continue;
            const std::string name(reinterpret_cast<const char*>(&raw[o + 2]), nl);
            u32 first, size;
            std::memcpy(&first, &raw[o + 0x2C], 4);
            std::memcpy(&size, &raw[o + 0x30], 4);
            const fs::path p = dst / name;
            if (attr & 0x10) {
                fs::create_directories(p);
                if (!extract(first, p, done)) return false;
            } else {
                const std::vector<u8> data = read(first, size);
                std::ofstream out(p, std::ios::binary);
                out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
                if (!out) return false;
                done += size;
            }
        }
        return true;
    }
};

bool fail(const std::string& m) {
    set_status(m);
    g_progress.state = 3;
    return false;
}

std::string data_root() { return fs::current_path().string(); }  // main() picks it (work/ lives here)

fs::path exe_dir() { return platform::program_dir(); }  // (beside the .AppImage on Linux)

}  // namespace

Progress& progress() { return g_progress; }

std::string location() {
    if (const fs::path rl = platform::recomplauncher_data(); !rl.empty()) return u8str(rl);  // (RecompLauncher's data folder)
    const std::string s = settings::get("install_dir");
    return s.empty() ? default_location() : s;
}
std::string program_dir() { return u8str(exe_dir()); }

std::string g_default_loc;
void set_default_location(const std::string& dir) { g_default_loc = dir; }
std::string default_location() {
    if (!g_default_loc.empty()) return g_default_loc;
    return platform::user_data_dir().string();
}
std::string location();
bool use_location(const std::string& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    fs::current_path(dir, ec);
    if (ec) std::fprintf(stderr, "[install] can't use %s: %s\n", privacy::short_path(dir).c_str(), ec.message().c_str());
    return !ec;
}

Files find() {
    Files out;
    // Beside the program (the .AppImage file, or the executable) first. A roms folder there
    // (older versions made one) and the data folder (a project tree's ghostsqu/) are only looked
    // in; nothing is created.
    const fs::path exe = exe_dir();
    const std::vector<fs::path> dirs = {exe, exe / "roms", exe / "roms" / "ghostsqu", fs::path(data_root()) / "roms",
                                        fs::path(data_root()), fs::path(data_root()) / "ghostsqu"};
    for (const auto& d : dirs) {
        std::error_code ec;
        if (out.pic.empty()) {
            if (fs::exists(d / kZipName, ec)) out.pic = u8str(d / kZipName);
            else if (fs::exists(d / kPicName, ec)) out.pic = u8str(d / kPicName);
        }
        if (out.chd.empty() && fs::exists(d / kChdName, ec)) out.chd = u8str(d / kChdName);
    }
    return out;
}

bool installed(std::string* problem) {
    const std::string xbe = std::string("work/fs/") + kXbeName;
    if (!fs::exists(xbe)) {
        if (problem) *problem = "Game files not installed";
        return false;
    }
    // Hash once per file change (the launcher asks every frame).
    static std::string cached, cached_path;
    static fs::file_time_type cached_time{};
    std::error_code ec;
    const auto t = fs::last_write_time(xbe, ec);
    const std::string abs = fs::absolute(xbe, ec).string();
    if (cached.empty() || t != cached_time || abs != cached_path) {
        cached = sha1_file(xbe);
        cached_time = t;
        cached_path = abs;
    }
    if (*kXbeSha1 && cached != kXbeSha1) {
        if (problem) *problem = std::string("work/fs/") + kXbeName + " is a different version than this build was made from";
        return false;
    }
    return true;
}

bool run(const Files& files) {
    g_progress.state = 1;
    g_progress.fraction = 0;
    // DES self-test (FIPS 46 example).
    {
        const u8 k[8] = {0x13, 0x34, 0x57, 0x79, 0x9B, 0xBC, 0xDF, 0xF1};
        const Des t(k);
        if (t.crypt(0x85E813540F0AB405ull, true) != 0x0123456789ABCDEFull) return fail("internal error: DES self-test failed");
    }
    // 1. PIC data
    set_status(TR("Checking ") + file_name(files.pic), 0.0f);
    std::vector<u8> pic;
    std::string err;
    g_bad = 1;
    if (!read_pic(files.pic, pic, err)) return fail(err);
    if (const std::string s = sha1_of(pic.data(), pic.size()); s != kPicSha1)
        return fail(std::string(kPicName) + " has SHA-1 " + s + ", expected " + kPicSha1 + " (wrong or bad dump)");
    g_bad = 0;
    // 2. Disc
    set_status(TR("Checking ") + file_name(files.chd), 0.01f);
    Disc disc;
    g_bad = 2;
    if (!open_disc(files.chd, disc, err)) return fail(err);
    g_bad = 0;
    auto iso = iso_root(disc);
    // The PIC program answers queries from retlw tables: "addwf PCL" (0x0782), "retlw '<tag>'", then 7
    // "retlw <byte>". Record '5' names the key file; the DES key = reverse(record '3' + record '4'[0]).
    u8 rec[10][7] = {};
    bool have[10] = {};
    for (size_t o = 0; o + 18 <= pic.size(); o += 2)
        if (pic[o] == 0x82 && pic[o + 1] == 0x07 && pic[o + 3] == 0x34 && pic[o + 2] >= '0' && pic[o + 2] <= '9') {
            const int t = pic[o + 2] - '0';
            for (int i = 0; i < 7; ++i) rec[t][i] = pic[o + 4 + 2 * i];
            have[t] = true;
        }
    if (!have[3] || !have[4] || !have[5]) return g_bad = 1, fail(std::string(kPicName) + ": no key records found");
    const std::string key_file(reinterpret_cast<const char*>(rec[5]), strnlen(reinterpret_cast<const char*>(rec[5]), 7));
    u8 key[8];
    {
        u8 k2[8];
        std::memcpy(k2, rec[3], 7);
        k2[7] = rec[4][0];
        for (int i = 0; i < 8; ++i) key[i] = k2[7 - i];
    }
    std::fprintf(stderr, "[install] key file %s\n", key_file.c_str());
    if (!iso.count(key_file)) return fail("the disc has no key file " + key_file);
    std::vector<u8> kf(iso[key_file].size);
    disc.read(iso[key_file].lba, 0, kf.size(), kf.data());
    const std::string game_file(reinterpret_cast<const char*>(&kf[0xC0]), strnlen(reinterpret_cast<const char*>(&kf[0xC0]), 32));
    if (!iso.count(game_file)) return fail("the disc has no game file " + game_file);
    // 3. Decrypt the game image (DES-ECB on byte-reversed 8-byte blocks)
    fs::create_directories("work");
    const std::string img = "work/game.img.new";
    {
        std::ofstream out(img, std::ios::binary);
        if (!out) return fail("can't write " + img);
        const Des des(key);
        const IsoFile gf = iso[game_file];
        constexpr u64 kChunk = 4 << 20;
        std::vector<u8> buf(kChunk);
        for (u64 off = 0; off < gf.size; off += kChunk) {
            const u64 n = std::min<u64>(kChunk, gf.size - off);
            if (!disc.read(gf.lba, off, n, buf.data())) return fail("read error in " + file_name(files.chd));
            for (u64 i = 0; i + 8 <= n; i += 8) {
                u64 v = 0;
                for (int b = 0; b < 8; ++b) v |= u64(buf[i + b]) << (8 * b);  // little-endian block
                v = des.crypt(v, true);
                for (int b = 0; b < 8; ++b) buf[i + b] = u8(v >> (8 * b));
            }
            out.write(reinterpret_cast<const char*>(buf.data()), std::streamsize(n));
            set_status(TR("Building the game (") + std::to_string((off + n) * 100 / gf.size) + "%)",
                       0.02f + 0.68f * float(off + n) / float(gf.size));
        }
        if (!out) return fail("write error: " + img);
    }
    // 4. Unpack FATX into work/fs.new, check the executable, swap in
    set_status(TR("Unpacking files"), 0.7f);
    const fs::path tmp = "work/fs.new";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp);
    {
        Fatx fx;
        if (!fx.open(img)) return fail("the built game image isn't readable (are these the right files?)");
        u64 done = 0;
        if (!fx.extract(fx.root, tmp, done)) return fail("couldn't write the game files (disk full or no permission?)");
    }
    set_status(TR("Verifying"), 0.97f);
    {
        const std::string s = sha1_file((tmp / kXbeName).string());
        std::fprintf(stderr, "[install] %s SHA-1 %s\n", kXbeName, s.c_str());
        if (*kXbeSha1 && s != kXbeSha1)
            return fail(std::string("the extracted ") + kXbeName + " has SHA-1 " + s + ", expected " + kXbeSha1);
    }
    fs::remove_all("work/fs.old", ec);
    if (fs::exists("work/fs")) fs::rename("work/fs", "work/fs.old", ec);
    fs::rename(tmp, "work/fs", ec);
    if (ec) return fail("couldn't move the files into work/fs: " + ec.message());
    fs::remove_all("work/fs.old", ec);
    // The decrypted disc image (~460 MiB) was only needed to unpack it: the game runs from work/fs.
    fs::remove(img, ec);
    set_status(TR("Game files installed"), 1.0f);
    g_progress.state = 2;
    return true;
}

void start(const Files& f) {
    if (g_progress.state == 1) return;
    g_progress.state = 1;
    std::thread([f] { run(f); }).detach();
}

// ---- The Wii version's extra content (install.h, wii::).
namespace wii {
namespace {
Progress g_wprog;
// sys/main.dol SHA-1s of known versions.
struct Known { const char* id; const char* sha1; const char* name; };
constexpr Known kKnown[] = {{"RGSE8P", "3c68fc28ef606bd260c06267077202b4b468b17f", "USA"}};
void wstatus(const std::string& m, float frac = -1) {
    std::lock_guard lk(g_wprog.m);
    g_wprog.message = m;
    if (frac >= 0) g_wprog.fraction = frac;
    progress_line(m, frac);
}
bool wfail(const std::string& m) {
    wstatus(m);
    g_wprog.state = 3;
    return false;
}
// The partition root (holding sys/ and files/) for a picked folder: it, its DATA folder (Dolphin), a
// subfolder holding sys/ (other extractors), or the parent of a picked files/ folder.
fs::path wii_root(const fs::path& picked) {
    std::error_code ec;
    auto is_root = [&](const fs::path& p) { return fs::exists(p / "sys" / "main.dol", ec) && fs::is_directory(p / "files", ec); };
    if (is_root(picked)) return picked;
    if (is_root(picked / "DATA")) return picked / "DATA";
    if (picked.filename() == "files" && is_root(picked.parent_path())) return picked.parent_path();
    for (const auto& e : fs::directory_iterator(picked, ec))
        if (e.is_directory(ec) && is_root(e.path())) return e.path();
    return {};
}
// What is copied (relative to files/): the Ninja / Paradise sets.
bool wanted(const std::string& rel) {
    for (const char* dir : {"mdl/ninja/", "mdl/paradise/", "tex/ninja/", "tex/paradise/", "snd/ninja/", "snd/paradise/"})
        if (rel.rfind(dir, 0) == 0) return true;
    // (and the normal enemy models: the skeletons the Ninja / Paradise ones are fitted to when theirs differ)
    for (const char* set : {"guerrilla", "havoc", "heisi", "hostage", "kurofuku", "president", "stage3", "swat", "zimon"})
        if (rel == std::string("mdl/objset_chr_") + set + ".gos") return true;
    // (and the normal stage props / common objects: which Wii node mesh each arcade object is, found by comparing)
    if (rel.rfind("mdl/objset_oso_", 0) == 0 || rel == "mdl/objset_common.gos" || rel == "mdl/objset_effect.gos") return true;
    // (and the game screen sprites: the modes' weapon names and icons on the HUD)
    if (rel == "spr/ANIME_GAME.gvx") return true;
    // (and the Training menus' pictures: Training mode)
    if (rel == "spr/TRAINING.gvx" || rel == "spr/TRAINING_MODE.gvx") return true;
    // (and the general sound effects: Paradise mode's water gun)
    if (rel == "snd/general_se.csb") return true;
    // (and the system sounds: the Training menus' cursor and choice sounds)
    if (rel == "snd/system_se.csb") return true;
    // (and the Shooting Match's door-kick sound under its "Quit")
    if (rel == "snd/se_sansou.csb") return true;
    // (and the Training firing range: its room and the targets' textures -- Shooting Match, Quick Hit)
    if (rel == "mdl/objset_stage_training.gos" || rel == "tex/texset_stage_training.gts" || rel == "tex/texset_oso_training.gts") return true;
    return rel.rfind("tex/texset_chr_ninja_", 0) == 0 || rel.rfind("tex/texset_chr_paradise_", 0) == 0;
}
}  // namespace

Progress& progress() { return g_wprog; }

bool installed(std::string* what) {
    std::ifstream f("work/wiidata/import.txt");
    std::string id, sha, name;
    if (!(f >> id >> sha >> name)) {
        if (what) what->clear();
        return false;
    }
    if (what) *what = name + " " + id;  // ("USA RGSE8P": the launcher words it)
    return true;
}

bool run(const std::string& folder) {
    g_wprog.state = 1;
    g_wprog.fraction = 0;
    wstatus("Checking the folder");
    const fs::path root = wii_root(u8path(folder));
    if (root.empty())
        return wfail("No extracted Wii disc there: pick the folder Dolphin's Extract Entire Disc made (it holds DATA, "
                     "or sys and files)");
    std::string id;
    {
        std::ifstream b(root / "sys" / "boot.bin", std::ios::binary);
        char buf[6] = {};
        if (b.read(buf, 6)) id.assign(buf, 6);
    }
    if (id.rfind("RGS", 0) != 0) return wfail("That disc isn't Ghost Squad for Wii" + std::string(id.empty() ? "" : " (" + id + ")"));
    wstatus("Checking main.dol", 0.02f);
    const std::string sha = sha1_file(u8str(root / "sys" / "main.dol"));
    const Known* known = nullptr;
    for (const auto& k : kKnown)
        if (sha == k.sha1) known = &k;
    if (!known) return wfail("This version of Ghost Squad for Wii (" + id + ") isn't supported yet: only the USA version is");
    std::error_code ec;
    const fs::path files = root / "files";
    std::vector<std::pair<fs::path, std::string>> todo;
    uint64_t total = 0, done = 0;
    for (auto it = fs::recursive_directory_iterator(files, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        std::string rel = u8str(fs::relative(it->path(), files, ec));
        std::replace(rel.begin(), rel.end(), '\\', '/');
        if (!wanted(rel)) continue;
        todo.emplace_back(it->path(), rel);
        total += it->file_size(ec);
    }
    if (todo.empty()) return wfail("The Ninja and Paradise files are missing from that folder");
    fs::remove_all("work/wiidata.new", ec);
    for (const auto& [src, rel] : todo) {
        const fs::path dst = fs::path("work/wiidata.new/files") / u8path(rel);
        fs::create_directories(dst.parent_path(), ec);
        if (!fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec)) return wfail("Can't copy " + rel + ": " + ec.message());
        done += fs::file_size(dst, ec);
        wstatus("Copying " + rel, 0.05f + 0.9f * float(done) / float(std::max<uint64_t>(total, 1)));
    }
    fs::create_directories("work/wiidata.new/sys", ec);
    fs::copy_file(root / "sys" / "main.dol", "work/wiidata.new/sys/main.dol", fs::copy_options::overwrite_existing, ec);
    {
        std::ofstream rec("work/wiidata.new/import.txt");
        rec << known->id << ' ' << sha << ' ' << known->name << '\n';
    }
    fs::remove_all("work/wiidata", ec);
    fs::rename("work/wiidata.new", "work/wiidata", ec);
    if (ec) return wfail("Can't finish the import: " + ec.message());
    wstatus("Imported " + std::to_string(todo.size()) + " files", 1.0f);
    g_wprog.state = 2;
    return true;
}

void start(const std::string& folder) {
    if (g_wprog.state == 1) return;
    g_wprog.state = 1;
    std::thread([folder] { run(folder); }).detach();
}
}  // namespace wii

// RecompLauncher's setup step (main: --prepare). Prints "progress <0..1> <text>" lines; a wrong file the player picked
// gives "wrong-input <id> <reason>" (ids as in recomplauncher.json: game = the CHD, pic = the zip, wii = the folder),
// and the reason is printed last either way.
int prepare(const std::string& chd, const std::string& pic, const std::string& wii_dir, bool save_settings) {
    g_lines = true;
    bool did = false;
    const bool want_wii = !wii_dir.empty() && !wii::installed();
    if (!installed()) {
        if (chd.empty() || pic.empty()) {
            std::printf("The game files aren't installed: choose your gdx-0012a.chd and ghostsqu.zip, then set up again.\n");
            return 1;
        }
        g_line_from = 0, g_line_span = want_wii ? 0.8f : 1.0f;
        g_bad = 0;
        if (!run({pic, chd})) {
            std::string why;
            {
                std::lock_guard lk(g_progress.m);
                why = privacy::scrub(g_progress.message);
            }
            if (g_bad) std::printf("wrong-input %s %s\n", g_bad == 1 ? "pic" : "game", why.c_str());
            std::printf("%s\n", why.c_str());
            return 1;
        }
        did = true;
    }
    if (want_wii) {
        g_line_from = did ? 0.8f : 0.0f, g_line_span = did ? 0.2f : 1.0f;
        if (!wii::run(wii_dir)) {
            std::string why;
            {
                std::lock_guard lk(wii::progress().m);
                why = privacy::scrub(wii::progress().message);
            }
            std::printf("wrong-input wii %s\n%s\n", why.c_str(), why.c_str());
            return 1;
        }
        did = true;
    }
    // A first setup: settings.ini with this system's defaults, for the launcher's settings page to read.
    std::error_code ec;
    if (save_settings) settings::sync_wii_marker();  // (RecompLauncher's page: Game mode only with the Wii files)
    if (save_settings && !fs::exists(u8path(settings::file_path()), ec)) settings::save();
    if (!did) std::printf("progress 1 Already built\n");
    std::fflush(stdout);
    return 0;
}

}  // namespace gsq::install
