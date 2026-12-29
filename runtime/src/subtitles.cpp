// Translated subtitles (see subtitles.h).
#include "subtitles.h"

#include <imgui.h>
#include <miniz.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "gpu/nv2a.h"
#include "i18n.h"
#include "install.h"
#include "log.h"
#include "settings.h"
#include "updater.h"

namespace gsq::subtitles {
namespace {

#include "font_subr.inc"  // (kSubtitleFontRegular: third_party/fonts/NotoSans-subtitles-regular.ttf, embedded by CMake)

namespace fs = std::filesystem;

// A line's ID as the game's capdat file keeps it: letter << 24 | scene << 16 | line << 8 | kind letter ('S', 'A', ...),
// written V010_000S.
bool parse_id(const std::string& s, uint32_t& id) {
    if (s.size() != 9 || s[0] < 'A' || s[0] > 'Z' || s[4] != '_' || s[8] < 'A' || s[8] > 'Z') return false;
    for (int i : {1, 2, 3, 5, 6, 7})
        if (s[size_t(i)] < '0' || s[size_t(i)] > '9') return false;
    const uint32_t scene = uint32_t(std::atoi(s.substr(1, 3).c_str())), line = uint32_t(std::atoi(s.substr(5, 3).c_str()));
    if (scene > 255 || line > 255) return false;
    id = uint32_t(uint8_t(s[0])) << 24 | scene << 16 | line << 8 | uint8_t(s[8]);
    return true;
}
std::string id_name(uint32_t id) {
    char b[16];
    std::snprintf(b, sizeof b, "%c%03u_%03u%c", char(id >> 24), (id >> 16) & 0xFF, (id >> 8) & 0xFF, char(id & 0xFF));
    return b;
}
std::string trim(std::string s) {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.pop_back();
    size_t i = 0;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) ++i;
    return s.substr(i);
}

// Chinese (and Japanese) text has no spaces: the places a line may break there get a zero-width space (U+200B), which
// the layout breaks at without putting a space in. Not before closing punctuation, not after opening.
constexpr const char* kBreakUtf8 = "\xE2\x80\x8B";
bool ideograph(uint32_t c) { return (c >= 0x3040 && c <= 0x30FF) || (c >= 0x3400 && c <= 0x9FFF) || (c >= 0xF900 && c <= 0xFAFF); }
bool closing(uint32_t c) {
    for (const char32_t k : std::u32string_view(U"\uFF0C\u3002\uFF01\uFF1F\u3001\uFF1A\uFF1B\uFF09\u300D\u300F\u201D\u2019\u2026\uFF05\u00B7,.!?:;)%"))
        if (c == uint32_t(k)) return true;
    return false;
}
bool opening(uint32_t c) {
    for (const char32_t k : std::u32string_view(U"\uFF08\u300C\u300E\u201C\u2018("))
        if (c == uint32_t(k)) return true;
    return false;
}
std::string with_breaks(const std::string& s) {
    std::string out;
    uint32_t prev = 0;
    for (size_t i = 0; i < s.size();) {
        const uint8_t c = uint8_t(s[i]);
        const size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        uint32_t cp = n == 1 ? c : n == 2 ? c & 0x1F : n == 3 ? c & 0x0F : c & 0x07;
        for (size_t k = 1; k < n && i + k < s.size(); ++k) cp = cp << 6 | (uint8_t(s[i + k]) & 0x3F);
        if (prev && (ideograph(prev) || closing(prev)) && (ideograph(cp) || opening(cp)) && !closing(cp) && !opening(prev) &&
            (ideograph(prev) || ideograph(cp)))
            out += kBreakUtf8;
        out.append(s, i, n);
        prev = cp;
        i += n;
    }
    return out;
}

// Lines whose picture leaves gaps the game fills in (the code's colours after each arrow): a tab ("\t" in the file)
// moves on to the next stop, where the English picture has its next piece (picture pixels).
struct Stops {
    uint32_t id;
    float x[3];
};
constexpr Stops kStops[] = {
    {uint32_t('V') << 24 | 10u << 16 | 10u << 8 | 'S', {192, 231, 270}},  // V010_010S: a code, three arrows the game fills in
    {uint32_t('J') << 24 | 20u << 16 | 40u << 8 | 'S', {297, 355, 1e9f}},  // J020_040S: wire order, two arrows the game fills in
};

// The renderer's texture content hash (gl_backend.cpp hash_bytes: the same function, the same bytes).
uint64_t hash_bytes(const uint8_t* p, size_t n) {
    uint64_t h0 = 0x9E3779B97F4A7C15ull ^ n, h1 = 0xC2B2AE3D27D4EB4Full, h2 = 0x165667B19E3779F9ull, h3 = 0x27D4EB2F165667C5ull;
    size_t i = 0;
    auto mix = [](uint64_t h, uint64_t v) { h = (h ^ v) * 0xFF51AFD7ED558CCDull; return h ^ (h >> 29); };
    for (; i + 32 <= n; i += 32) {
        uint64_t v[4];
        std::memcpy(v, p + i, 32);
        h0 = mix(h0, v[0]);
        h1 = mix(h1, v[1]);
        h2 = mix(h2, v[2]);
        h3 = mix(h3, v[3]);
    }
    uint64_t h = mix(mix(mix(h0, h1), h2), h3);
    for (; i < n; ++i) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

std::unordered_map<uint32_t, std::string> g_lines;  // translations by ID (read-only once loaded)
std::string g_lang;
// The pictures of the translated lines, by content hash (filled by the loader thread, then read-only).
struct Pic {
    uint32_t id;
    int w, h;  // the picture's size (pixels)
    int top, left;  // where its text starts (the first row and column with ink, as shown: the data is bottom-up)
};
std::unordered_map<uint64_t, Pic> g_pics;
std::atomic<bool> g_ready{false};

// What the game shows now (renderer -> window loop).
std::mutex g_cur_m;
struct Cur {
    uint32_t id = 0;
    int w = 0, h = 0, top = 2, left = 2;
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0, alpha = 1;
    uint64_t ns = 0;  // when the game last drew it
} g_cur;
constexpr uint64_t kStaleNs = 150'000'000;  // not drawn for this long: gone (the game draws it each frame)

ImGuiContext* g_ctx = nullptr;
std::mutex g_ui_m;
std::shared_ptr<const gpu::dev::UiDraw> g_ui;
std::map<int, std::shared_ptr<const gpu::dev::UiTexture>> g_textures;
int g_next_tex = 1 << 20;  // (ids apart from the pause menu's)
uint64_t g_ui_version = 0;
void publish(std::shared_ptr<const gpu::dev::UiDraw> d) {
    std::lock_guard lk(g_ui_m);
    g_ui = std::move(d);
}

fs::path game_dir() {
    const char* root = std::getenv("GSQUAD_GAME_DIR");
    return root && *root ? fs::path(root) : fs::path("work/fs");
}

// A gzip member's data (the capdat entries: gzip with a file name; `size` unpacked, from the entry). Empty: not one.
std::vector<uint8_t> gunzip(const uint8_t* p, size_t n, uint32_t size) {
    if (n < 18 || p[0] != 0x1F || p[1] != 0x8B || p[2] != 8) return {};
    const uint8_t flags = p[3];
    size_t i = 10;
    if (flags & 4) {
        if (i + 2 > n) return {};
        i += 2 + size_t(p[i] | p[i + 1] << 8);
    }
    for (int bit : {8, 16})
        if (flags & bit) {
            while (i < n && p[i]) ++i;
            ++i;
        }
    if (flags & 2) i += 2;
    if (i >= n) return {};
    std::vector<uint8_t> out(size);
    const size_t got = tinfl_decompress_mem_to_mem(out.data(), out.size(), p + i, n - i, 0);
    if (got == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED || got < 0x800) return {};
    out.resize(got);
    return out;
}

// The pictures of the translated lines in the game's capdat file: each entry {offset, ID, packed size, size} holds a
// gzipped XPR (one linear A8R8G8B8 texture, its data from 0x800) -- hashed as the renderer will see it in memory.
void index_pictures() {
    std::ifstream f(game_dir() / "media" / "capdat_e.bin", std::ios::binary);
    const std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    auto le32 = [&](size_t o) { return o + 4 <= d.size() ? uint32_t(d[o] | d[o + 1] << 8 | d[o + 2] << 16 | uint32_t(d[o + 3]) << 24) : 0u; };
    const uint32_t count = le32(4), table = le32(8);
    int found = 0;
    for (uint32_t k = 0; k < count && k < 4096; ++k) {
        const size_t e = table + size_t(k) * 16;
        const uint32_t off = le32(e), id = le32(e + 4), packed = le32(e + 8), size0 = le32(e + 12);
        if (!g_lines.count(id) || size_t(off) + packed > d.size()) continue;
        const std::vector<uint8_t> x = gunzip(d.data() + off, packed, std::min(size0, 1u << 22));
        if (x.size() < 0x800 || std::memcmp(x.data(), "XPR0", 4)) continue;
        // The texture resource at 12: common, data, lock, format, size (w-1 | (h-1) << 12 | (pitch/64-1) << 24).
        const uint32_t size = uint32_t(x[28] | x[29] << 8 | x[30] << 16 | uint32_t(x[31]) << 24);
        const int w = int(size & 0xFFF) + 1, h = int((size >> 12) & 0xFFF) + 1, pitch = int((size >> 24) + 1) * 64;
        if (size_t(0x800) + size_t(pitch) * size_t(h) > x.size()) continue;
        // Where the text starts: its pictures differ (the first capital's top 2 to 7 pixels down). Rows are stored
        // bottom-up (the game draws them flipped).
        const uint8_t* px = x.data() + 0x800;
        int top = 2, left = 2;
        for (int r = 0, found_row = 0; r < h && !found_row; ++r) {
            int n = 0;
            for (int c = 0; c < w; ++c) n += px[size_t(h - 1 - r) * size_t(pitch) + size_t(c) * 4 + 3] > 128;
            if (n > 2) top = r, found_row = 1;
        }
        for (int c = 0, found_col = 0; c < w && !found_col; ++c)
            for (int r = 0; r < h; ++r)
                if (px[size_t(r) * size_t(pitch) + size_t(c) * 4 + 3] > 128) { left = c; found_col = 1; break; }
        // (The renderer hashes the texture's bytes: pitch x height for a linear texture; w x 4 too, should it count so.)
        g_pics[hash_bytes(px, size_t(pitch) * size_t(h))] = {id, w, h, top, left};
        g_pics[hash_bytes(px, size_t(w) * 4 * size_t(h))] = {id, w, h, top, left};
        ++found;
    }
    std::fprintf(stderr, "[subtitles] %d of the game's %u subtitle pictures translated\n", found, count);
    if (found) g_ready = true;
}

}  // namespace

// ---- Translation packs: downloaded from the translations repository's subtitles/<code>.txt (GSQUAD_TRANSLATIONS_URL:
// another https folder, testing) into <data folder>/translations/, checked (a translation file: enough "ID = text"
// lines) first.
namespace {
constexpr const char* kPackUrl = "https://raw.githubusercontent.com/KG2G/ghostsquad-recomp-translations/main/subtitles/";
std::atomic<int> g_pack_state{0};
std::mutex g_check_m;
std::map<std::string, int> g_check;  // per language: pack_check_state()
fs::path pack_path(const std::string& code) {  // (the folder's name is UTF-8: on Windows not the ANSI page)
    const std::string loc = install::location();
    return fs::path(std::u8string(loc.begin(), loc.end())) / "translations" / (code + ".txt");
}
fs::path suffixed(fs::path p, const char* ext) { return p += ext; }  // (no narrow round trip)
// A finished download in place of the old file (Windows: a rename onto an existing file can fail, so that goes first).
bool replace_file(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::rename(from, to, ec);
    if (!ec) return true;
    fs::remove(to, ec);
    fs::rename(from, to, ec);
    return !ec;
}
// The repository's version of a pack into `to` (true: a translation file, not an error page).
bool fetch_pack(const std::string& code, const fs::path& to) {
    const char* base = std::getenv("GSQUAD_TRANSLATIONS_URL");
    const std::string url = std::string(base && *base ? base : kPackUrl) + code + ".txt";
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    if (!updater::download(url, to)) return false;
    std::ifstream f(to, std::ios::binary);
    std::string line;
    int texts = 0;
    while (std::getline(f, line)) {
        const size_t eq = line.find(" = ");
        if (eq != std::string::npos && !line.empty() && line[0] != '#' && line.size() > eq + 3) ++texts;
    }
    return texts >= 5;
}
std::string file_text(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
}
}  // namespace

bool pack_exists(const std::string& code) {
    for (const char* c : {"de", "fr", "es", "it", "ko", "ru", "zh"})
        if (code == c) return true;
    return false;
}
bool pack_installed(const std::string& code) {
    std::error_code ec;
    return pack_exists(code) && fs::is_regular_file(pack_path(code), ec);
}
int pack_state() { return g_pack_state.load(); }
void remove_pack(const std::string& code) {
    std::error_code ec;
    if (pack_exists(code)) {
        fs::remove(pack_path(code), ec);
        fs::remove(suffixed(pack_path(code), ".new"), ec);
    }
    g_pack_state = 0;
    std::lock_guard lk(g_check_m);
    g_check.erase(code);
}

void start_pack_check(const std::string& code) {
    if (!pack_installed(code)) return;
    {
        std::lock_guard lk(g_check_m);
        if (g_check[code] != 0) return;  // (once per launcher run)
        g_check[code] = 1;
    }
    std::thread([code] {
        const fs::path to = pack_path(code), fresh = suffixed(to, ".new");
        int st = 4;
        if (fetch_pack(code, fresh)) st = file_text(fresh) == file_text(to) ? 2 : 3;
        std::error_code ec;
        if (st != 3) fs::remove(fresh, ec);
        std::fprintf(stderr, "[subtitles] translation pack %s: %s\n", code.c_str(),
                     st == 2 ? "up to date" : st == 3 ? "update available" : "update check failed");
        std::lock_guard lk(g_check_m);
        g_check[code] = st;
    }).detach();
}
int pack_check_state(const std::string& code) {
    std::lock_guard lk(g_check_m);
    const auto it = g_check.find(code);
    return it == g_check.end() ? 0 : it->second;
}
void apply_pack_update(const std::string& code) {
    const fs::path to = pack_path(code), fresh = suffixed(to, ".new");
    if (!replace_file(fresh, to)) return start_pack_download(code);
    std::lock_guard lk(g_check_m);
    g_check[code] = 2;
}
void start_pack_download(const std::string& code) {
    if (!pack_exists(code) || g_pack_state == 1) return;
    g_pack_state = 1;
    std::thread([code] {
        const fs::path to = pack_path(code), part = suffixed(to, ".part");
        std::error_code ec;
        bool ok = fetch_pack(code, part);
        if (ok) ok = replace_file(part, to);
        if (ok) {
            std::lock_guard lk(g_check_m);
            g_check[code] = 2;  // (just downloaded: the newest)
        }
        if (!ok) fs::remove(part, ec);
        std::fprintf(stderr, "[subtitles] translation pack %s: %s\n", code.c_str(), ok ? "installed" : "download failed");
        g_pack_state = ok ? 2 : 3;
    }).detach();
}

std::string game_text_code() {
    if (const char* env = std::getenv("GSQUAD_GAME_TEXT"); env && *env && std::strcmp(env, "auto")) return env;
    i18n::set_language(settings::get("language"));  // (before the menus have run: from the setting)
    const std::string l = i18n::language();
    static const char* const kMap[][2] = {{"german", "de"}, {"french", "fr"}, {"spanish", "es"}, {"italian", "it"}, {"japanese", "ja"},
                                                 {"korean", "ko"}, {"russian", "ru"}, {"chinese", "zh"}};
    for (const auto& m : kMap)
        if (l == m[0]) return m[1];
    return "en";
}

void load() {
    g_lang = game_text_code();
    if (g_lang == "off" || g_lang == "en" || g_lang == "ja") return;
    const std::string path = "translations/" + g_lang + ".txt";  // (the data folder is the current directory)
    std::ifstream f(path, std::ios::binary);
    if (!f) return;
    std::string line;
    int n = 0, bad = 0;
    while (std::getline(f, line)) {
        if (n == 0 && line.size() >= 3 && !std::memcmp(line.data(), "\xEF\xBB\xBF", 3)) line.erase(0, 3);  // (UTF-8 mark)
        ++n;
        if (const size_t c = line.find("    #"); c != std::string::npos) line.erase(c);  // (a note after the text)
        const std::string t = trim(line);
        if (t.empty() || t[0] == '#') continue;
        const size_t eq = t.find('=');
        uint32_t id = 0;
        if (eq == std::string::npos || !parse_id(trim(t.substr(0, eq)), id)) { ++bad; continue; }
        std::string text = trim(t.substr(eq + 1)), out;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == 'n') out += '\n', ++i;
            else if (text[i] == '\\' && i + 1 < text.size() && text[i + 1] == 't') out += '\t', ++i;
            else out += text[i];
        }
        if (!out.empty()) g_lines[id] = with_breaks(out);
    }
    std::fprintf(stderr, "[subtitles] %s: %zu translated lines%s\n", path.c_str(), g_lines.size(),
                 bad ? (" (" + std::to_string(bad) + " lines not understood)").c_str() : "");
    if (!g_lines.empty()) std::thread(index_pictures).detach();
}

