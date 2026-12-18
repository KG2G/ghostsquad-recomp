#include "gpu/crosshair_image.h"

#include <algorithm>
#include <cstdio>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#define STBI_ONLY_TGA
#define STBI_ONLY_JPEG
#define STBI_ONLY_GIF
#define STBI_WINDOWS_UTF8  // file names are UTF-8 (the launcher's file dialog)
#include "stb_image.h"

namespace gsq::gpu::crosshair {

namespace {

struct Source {
    bool tried = false;
    int w = 0, h = 0;
    std::vector<uint8_t> rgba;  // as loaded (straight alpha)
    Image fitted;
    int fitted_size = -1;
    bool game = false;  // the game's own cursor (load_game_cursor)
};
Source g_src[2];
uint64_t g_version = 0;
std::atomic<int> g_style{-1};  // 0 standard, 1 the game's own cursor (drawn by the game; its picture by us in gameplay), 2 custom images; -1: from GSQUAD_CROSSHAIR_STYLE
std::atomic<bool> g_reload{false};  // 1: the game's own cursor (no custom image set); -1: from GSQUAD_CROSSHAIR_STYLE

// The game's own aiming cursors (the rings it shows in its menus: player 1 cyan, player 2 pink), read at run time
// from the installed game (work/fs/media/spr_anime_game.xts: an XPR0 bundle; its third 1024x1024 DXT5 texture,
// upside down, holds them as 48x48 pictures at x 418 (P1) / 366 (P2), y 202 of the picture the right way up).
bool load_game_cursor(int p, Source& s) {
    std::FILE* f = std::fopen("work/fs/media/spr_anime_game.xts", "rb");
    if (!f) return false;
    std::vector<uint8_t> d;
    uint8_t buf[65536];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) d.insert(d.end(), buf, buf + n);
    std::fclose(f);
    auto rd = [&](size_t o) -> uint32_t {
        uint32_t v = 0;
        if (o + 4 <= d.size()) std::memcpy(&v, d.data() + o, 4);
        return v;
    };
    size_t base = 0;  // (the XPR0 bundle follows the file's own header)
    while (base + 12 <= d.size() && std::memcmp(d.data() + base, "XPR0", 4) != 0) base += 4;
    if (base + 12 > d.size()) return false;
    const size_t hdr = rd(base + 8);
    int nth = 0;
    for (size_t off = base + 12; off + 20 <= base + hdr && off + 20 <= d.size(); off += 20) {
        const uint32_t common = rd(off);
        if (common == 0xffffffffu) break;
        if ((common & 0x00070000u) != 0x00040000u) continue;
        const uint32_t fmt = rd(off + 12), lw = (fmt >> 20) & 15, lh = (fmt >> 24) & 15;
        if (((fmt >> 8) & 0xff) != 0x0f || lw != 10 || lh != 10 || ++nth != 3) continue;  // DXT5 1024x1024, the third
        const size_t px = base + hdr + rd(off + 4);
        if (px + 1024u * 1024u > d.size()) return false;
        const int X = p == 0 ? 418 : 366, Y = 202, N = 48;
        s.w = s.h = N;
        s.rgba.assign(size_t(N) * N * 4, 0);
        for (int y = 0; y < N; ++y)
            for (int x = 0; x < N; ++x) {
                const int tx = X + x, ty = 1023 - (Y + y);  // (stored upside down)
                const uint8_t* b = d.data() + px + (size_t(ty / 4) * 256 + size_t(tx / 4)) * 16;
                const int i = (ty % 4) * 4 + (tx % 4);
                const int a0 = b[0], a1 = b[1];
                uint64_t ab = 0;
                for (int k = 0; k < 6; ++k) ab |= uint64_t(b[2 + k]) << (8 * k);
                const int ai = int((ab >> (3 * i)) & 7);
                int a;
                if (ai < 2) a = ai ? a1 : a0;
                else if (a0 > a1) a = ((8 - ai) * a0 + (ai - 1) * a1) / 7;
                else a = ai == 6 ? 0 : ai == 7 ? 255 : ((6 - ai) * a0 + (ai - 1) * a1) / 5;
                const uint16_t c0 = uint16_t(b[8] | b[9] << 8), c1 = uint16_t(b[10] | b[11] << 8);
                const uint32_t cb = uint32_t(b[12]) | uint32_t(b[13]) << 8 | uint32_t(b[14]) << 16 | uint32_t(b[15]) << 24;
                const int ci = int((cb >> (2 * i)) & 3);
                auto ch = [](uint16_t c, int k) { return k == 0 ? (c >> 11 & 31) * 255 / 31 : k == 1 ? (c >> 5 & 63) * 255 / 63 : (c & 31) * 255 / 31; };
                uint8_t* o = &s.rgba[(size_t(y) * N + x) * 4];
                for (int k = 0; k < 3; ++k) {
                    const int v0 = ch(c0, k), v1 = ch(c1, k);
                    o[k] = uint8_t(ci == 0 ? v0 : ci == 1 ? v1 : ci == 2 ? (2 * v0 + v1) / 3 : (v0 + 2 * v1) / 3);
                }
                o[3] = uint8_t(a);
            }
        s.game = true;
        std::fprintf(stderr, "[crosshair] player %d: the game's cursor\n", p + 1);
        return true;
    }
    return false;
}
int style() {
    if (g_style < 0) {
        const char* e = std::getenv("GSQUAD_CROSSHAIR_STYLE");
        const char* i1 = std::getenv("GSQUAD_CROSSHAIR_IMAGE_P1");
        const char* i2 = std::getenv("GSQUAD_CROSSHAIR_IMAGE_P2");
        if (e && !std::strcmp(e, "game")) g_style = 1;
        else if (e && !std::strcmp(e, "custom")) g_style = 2;
        else if (e && *e) g_style = 0;
        else g_style = (i1 && *i1) || (i2 && *i2) ? 2 : 0;  // (no style given: images mean custom, as before)
    }
    return g_style;
}

void load(int p, Source& s) {
    s.tried = true;
    if (style() == 1) {  // (gameplay: the game's cursor picture, as the game shows none there)
        if (!load_game_cursor(p, s))
            std::fprintf(stderr, "[crosshair] player %d: the game's cursor wasn't found; using the standard crosshair\n", p + 1);
        return;
    }
    if (style() != 2) return;  // standard
    const char* path = std::getenv(p == 0 ? "GSQUAD_CROSSHAIR_IMAGE_P1" : "GSQUAD_CROSSHAIR_IMAGE_P2");
    if (!path || !*path) return;  // (custom without an image for this player: the standard crosshair)
    int w = 0, h = 0, n = 0;
    stbi_uc* data = stbi_load(path, &w, &h, &n, 4);
    if (!data || w <= 0 || h <= 0) {
        // (no path in the log: it can name the player)
        std::fprintf(stderr, "[crosshair] player %d: the image couldn't be read (%s); using the built-in crosshair\n", p + 1,
                     stbi_failure_reason() ? stbi_failure_reason() : "unknown");
        if (data) stbi_image_free(data);
        return;
    }
    s.w = w;
    s.h = h;
    s.rgba.assign(data, data + size_t(w) * size_t(h) * 4);
    stbi_image_free(data);
    std::fprintf(stderr, "[crosshair] player %d: custom image %dx%d\n", p + 1, w, h);
}

// Shrink to fit `size` (box filter, alpha-weighted colour), then make it drawable without blending.
void fit(Source& s, int size) {
    Image& out = s.fitted;
    int nw = s.w, nh = s.h;
    if (s.game && size > s.w) {  // the game's 48-pixel cursor, enlarged to the crosshair size (bilinear)
        out.w = out.h = size;
        out.px.assign(size_t(size) * size_t(size), 0);
        for (int y = 0; y < size; ++y)
            for (int x = 0; x < size; ++x) {
                const float fx = std::clamp((x + 0.5f) * s.w / size - 0.5f, 0.0f, float(s.w - 1));
                const float fy = std::clamp((y + 0.5f) * s.h / size - 0.5f, 0.0f, float(s.h - 1));
                const int x0 = int(fx), y0 = int(fy), x1 = std::min(x0 + 1, s.w - 1), y1 = std::min(y0 + 1, s.h - 1);
                const float tx = fx - float(x0), ty = fy - float(y0);
                float c[4] = {};
                const int xs[2] = {x0, x1}, ys[2] = {y0, y1};
                for (int j = 0; j < 2; ++j)
                    for (int i = 0; i < 2; ++i) {
                        const float wgt = (i ? tx : 1 - tx) * (j ? ty : 1 - ty);
                        const uint8_t* q = &s.rgba[(size_t(ys[j]) * size_t(s.w) + size_t(xs[i])) * 4];
                        const float qa = q[3] / 255.0f;
                        for (int k = 0; k < 3; ++k) c[k] += wgt * q[k] * qa;  // (premultiplied)
                        c[3] += wgt * qa;
                    }
                if (c[3] < 0.25f) continue;  // transparent: not drawn
                auto v = [&](float f) { return uint32_t(std::clamp(f + 0.5f, 0.0f, 255.0f)); };  // over black
                out.px[size_t(y) * size_t(size) + size_t(x)] = 0xFF000000u | v(c[0]) << 16 | v(c[1]) << 8 | v(c[2]);
            }
        out.version = ++g_version;
        s.fitted_size = size;
        return;
    }
    if (s.w > size || s.h > size) {
        const double k = double(size) / double(std::max(s.w, s.h));
        nw = std::max(1, int(s.w * k + 0.5));
        nh = std::max(1, int(s.h * k + 0.5));
    }
    out.w = nw;
    out.h = nh;
    out.px.assign(size_t(nw) * size_t(nh), 0);
    for (int y = 0; y < nh; ++y) {
        const int sy0 = int(int64_t(y) * s.h / nh), sy1 = std::max(sy0 + 1, int(int64_t(y + 1) * s.h / nh));
        for (int x = 0; x < nw; ++x) {
            const int sx0 = int(int64_t(x) * s.w / nw), sx1 = std::max(sx0 + 1, int(int64_t(x + 1) * s.w / nw));
            double r = 0, g = 0, b = 0, a = 0;
            int n = 0;
            for (int yy = sy0; yy < sy1; ++yy)
                for (int xx = sx0; xx < sx1; ++xx) {
                    const uint8_t* q = &s.rgba[(size_t(yy) * size_t(s.w) + size_t(xx)) * 4];
                    const double qa = q[3] / 255.0;
                    r += q[0] * qa;
                    g += q[1] * qa;
                    b += q[2] * qa;
                    a += qa;
                    ++n;
                }
            const double alpha = a / n;  // coverage
            if (alpha < 0.25) continue;  // transparent: not drawn
            // Colour over black by coverage (r,g,b are alpha-weighted sums: average = sum / n).
            auto c = [&](double v) { return uint32_t(std::clamp(v / n + 0.5, 0.0, 255.0)); };
            out.px[size_t(y) * size_t(nw) + size_t(x)] = 0xFF000000u | c(r) << 16 | c(g) << 8 | c(b);
        }
    }
    out.version = ++g_version;
    s.fitted_size = size;
}

}  // namespace

void set_style(const std::string& name) {
    const int v = name == "game" ? 1 : name == "custom" ? 2 : 0;
    if (style() == v) return;
    g_style = v;
    g_reload = true;  // (get() loads again, on the drawing thread)
}
bool game_style() { return style() == 1; }
bool probe(const char* path, int& w, int& h) {
    int n = 0;
    return path && *path && stbi_info(path, &w, &h, &n) && w > 0 && h > 0;
}

const Image* get(int player, int size) {
    if (player < 0 || player > 1 || size < 1) return nullptr;
    if (g_reload.exchange(false))
        for (Source& r : g_src) r = Source{};
    Source& s = g_src[player];
    if (!s.tried) load(player, s);
    if (s.rgba.empty()) return nullptr;
    if (s.fitted_size != size) fit(s, size);
    return &s.fitted;
}

}  // namespace gsq::gpu::crosshair