bool enabled() { return g_ready.load(std::memory_order_acquire); }

bool hide(uint64_t hash, float x0, float y0, float x1, float y1, float alpha) {
    const auto it = g_pics.find(hash);
    if (it == g_pics.end()) return false;
    static const bool trace = std::getenv("GSQUAD_TRACE_SUBTITLES") != nullptr;
    std::lock_guard lk(g_cur_m);
    if (trace && (it->second.id != g_cur.id || SDL_GetTicksNS() - g_cur.ns >= kStaleNs))
        std::fprintf(stderr, "[subtitles] %.2f s: %s at %.1f,%.1f-%.1f,%.1f alpha %.2f\n", log::uptime(), id_name(it->second.id).c_str(),
                     x0, y0, x1, y1, alpha);
    g_cur = {it->second.id, it->second.w, it->second.h, it->second.top, it->second.left, x0, y0, x1, y1, alpha, SDL_GetTicksNS()};
    return true;
}

void frame(SDL_Window* win) {
    if (!enabled()) return;
    Cur cur;
    {
        std::lock_guard lk(g_cur_m);
        cur = g_cur;
    }
    static uint32_t shown_id = 0;
    static Cur shown;
    static int shown_w = 0, shown_h = 0;
    if (!cur.id || SDL_GetTicksNS() - cur.ns >= kStaleNs) {
        if (shown_id) publish(nullptr), shown_id = 0;
        return;
    }
    int ww = 0, wh = 0;
    SDL_GetWindowSizeInPixels(win, &ww, &wh);
    if (ww <= 0 || wh <= 0) return;
    const int a8 = int(std::clamp(cur.alpha, 0.0f, 1.0f) * 255.0f + 0.5f);
    if (cur.id == shown_id && ww == shown_w && wh == shown_h && cur.x0 == shown.x0 && cur.y0 == shown.y0 &&
        cur.x1 == shown.x1 && a8 == int(std::clamp(shown.alpha, 0.0f, 1.0f) * 255.0f + 0.5f))
        return;  // (the same picture: kept)
    const auto it = g_lines.find(cur.id);
    if (it == g_lines.end()) return;

    ImGuiContext* prev = ImGui::GetCurrentContext();
    if (!g_ctx) {
        g_ctx = ImGui::CreateContext();
        ImGui::SetCurrentContext(g_ctx);
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures | ImGuiBackendFlags_RendererHasVtxOffset;
        io.BackendRendererName = "gsq-subtitles";
        if (sizeof kSubtitleFontRegular > 16) {
            ImFontConfig cfg;
            cfg.FontDataOwnedByAtlas = false;  // (ours: static)
            std::snprintf(cfg.Name, sizeof cfg.Name, "Noto Sans Regular (subset)");
            io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(kSubtitleFontRegular), int(sizeof kSubtitleFontRegular), 0.0f, &cfg);
        } else {
            io.Fonts->AddFontDefault();
        }
    }
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(ww), float(wh));
    io.DeltaTime = 1.0f / 60.0f;
    ImGui::NewFrame();

    // Laid out in the game's 640x480 pixels where its picture was (its top left; the picture's own scale), then mapped
    // onto the game's 4:3 part of the window. The game's look (its pictures, measured against Noto Sans): white, a
    // plain sans as wide as Noto Sans at 20.5 pixels to the em (ImGui's size counts ascent + descent: 1.362 em),
    // capitals 14.6 pixels tall, rows 24 apart; where the picture's own text starts.
    float gx, gy, gw, gh;
    gpu::game_rect_px(gx, gy, gw, gh);
    const float pic = cur.w > 0 ? (cur.x1 - cur.x0) / float(cur.w) : 1.0f;  // (the picture drawn at its size: 1)
    const float scale = gh / 480.0f;
    if (static const bool tr = std::getenv("GSQUAD_TRACE_SUBTITLES") != nullptr; tr)
        std::fprintf(stderr, "[subtitles] window %dx%d, game %.0f,%.0f %.0fx%.0f, picture scale %.2f\n", ww, wh, gx, gy, gw, gh, pic);
    float size = 27.9f, line_h = 24.0f, stretch = 1.0f;
    // As far right as the panel goes (it ends past the 4:3 screen's edge; the text stays inside it).
    const float wrap = std::max(100.0f, (632.0f - cur.x0) / pic - float(cur.left));
    ImFont* font = ImGui::GetFont();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const int v_first = dl->VtxBuffer.Size;
    const std::string& text = it->second;
    std::vector<std::string> rows;
    // Too long for two rows: narrower letters first, then smaller ones; only then a third row.
    static const float kFit[][3] = {{27.9f, 1.0f, 24.0f}, {27.9f, 0.93f, 24.0f}, {26.0f, 0.9f, 22.0f}, {24.0f, 0.88f, 20.0f}};
    for (const auto& k : kFit) {
        size = k[0], stretch = k[1], line_h = k[2];
        auto width = [&](const std::string& r) { return font->CalcTextSizeA(size, 1e9f, 0.0f, r.c_str()).x * stretch; };
        rows.clear();
        for (size_t p = 0; p <= text.size();) {
            size_t e = text.find('\n', p);
            if (e == std::string::npos) e = text.size();
            std::string row, word;
            bool sep = true;  // (a space before the word: none after a break between characters)
            auto put = [&] {
                if (word.empty()) return;
                const std::string t = row.empty() ? word : row + (sep ? " " : "") + word;
                if (!row.empty() && width(t) > wrap) rows.push_back(row), row = word;
                else row = t;
                word.clear();
            };
            for (size_t i = p; i < e; ++i)
                if (text[i] == ' ') put(), sep = true;
                else if (!text.compare(i, 3, kBreakUtf8)) put(), sep = false, i += 2;
                else word += text[i];
            put();
            rows.push_back(row);
            p = e + 1;
        }
        if (rows.size() <= 2) break;
    }
    // Noto Sans: ascent 1.069 em, capitals 0.714 em -> the text's top so that the capitals start 2 pixels down.
    const float em = size / 1.362f;
    // (the first baseline where the game's is: its ink's top is the capitals' and tall letters' -- 0.73 em above it)
    float y = float(cur.top) + 0.73f * 20.5f - 1.069f * em;
    const float x = float(cur.left) - 1.0f;  // (Noto's left side bearing: about a pixel)
    const ImU32 col = IM_COL32(255, 255, 255, a8);
    const Stops* stops = nullptr;
    for (const Stops& st : kStops)
        if (st.id == cur.id && text.find('\t') != std::string::npos) stops = &st;
    auto put_text = [&](float x0, float sx, const std::string& t) {
        const int v0 = dl->VtxBuffer.Size;
        dl->AddText(font, size, ImVec2(x0, y), col, t.c_str());
        for (int v = v0; v < dl->VtxBuffer.Size; ++v) dl->VtxBuffer[v].pos.x = x0 + (dl->VtxBuffer[v].pos.x - x0) * sx;
    };
    if (stops) {  // (one row: each piece at its stop, squeezed when it would run into the next)
        float at = x;
        size_t p = 0;
        for (int k = 0; p <= text.size() && k < 4; ++k) {
            size_t e = text.find('\t', p);
            if (e == std::string::npos) e = text.size();
            const std::string piece = text.substr(p, e - p);
            const float w = font->CalcTextSizeA(size, 1e9f, 0.0f, piece.c_str()).x;
            const float room = (k < 3 ? stops->x[k] : 1e9f) - 6.0f - at;
            put_text(at, w > room && room > 0 ? room / w : 1.0f, piece);
            if (k >= 3 || e >= text.size()) break;
            at = stops->x[k];
            p = e + 1;
        }
    } else {
        for (const std::string& r : rows) {
            put_text(x, stretch, r);
            y += line_h;
        }
    }
    for (int v = v_first; v < dl->VtxBuffer.Size; ++v) {  // (picture pixels -> game pixels -> window)
        ImVec2& q = dl->VtxBuffer[v].pos;
        q = ImVec2(gx + (cur.x0 + q.x * pic) * scale, gy + (cur.y0 + q.y * pic) * scale);
    }
    ImGui::Render();

    for (ImTextureData* t : ImGui::GetPlatformIO().Textures) {  // (the font atlas, under our own ids)
        if (t->Status == ImTextureStatus_WantCreate || t->Status == ImTextureStatus_WantUpdates) {
            if (t->Status == ImTextureStatus_WantCreate) t->SetTexID(ImTextureID(g_next_tex++));
            auto tex = std::make_shared<gpu::dev::UiTexture>();
            tex->id = int(t->TexID);
            tex->w = t->Width;
            tex->h = t->Height;
            tex->px.resize(size_t(t->Width) * size_t(t->Height));
            const unsigned char* src = static_cast<const unsigned char*>(t->GetPixels());
            if (t->Format == ImTextureFormat_Alpha8)
                for (size_t i = 0; i < tex->px.size(); ++i) tex->px[i] = uint32_t(src[i]) << 24 | 0x00FFFFFFu;
            else
                std::memcpy(tex->px.data(), src, tex->px.size() * 4);
            static uint64_t tex_version = 1ull << 40;
            tex->version = ++tex_version;
            g_textures[tex->id] = std::move(tex);
            t->SetStatus(ImTextureStatus_OK);
        } else if (t->Status == ImTextureStatus_WantDestroy && t->UnusedFrames > 0) {
            g_textures.erase(int(t->TexID));
            t->SetTexID(ImTextureID_Invalid);
            t->SetStatus(ImTextureStatus_Destroyed);
        }
    }
    const ImDrawData* dd = ImGui::GetDrawData();
    auto d = std::make_shared<gpu::dev::UiDraw>();
    static_assert(sizeof(ImDrawVert) == sizeof(gpu::dev::UiVert) && sizeof(ImDrawIdx) == sizeof(uint16_t));
    for (const ImDrawList* l : dd->CmdLists) {
        const uint32_t vbase = uint32_t(d->vtx.size()), ibase = uint32_t(d->idx.size());
        d->vtx.resize(vbase + size_t(l->VtxBuffer.Size));
        std::memcpy(d->vtx.data() + vbase, l->VtxBuffer.Data, size_t(l->VtxBuffer.Size) * sizeof(ImDrawVert));
        d->idx.insert(d->idx.end(), l->IdxBuffer.Data, l->IdxBuffer.Data + l->IdxBuffer.Size);
        for (const ImDrawCmd& cmd : l->CmdBuffer) {
            if (cmd.UserCallback || !cmd.ElemCount) continue;
            gpu::dev::UiCmd uc{};
            uc.clip[0] = cmd.ClipRect.x, uc.clip[1] = cmd.ClipRect.y, uc.clip[2] = cmd.ClipRect.z, uc.clip[3] = cmd.ClipRect.w;
            uc.tex = int(cmd.GetTexID());
            uc.idx_off = ibase + cmd.IdxOffset;
            uc.idx_count = cmd.ElemCount;
            uc.vtx_off = vbase + cmd.VtxOffset;
            d->cmds.push_back(uc);
        }
    }
    for (const auto& [tid, t] : g_textures) d->textures.push_back(t);
    d->version = (1ull << 40) + ++g_ui_version;
    ImGui::SetCurrentContext(prev);
    publish(std::move(d));
    // GSQUAD_TRACE_SUBTITLES=shot (testing): the window a moment after each translated line comes up
    // (work/captures/subtitle_<ID>.ppm).
    if (static const char* t = std::getenv("GSQUAD_TRACE_SUBTITLES"); t && !std::strcmp(t, "shot") && cur.id != shown_id) {
        static std::map<uint32_t, bool> shot;
        if (!shot[cur.id]) {
            shot[cur.id] = true;
            std::error_code ec;
            fs::create_directories("work/captures", ec);
            gpu::request_window_shot("work/captures/subtitle_" + id_name(cur.id) + ".ppm");
        }
    }
    shown_id = cur.id, shown = cur, shown_w = ww, shown_h = wh;
}

std::shared_ptr<const gpu::dev::UiDraw> ui() {
    std::lock_guard lk(g_ui_m);
    return g_ui;
}

}  // namespace gsq::subtitles
