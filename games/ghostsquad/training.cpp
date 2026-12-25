// Training mode (training.h): the Wii version's Training menu and Combat Exercise on the arcade game.
//
// The screens: the Training menu (Shooting Match, Quick Hit, Combat Exercise, Back), the exercise's level select (Lv.1
// to 16, the Score Log) and, when an exercise run fails, Retry / End. They are drawn over the game (game_overlay) with
// the Wii's own sprites (TRAINING_MODE.gvx = Wii sprite set 0x123, TRAINING.gvx = set 0x121; sprite numbers below are
// the files' record numbers) and laid out here (the Wii's own layouts are animation scenes, aeauth_training*.bin, not
// read). While one is open the game sees the controls let go (io::set_held) and the screen reads them itself; each
// player's aim shows as a dot (the game's crosshair is off in Training mode).
//
// The Shooting Match runs on the firing range (its rules and screens: "The Shooting Match" below). Quick Hit isn't
// there yet: its button is shown dimmed.
#include "training.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "audio/apu.h"
#include "game_overlay.h"
#include "gpu/crosshair_image.h"
#include "gpu/gl_backend.h"
#include "gpu/nv2a.h"
#include "io/input.h"
#include "gsq/recomp.h"
#include "gsq/memory.h"
#include "gsq/helpers.h"
#include "io/jvs.h"
#include "kernel/mm.h"
#include "log.h"
#include "ninja.h"

namespace gsq::training {

namespace fs = std::filesystem;

namespace {

#ifdef GSQUAD_WII
constexpr bool kBuilt = true;
#else
constexpr bool kBuilt = false;
#endif

// ---- The Wii's sprite files (.gvx, big-endian): +0 textures, +4 offset table (texture i at table + 4 * count +
// offset[i]: "GCIX" then "GVRT" at +16: +11 GX format, +12 u16 width, height, texels at +16), +8 sprites, +0xC records
// (0x20 each: +0 texture, +0x18 u16 x0 y0 x1 y1 in texels, rows top-down).
struct Sprite { int tex = -1, x0 = 0, y0 = 0, x1 = 0, y1 = 0; };
struct Sheet {
    std::vector<std::shared_ptr<gpu::dev::UiTexture>> tex;
    std::vector<Sprite> spr;
};
uint32_t be32(const std::vector<uint8_t>& d, size_t o) { return o + 4 <= d.size() ? uint32_t(d[o]) << 24 | uint32_t(d[o + 1]) << 16 | uint32_t(d[o + 2]) << 8 | d[o + 3] : 0; }
uint16_t be16(const std::vector<uint8_t>& d, size_t o) { return o + 2 <= d.size() ? uint16_t(d[o] << 8 | d[o + 1]) : 0; }

// RGB5A3 sprites keep their see-through texels in 3 bits of alpha and 4 of colour: their soft glows (the help lines'
// red halo) show as stepped rings when stretched. Each texel is averaged (1-2-1, by alpha) with neighbours a step or
// two away (alpha <= 73, colour <= 20 see-through / <= 10 opaque, past the 5-bit steps): the steps smooth out, the
// sprites' real edges and details stay.
void deband_alpha(std::vector<uint32_t>& px, int w, int h) {
    const std::vector<uint32_t> src = px;
    auto ch = [](uint32_t c, int k) { return int((c >> (8 * k)) & 0xFF); };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const uint32_t c = src[size_t(y) * size_t(w) + size_t(x)];
            const int ca = ch(c, 3);
            float acc[3] = {}, asum = 0, wsum = 0;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    const int xx = x + dx, yy = y + dy;
                    if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
                    const uint32_t n = src[size_t(yy) * size_t(w) + size_t(xx)];
                    const int na = ch(n, 3);
                    if (std::abs(na - ca) > 73) continue;
                    if (na && ca) {
                        const int lim = ca == 255 && na == 255 ? 10 : 20;
                        bool near = true;
                        for (int k = 0; k < 3; ++k) near = near && std::abs(ch(n, k) - ch(c, k)) <= lim;
                        if (!near) continue;
                    }
                    const float wt = float((dx ? 1 : 2) * (dy ? 1 : 2));
                    for (int k = 0; k < 3; ++k) acc[k] += wt * float(na) * float(ch(n, k));
                    asum += wt * float(na), wsum += wt;
                }
            const int a = int(std::lround(asum / wsum));
            if (!a) { px[size_t(y) * size_t(w) + size_t(x)] = c & 0x00FFFFFFu; continue; }
            uint32_t o = uint32_t(a) << 24;
            for (int k = 0; k < 3; ++k) o |= uint32_t(std::clamp<long>(std::lround(acc[k] / asum), 0, 255)) << (8 * k);
            px[size_t(y) * size_t(w) + size_t(x)] = o;
        }
}
// GX texture formats 5 (RGB5A3) and 0xE (CMPR) to RGBA bytes (UiTexture: one uint32 per texel, bytes r g b a).
bool decode(const std::vector<uint8_t>& d, size_t p, int fmt, int w, int h, std::vector<uint32_t>& out) {
    out.assign(size_t(w) * size_t(h), 0);
    auto put = [&](int x, int y, int r, int g, int b, int a) {
        if (x < w && y < h) out[size_t(y) * size_t(w) + size_t(x)] = uint32_t(r) | uint32_t(g) << 8 | uint32_t(b) << 16 | uint32_t(a) << 24;
    };
    if (fmt == 5) {
        if (p + size_t(w) * size_t(h) * 2 > d.size()) return false;
        for (int ty = 0; ty < h; ty += 4)
            for (int tx = 0; tx < w; tx += 4)
                for (int k = 0; k < 16; ++k, p += 2) {
                    const uint16_t c = be16(d, p);
                    if (c & 0x8000) put(tx + k % 4, ty + k / 4, ((c >> 10) & 31) * 255 / 31, ((c >> 5) & 31) * 255 / 31, (c & 31) * 255 / 31, 255);
                    else put(tx + k % 4, ty + k / 4, ((c >> 8) & 15) * 17, ((c >> 4) & 15) * 17, (c & 15) * 17, ((c >> 12) & 7) * 255 / 7);
                }
        deband_alpha(out, w, h), deband_alpha(out, w, h);
        return true;
    }
    if (fmt == 0xE) {
        if (p + size_t(w) * size_t(h) / 2 > d.size()) return false;
        for (int ty = 0; ty < h; ty += 8)
            for (int tx = 0; tx < w; tx += 8)
                for (int sb = 0; sb < 4; ++sb, p += 8) {
                    const uint16_t c0 = be16(d, p), c1 = be16(d, p + 2);
                    const uint32_t idx = be32(d, p + 4);
                    int pal[4][4];
                    auto unpack = [](uint16_t c, int* o) { o[0] = ((c >> 11) & 31) * 255 / 31, o[1] = ((c >> 5) & 63) * 255 / 63, o[2] = (c & 31) * 255 / 31, o[3] = 255; };
                    unpack(c0, pal[0]), unpack(c1, pal[1]);
                    for (int c = 0; c < 3; ++c) {
                        if (c0 > c1) pal[2][c] = (2 * pal[0][c] + pal[1][c]) / 3, pal[3][c] = (pal[0][c] + 2 * pal[1][c]) / 3;
                        else pal[2][c] = (pal[0][c] + pal[1][c]) / 2, pal[3][c] = 0;
                    }
                    pal[2][3] = 255, pal[3][3] = c0 > c1 ? 255 : 0;
                    for (int k = 0; k < 16; ++k) {
                        const int* q = pal[(idx >> (30 - 2 * k)) & 3];
                        put(tx + (sb & 1) * 4 + k % 4, ty + (sb >> 1) * 4 + k / 4, q[0], q[1], q[2], q[3]);
                    }
                }
        return true;
    }
    return false;
}

bool load_sheet(const fs::path& file, int id_base, Sheet& s) {
    std::ifstream f(file, std::ios::binary);
    const std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    const uint32_t ntex = be32(d, 0), table = be32(d, 4), nspr = be32(d, 8), recs = be32(d, 12);
    if (d.size() < 16 || ntex == 0 || ntex > 64 || nspr > 1000) return false;
    for (uint32_t i = 0; i < ntex; ++i) {
        const size_t g = size_t(table) + 4 * ntex + be32(d, table + 4 * i) + 16;
        if (g + 16 > d.size() || std::memcmp(d.data() + g, "GVRT", 4) != 0) return false;
        auto t = std::make_shared<gpu::dev::UiTexture>();
        t->id = id_base + int(i);
        t->w = be16(d, g + 12), t->h = be16(d, g + 14);
        t->version = 1;
        if (t->w <= 0 || t->h <= 0 || t->w > 2048 || t->h > 2048 || !decode(d, g + 16, d[g + 11], t->w, t->h, t->px)) return false;
        s.tex.push_back(std::move(t));
    }
    for (uint32_t i = 0; i < nspr; ++i) {
        const size_t r = size_t(recs) + 0x20 * i;
        Sprite sp{int(be32(d, r)), be16(d, r + 0x18), be16(d, r + 0x1A), be16(d, r + 0x1C), be16(d, r + 0x1E)};
        if (sp.tex < 0 || size_t(sp.tex) >= s.tex.size()) sp.tex = -1;
        s.spr.push_back(sp);
    }
    return true;
}

Sheet g_mode_sheet, g_tr_sheet;  // TRAINING_MODE.gvx (set 0x123), TRAINING.gvx (set 0x121)
bool g_loaded = false, g_load_failed = false;
// The Combat Exercise card's picture as the Wii shows it: TRAINING_ENSYU cut to the card's shape (its mask sprite,
// MIS_STA_ICON_MASK01), scaled to the mask's height and centred -- a sprite of its own (g_card_pic).
int g_card_pic = -1;
void make_card_picture(Sheet& sh) {
    constexpr int kPic = 2, kMask = 48;
    if (sh.spr.size() <= size_t(kMask)) return;
    const Sprite& pp = sh.spr[kPic];
    const Sprite& mp = sh.spr[kMask];
    if (pp.tex < 0 || mp.tex < 0) return;
    const auto& pt = *sh.tex[size_t(pp.tex)];
    const auto& mt = *sh.tex[size_t(mp.tex)];
    const int w = mp.x1 - mp.x0, h = mp.y1 - mp.y0, pw = pp.x1 - pp.x0, ph = pp.y1 - pp.y0;
    if (w <= 0 || h <= 0 || pw <= 0 || ph <= 0) return;
    auto t = std::make_shared<gpu::dev::UiTexture>();
    t->id = 0x7A000020, t->w = w, t->h = h, t->version = 1, t->px.resize(size_t(w) * size_t(h));
    const float f = float(h) / float(ph), ox = (float(w) - float(pw) * f) / 2;
    auto at = [](const gpu::dev::UiTexture& tx, int x, int y) {
        return tx.px[size_t(std::clamp(y, 0, tx.h - 1)) * size_t(tx.w) + size_t(std::clamp(x, 0, tx.w - 1))];
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const uint32_t m = at(mt, mp.x0 + x, mp.y0 + y);
            // (bilinear from the picture)
            const float sx = (float(x) + 0.5f - ox) / f - 0.5f, sy = (float(y) + 0.5f) / f - 0.5f;
            const int x0 = int(std::floor(sx)), y0 = int(std::floor(sy));
            const float fx = sx - float(x0), fy = sy - float(y0);
            float c[4] = {};
            for (int k = 0; k < 4; ++k) {
                const uint32_t q = at(pt, pp.x0 + std::clamp(x0 + (k & 1), 0, pw - 1), pp.y0 + std::clamp(y0 + (k >> 1), 0, ph - 1));
                const float wt = ((k & 1) ? fx : 1 - fx) * ((k >> 1) ? fy : 1 - fy);
                for (int ch = 0; ch < 4; ++ch) c[ch] += wt * float((q >> (8 * ch)) & 0xFF);
            }
            const uint32_t a = uint32_t(c[3] * float(m >> 24) / 255.0f + 0.5f);
            t->px[size_t(y) * size_t(w) + size_t(x)] =
                uint32_t(c[0] + 0.5f) | uint32_t(c[1] + 0.5f) << 8 | uint32_t(c[2] + 0.5f) << 16 | std::min(a, 255u) << 24;
        }
    sh.tex.push_back(t);
    g_card_pic = int(sh.spr.size());
    sh.spr.push_back({int(sh.tex.size() - 1), 0, 0, w, h});
}
bool load() {
    if (g_loaded || g_load_failed) return g_loaded;
    const fs::path spr = "work/wiidata/files/spr";
    if (load_sheet(spr / "TRAINING_MODE.gvx", 0x7A000000, g_mode_sheet) && load_sheet(spr / "TRAINING.gvx", 0x7A000010, g_tr_sheet)) {
        make_card_picture(g_tr_sheet);
        // GSQUAD_TRAINING_DUMP_SPRITES=dir (testing): each TRAINING.gvx sprite as dir/NNN.ppm (over grey)
        if (const char* dd = std::getenv("GSQUAD_TRAINING_DUMP_SPRITES")) {
            std::error_code ec;
            fs::create_directories(dd, ec);
            for (size_t i = 0; i < g_tr_sheet.spr.size(); ++i) {
                const Sprite& sp = g_tr_sheet.spr[i];
                if (sp.tex < 0 || sp.x1 <= sp.x0 || sp.y1 <= sp.y0) continue;
                const auto& t = g_tr_sheet.tex[size_t(sp.tex)];
                char f[512];
                std::snprintf(f, sizeof f, "%s/%03zu.ppm", dd, i);
                if (FILE* o = std::fopen(f, "wb")) {
                    std::fprintf(o, "P6 %d %d 255\n", sp.x1 - sp.x0, sp.y1 - sp.y0);
                    for (int y = sp.y0; y < sp.y1; ++y)
                        for (int x = sp.x0; x < sp.x1; ++x) {
                            const uint32_t c = t->px[size_t(y) * size_t(t->w) + size_t(x)];
                            const unsigned a = c >> 24;
                            for (int k = 0; k < 3; ++k) std::fputc(int((((c >> (8 * k)) & 0xFF) * a + 70 * (255 - a)) / 255), o);
                        }
                    std::fclose(o);
                }
            }
        }
        return g_loaded = true;
    }
    std::fprintf(stderr, "[training] the Wii's Training pictures (spr/TRAINING*.gvx) aren't in the Wii import: import the Wii "
                         "files again (Game files page)\n");
    g_load_failed = true;
    return false;
}

// ---- Drawing: quads in the game's 640x480 screen, one command per texture change.
struct Draw {
    std::shared_ptr<gpu::dev::UiDraw> d = std::make_shared<gpu::dev::UiDraw>();
    std::map<int, std::shared_ptr<const gpu::dev::UiTexture>> used;
    float clip_ext = 0;  // (wide_fill: the command's clip reaches past the 4:3 screen, over the widescreen sides)
    bool add = false;    // additive drawing (the Wii's glows and lights)
    // The command for texture t (a new one when the texture, clip or blending changes): its first new vertex's index.
    gpu::dev::UiCmd* cmd(const std::shared_ptr<const gpu::dev::UiTexture>& t, uint16_t& base) {
        used[t->id] = t;
        if (d->cmds.empty() || d->cmds.back().tex != t->id || d->cmds.back().clip[0] != -clip_ext || d->cmds.back().add != add ||
            d->vtx.size() - d->cmds.back().vtx_off > 60000) {
            gpu::dev::UiCmd c{};
            c.add = add;
            c.clip[0] = -clip_ext, c.clip[1] = -clip_ext, c.clip[2] = 640 + clip_ext, c.clip[3] = 480 + clip_ext;
            c.tex = t->id;
            c.idx_off = uint32_t(d->idx.size()), c.idx_count = 0, c.vtx_off = uint32_t(d->vtx.size());
            d->cmds.push_back(c);
        }
        base = uint16_t(d->vtx.size() - d->cmds.back().vtx_off);
        return &d->cmds.back();
    }
    void quad(const std::shared_ptr<gpu::dev::UiTexture>& t, float x0, float y0, float x1, float y1, float u0, float v0, float u1,
              float v1, uint32_t col) {
        if (!t) return;
        uint16_t b;
        auto* c = cmd(t, b);
        d->vtx.push_back({x0, y0, u0, v0, col});
        d->vtx.push_back({x1, y0, u1, v0, col});
        d->vtx.push_back({x1, y1, u1, v1, col});
        d->vtx.push_back({x0, y1, u0, v1, col});
        for (int k : {0, 1, 2, 0, 2, 3}) d->idx.push_back(uint16_t(b + k));
        c->idx_count += 6;
    }
    // One triangle (the target board's).
    void tri(const std::shared_ptr<const gpu::dev::UiTexture>& t, const gpu::dev::UiVert& a, const gpu::dev::UiVert& b,
             const gpu::dev::UiVert& e) {
        if (!t) return;
        uint16_t base;
        auto* c = cmd(t, base);
        d->vtx.push_back(a), d->vtx.push_back(b), d->vtx.push_back(e);
        for (int k : {0, 1, 2}) d->idx.push_back(uint16_t(base + k));
        c->idx_count += 3;
    }
    // Sprite n of a sheet with its top-left at (x, y), `scale` times its size (or w x h when given).
    void sprite(const Sheet& s, int n, float x, float y, float scale = 1, uint32_t col = 0xFFFFFFFF, float w = 0, float h = 0, bool flip = false) {
        if (n < 0 || size_t(n) >= s.spr.size() || s.spr[size_t(n)].tex < 0) return;
        const Sprite& p = s.spr[size_t(n)];
        const auto& t = s.tex[size_t(p.tex)];
        if (w <= 0) w = float(p.x1 - p.x0) * scale, h = float(p.y1 - p.y0) * scale;
        float u0 = float(p.x0) / float(t->w), u1 = float(p.x1) / float(t->w);
        if (flip) std::swap(u0, u1);
        quad(t, x, y, x + w, y + h, u0, float(p.y0) / float(t->h), u1, float(p.y1) / float(t->h), col);
    }
    // ... centred on (cx, cy).
    void centred(const Sheet& s, int n, float cx, float cy, float scale = 1, uint32_t col = 0xFFFFFFFF, bool flip = false) {
        if (n < 0 || size_t(n) >= s.spr.size()) return;
        const Sprite& p = s.spr[size_t(n)];
        sprite(s, n, cx - float(p.x1 - p.x0) * scale / 2, cy - float(p.y1 - p.y0) * scale / 2, scale, col, 0, 0, flip);
    }
    float width(const Sheet& s, int n, float scale = 1) const {
        return n >= 0 && size_t(n) < s.spr.size() ? float(s.spr[size_t(n)].x1 - s.spr[size_t(n)].x0) * scale : 0;
    }
    // A plain colour (a texel of a solid sprite): the backdrop.
    void fill(float x0, float y0, float x1, float y1, uint32_t col) {
        // (the middle texel of TRAINING_MODE sprite 21, a black octagon: solid)
        const Sprite& p = g_mode_sheet.spr[21];
        const auto& t = g_mode_sheet.tex[size_t(p.tex)];
        const float u = (float(p.x0 + p.x1) / 2) / float(t->w), v = (float(p.y0 + p.y1) / 2) / float(t->h);
        quad(t, x0, y0, x1, y1, u, v, u, v, col);
    }
    // A fill from colour a (left) to b (right).
    // A true colour (a white texel; fill() tints a black one): the crosshair.
    void solid(float x0, float y0, float x1, float y1, uint32_t col) {
        static const auto white = [] {
            auto t = std::make_shared<gpu::dev::UiTexture>();
            t->id = 0x7A1000FF, t->w = t->h = 1, t->version = 1, t->px = {0xFFFFFFFFu};
            return t;
        }();
        quad(white, x0, y0, x1, y1, 0.5f, 0.5f, 0.5f, 0.5f, col);
    }
    void fill_h(float x0, float y0, float x1, float y1, uint32_t a, uint32_t b) {
        fill(x0, y0, x1, y1, a);
        auto& v = d->vtx;
        v[v.size() - 3].col = b, v[v.size() - 2].col = b;  // (the quad's top-right, bottom-right)
    }
    // A fill over the whole window (the widescreen sides too).
    void wide_fill(uint32_t col) {
        clip_ext = 4000;
        fill(-4000, -4000, 4640, 4480, col);
        clip_ext = 0;
    }
    std::shared_ptr<const gpu::dev::UiDraw> done(uint64_t version) {
        for (const auto& [id, t] : used) d->textures.push_back(t);
        d->version = version;
        return d;
    }
};
uint32_t rgba(int r, int g, int b, int a = 255) { return uint32_t(r) | uint32_t(g) << 8 | uint32_t(b) << 16 | uint32_t(a) << 24; }
constexpr uint32_t kWhite = 0xFFFFFFFF;

// TRAINING_MODE.gvx sprites (set 0x123)
enum : int {
    kMapBg = 0, kTxtNoReticle = 1, kHelpCombat = 2, kHelpQuick = 3, kEmblem = 4, kBackTxt = 5, kCursorDot = 6,
    kTitleTraining = 16, kIconCombat = 17, kFrameRed = 18, kFrameSilver = 20, kBackPlateRed = 22, kTitleLine = 24,
    kNameCombat = 25, kNameQuick = 26, kNameShoot = 27, kIconShoot = 28, kIconQuick = 29, kHelpShoot = 31, kButtonBase = 32,
    kBackPlateLight = 33, kBackPlate = 34, kCornerUp = 7, kCornerDown = 8,
    kLightGreen = 19, kSpark = 6, kBarBase = 15, kTxtPoint = 23,
};
// TRAINING.gvx sprites (set 0x121)
enum : int {
    kTrLoadImg = 0, kTrMapBg = 3, kTrEnsyuPic = 2, kTrHelpReturn = 37, kTrHelpLevel = 35, kTrHelpLog = 36, kTrLevelSelect = 39, kTrHighScore = 40,
    kTrScoreLog = 41, kTrEnd = 60, kTrRetry = 61, kTrPlateYellow = 62, kTrPlateRed = 63, kTrPlateMetal = 64, kTrStart = 74,
    kTrBackTxt = 79, kTrBackLight = 80, kTrBackPlate = 81, kTrCombatName = 96, kTrArrow = 113, kTrLvTxt = 147,
    kTrCardRed = 46, kTrCardFrame = 47, kTrCardCover = 49, kTrNoise = 50, kTrLine = 42, kTrPt = 32,
    kTrLvDigit0 = 161,     // MIS_SEL_LV_TXT0 .. 9 = 161 down to 152
    kTrScoreNum0 = 181,    // SCORE_NUM0 .. 9 = 181 down to 172
    kTrScoreLv = 31,       // "Lv." small
    kTrScoreLvDigit0 = 120,  // SCORE_LV0..6 = 120 down to 114; 7, 8, 9 = 85, 84, 83
    kTrLog = 121, kTrP1 = 163, kTrP2 = 162,
};
int lv_digit(int d) { return kTrLvDigit0 - d; }
int score_digit(int d) { return kTrScoreNum0 - d; }
int score_lv_digit(int d) { return d <= 6 ? kTrScoreLvDigit0 - d : 85 - (d - 7); }

// ---- Input: what each player does on our screens (the raw controls; the game sees them let go).
struct Pointer {
    float x = 320, y = 240;
    bool on = false;                         // aimed at the screen
    bool shot = false, start = false, action = false;  // pressed this vblank
};
std::array<Pointer, 2> g_ptr;
std::array<bool, 2> g_joined{true, false};  // active players: P1 from the start, P2 once they press a button
std::array<io::GunState, 2> g_last{};
void read_input() {
    const io::CabinetState st = io::raw_state();
    for (int p = 0; p < 2; ++p) {
        const io::GunState& g = st.gun[p];
        Pointer& q = g_ptr[size_t(p)];
        io::aim_point(p, q.x, q.y);
        q.on = !g.offscreen && q.x >= 0 && q.x < 640 && q.y >= 0 && q.y < 480;
        q.shot = g.trigger && !g_last[size_t(p)].trigger;
        q.start = g.start && !g_last[size_t(p)].start;
        q.action = (g.change && !g_last[size_t(p)].change) || (g.pedal && !g_last[size_t(p)].pedal);
        g_last[size_t(p)] = g;
        if (q.shot || q.start || q.action) g_joined[size_t(p)] = true;
        q.on = q.on && g_joined[size_t(p)];  // (an inactive player's aim neither points at nor shoots anything)
    }
    // GSQUAD_TEST_AIM=x,y (testing): P1 aims there (on our screens) whatever the mouse does.
    static const char* taim = std::getenv("GSQUAD_TEST_AIM");
    if (float ax, ay; taim && std::sscanf(taim, "%f,%f", &ax, &ay) == 2) g_ptr[0].x = ax, g_ptr[0].y = ay, g_ptr[0].on = true;
    // GSQUAD_TEST_CLICKS=sec:x:y,... (testing): P1 shoots at (x, y) of the 640x480 screen at those run times; sec:shot
    // saves the window (work/training_shot.ppm).
    static const char* clicks = std::getenv("GSQUAD_TEST_CLICKS");
    if (clicks && *clicks) {
        double t;
        float x, y;
        char what[8] = {};
        if (std::sscanf(clicks, "%lf:%7[a-z]", &t, what) == 2 && !std::strcmp(what, "shot") && log::uptime() >= t) {
            static int shots = 0;  // (sec:shot -- the window as shown, overlays included; the 2nd on: _2, _3, ...)
            const std::string f = ++shots == 1 ? "work/training_shot.ppm" : "work/training_shot_" + std::to_string(shots) + ".ppm";
            gpu::request_window_shot(f.c_str());
            std::fprintf(stderr, "[training] %.2f s: test window shot\n", log::uptime());
            const char* n = std::strchr(clicks, ',');
            clicks = n ? n + 1 : "";
        } else if (std::sscanf(clicks, "%lf:%f:%f", &t, &x, &y) == 3 && log::uptime() >= t) {
            g_ptr[0] = {x, y, true, true, false, false};
            std::fprintf(stderr, "[training] %.2f s: test click %.0f,%.0f\n", log::uptime(), x, y);
            const char* n = std::strchr(clicks, ',');
            clicks = n ? n + 1 : "";
        }
    }
}
bool inside(const Pointer& p, float x0, float y0, float x1, float y1) { return p.on && p.x >= x0 && p.x < x1 && p.y >= y0 && p.y < y1; }

// ---- The Score Log (the Wii's: the last 5 runs and the best, with level and player; kept in RAM there, saved here).
struct LogEntry { long score = 0; int level = 0, player = 0; };
struct ScoreLog {
    std::vector<LogEntry> last;  // newest first, at most 5
    LogEntry best{-1, 0, 0};
};
ScoreLog g_log;
const char* kLogFile = "work/hdd/training_combat_log.txt";
void load_log() {
    std::ifstream f(kLogFile);
    std::string kind;
    LogEntry e;
    while (f >> kind >> e.score >> e.level >> e.player)
        if (kind == "best") g_log.best = e;
        else if (kind == "run" && g_log.last.size() < 5) g_log.last.push_back(e);
}
void save_log() {
    std::error_code ec;
    fs::create_directories(fs::path(kLogFile).parent_path(), ec);
    std::ofstream f(kLogFile);
    f << "best " << g_log.best.score << ' ' << g_log.best.level << ' ' << g_log.best.player << '\n';
    for (const auto& e : g_log.last) f << "run " << e.score << ' ' << e.level << ' ' << e.player << '\n';
}
void log_run(long score, int level, int player) {
    g_log.last.insert(g_log.last.begin(), {score, level, player});
    if (g_log.last.size() > 5) g_log.last.resize(5);
    if (score > g_log.best.score) g_log.best = {score, level, player};
    save_log();
}


// ---- The result's LEVEL row label (Training's own spr_anime_game.xts; see training.h).
// Sprite 187 of spr_anime_game.xts (texture 9, 1024x1024 DXT5, rows stored bottom-up) is "Event Clear Bonus", 150x30
// at x 309, record rows 365-395. "Level Bonus" is put together from its own letters: the big E with its upper arms
// taken off (an L), the small e, v, e, l of "Event" / "Clear", and "Bonus" -- right-aligned like the label.
void dxt5_texels(const uint8_t* b, uint8_t (*t)[4]) {
    const int a0 = b[0], a1 = b[1];
    uint64_t ab = 0;
    for (int i = 0; i < 6; ++i) ab |= uint64_t(b[2 + i]) << (8 * i);
    int al[8] = {a0, a1};
    if (a0 > a1) for (int i = 0; i < 6; ++i) al[2 + i] = ((6 - i) * a0 + (i + 1) * a1) / 7;
    else {
        for (int i = 0; i < 4; ++i) al[2 + i] = ((4 - i) * a0 + (i + 1) * a1) / 5;
        al[6] = 0, al[7] = 255;
    }
    const int c0 = b[8] | b[9] << 8, c1 = b[10] | b[11] << 8;
    const uint32_t cb = uint32_t(b[12]) | uint32_t(b[13]) << 8 | uint32_t(b[14]) << 16 | uint32_t(b[15]) << 24;
    int p[4][3];
    for (int k = 0; k < 2; ++k) {
        const int c = k ? c1 : c0;
        p[k][0] = ((c >> 11) & 31) * 255 / 31, p[k][1] = ((c >> 5) & 63) * 255 / 63, p[k][2] = (c & 31) * 255 / 31;
    }
    for (int i = 0; i < 3; ++i) p[2][i] = (2 * p[0][i] + p[1][i]) / 3, p[3][i] = (p[0][i] + 2 * p[1][i]) / 3;
    for (int k = 0; k < 16; ++k) {
        const int* c = p[(cb >> (2 * k)) & 3];
        t[k][0] = uint8_t(c[0]), t[k][1] = uint8_t(c[1]), t[k][2] = uint8_t(c[2]), t[k][3] = uint8_t(al[(ab >> (3 * k)) & 7]);
    }
}
constexpr int kLabelTex = 9, kLabelSprite = 187, kLabelX = 309, kLabelY = 365, kLabelW = 150, kLabelH = 30, kTexSize = 1024;
long g_range_obj = -1;  // (the range room's object index in mdl_stage1.bin's set, -1: none)
constexpr int kLabelVersion = 3;  // (the written files'; a newer one is written again. 2: the firing range room, 3: its light pools added on)
const fs::path kOverlay = "work/wiidata/training";

bool make_level_label(std::vector<uint8_t>& a) {
    auto le32 = [&](size_t o) { uint32_t v = 0; if (o + 4 <= a.size()) std::memcpy(&v, a.data() + o, 4); return v; };
    const uint32_t xpr = le32(4), ntex = le32(8), nspr = le32(16), rec = le32(20);
    if (le32(xpr) != 0x30525058 || ntex != 11 || nspr <= uint32_t(kLabelSprite)) return false;
    const size_t th = xpr + 12 + 20 * kLabelTex, r = rec + 0x20 * size_t(kLabelSprite);
    if (le32(th + 12) != 0x0aa10f2a || le32(r) != uint32_t(kLabelTex) ||
        le32(r + 0x18) != (uint32_t(kLabelX) | uint32_t(kLabelY) << 16) ||
        le32(r + 0x1C) != (uint32_t(kLabelX + kLabelW) | uint32_t(kLabelY + kLabelH) << 16))
        return false;
    const size_t data = size_t(xpr) + le32(xpr + 8) + le32(th + 4);
    if (data + size_t(kTexSize) * kTexSize > a.size()) return false;
    // The blocks under the label, decoded (rows stored bottom-up: label row y = stored row 1023 - (kLabelY + y)).
    const int bx0 = kLabelX / 4, bx1 = (kLabelX + kLabelW + 3) / 4, r0 = kTexSize - 1 - (kLabelY + kLabelH - 1), r1 = kTexSize - 1 - kLabelY;
    const int by0 = r0 / 4, by1 = r1 / 4 + 1, gw = (bx1 - bx0) * 4, gh = (by1 - by0) * 4;
    std::vector<std::array<uint8_t, 4>> grid(size_t(gw) * size_t(gh));
    auto block = [&](int bx, int by) { return a.data() + data + (size_t(by) * (kTexSize / 4) + size_t(bx)) * 16; };
    for (int by = by0; by < by1; ++by)
        for (int bx = bx0; bx < bx1; ++bx) {
            uint8_t t[16][4];
            dxt5_texels(block(bx, by), t);
            for (int k = 0; k < 16; ++k) std::memcpy(grid[size_t((by - by0) * 4 + k / 4) * size_t(gw) + size_t((bx - bx0) * 4 + k % 4)].data(), t[k], 4);
        }
    using Px = std::array<uint8_t, 4>;
    auto at = [&](int x, int y) -> Px& { return grid[size_t(r1 - y - by0 * 4) * size_t(gw) + size_t(kLabelX + x - bx0 * 4)]; };
    std::vector<Px> src(size_t(kLabelW) * kLabelH), out(size_t(kLabelW) * kLabelH, Px{0, 0, 0, 0});
    for (int y = 0; y < kLabelH; ++y)
        for (int x = 0; x < kLabelW; ++x) src[size_t(y * kLabelW + x)] = at(x, y);
    auto S = [&](int x, int y) { return src[size_t(y * kLabelW + x)]; };
    // L: the E's columns 0-12, its arms above the bottom one taken off, the stem's right outline drawn down.
    std::vector<Px> L(size_t(13) * kLabelH);
    for (int y = 0; y < kLabelH; ++y)
        for (int x = 0; x < 13; ++x) L[size_t(y * 13 + x)] = x >= 8 && y < 20 ? Px{0, 0, 0, 0} : S(x, y);
    for (int y = 3; y < 20; ++y) L[size_t(y * 13 + 8)] = S(2, y), L[size_t(y * 13 + 9)] = S(1, y);
    struct Piece { int x0, x1, overlap; };  // (columns of the label; the small letters' rows above 9 left out)
    const Piece pieces[] = {{20, 29, 1}, {11, 21, 1}, {20, 29, 1}, {62, 69, 1}, {94, 148, -3}};
    std::vector<Px> line(size_t(kLabelW) * kLabelH, Px{0, 0, 0, 0});
    auto put = [&](int dx, int y, const Px& p) {
        if (dx >= 0 && dx < kLabelW && p[3] > line[size_t(y * kLabelW + dx)][3]) line[size_t(y * kLabelW + dx)] = p;
    };
    int x = 0;
    for (int y = 0; y < kLabelH; ++y)
        for (int c = 0; c < 13; ++c) put(c, y, L[size_t(y * 13 + c)]);
    x = 13;
    for (const Piece& p : pieces) {
        x -= p.overlap;
        for (int y = 0; y < kLabelH; ++y)
            for (int c = p.x0; c < p.x1; ++c)
                if (p.x0 >= 90 || y >= 9) put(x + c - p.x0, y, S(c, y));
        x += p.x1 - p.x0;
    }
    const int shift = kLabelW - 1 - x;  // (right-aligned: the label ends where "Event Clear Bonus" did)
    for (int y = 0; y < kLabelH; ++y)
        for (int c = 0; c < kLabelW; ++c) out[size_t(y * kLabelW + c)] = c - shift >= 0 && c - shift < kLabelW ? line[size_t(y * kLabelW + c - shift)] : Px{0, 0, 0, 0};
    for (int y = 0; y < kLabelH; ++y)
        for (int c = 0; c < kLabelW; ++c) at(c, y) = out[size_t(y * kLabelW + c)];
    for (int by = by0; by < by1; ++by)
        for (int bx = bx0; bx < bx1; ++bx) {
            uint8_t t[16][4];
            for (int k = 0; k < 16; ++k) std::memcpy(t[k], grid[size_t((by - by0) * 4 + k / 4) * size_t(gw) + size_t((bx - bx0) * 4 + k % 4)].data(), 4);
            ninja::dxt5_block(t, block(bx, by));
        }
    return true;
}
std::vector<uint8_t> read_all(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<uint8_t>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
fs::path media_dir() {
    const char* root = std::getenv("GSQUAD_GAME_DIR");
    return (root && *root ? fs::path(root) : fs::path("work/fs")) / "media";
}
// The Training menus' music, as the Wii's (matched against a recording of it): the menu bgm018, the Combat Exercise's
// level select and loading picture bgm013 (the arcade's mission select tune) -- media/adx files of the arcade, decoded here (CRI ADX: 18-byte frames of 32 4-bit samples per channel, a 2-pole predictor from the header's high-pass
// frequency) to 48 kHz stereo for the APU's own music (the game is held behind the menus). Its loop: the header's.
std::shared_ptr<const audio::apu::HostTrack> load_track(const char* name) {
    const std::vector<uint8_t> a = read_all(media_dir() / "adx" / name);
    auto be16 = [&](size_t o) { return o + 2 <= a.size() ? unsigned(a[o] << 8 | a[o + 1]) : 0u; };
    auto be32 = [&](size_t o) { return be16(o) << 16 | be16(o + 2); };
    if (a.size() < 0x40 || a[0] != 0x80 || a[4] != 3 || a[5] != 18 || a[6] != 4 || a[0x13] != 0) return nullptr;  // (plain ADX only)
    const unsigned ch = a[7], rate = be32(8), total = be32(12), hp = be16(16), ver = a[0x12];
    const size_t data = be16(2) + 4;
    if (ch < 1 || ch > 2 || !rate) return nullptr;
    const size_t lo = ver == 4 ? 0x24 : 0x18;  // (the loop record: v4 has 12 more bytes before it)
    const unsigned loop_on = be32(lo), loop_from = loop_on ? be32(lo + 4) : 0;
    const double sq2 = std::sqrt(2.0), x = sq2 - std::cos(2.0 * 3.14159265358979 * hp / rate), y = sq2 - 1.0;
    const double c = (x - std::sqrt((x + y) * (x - y))) / y;
    const int c1 = int(std::floor(c * 8192.0)), c2 = int(std::floor(c * c * -4096.0));
    std::vector<float> pcm(size_t(total) * 2);
    int h1[2] = {}, h2[2] = {};
    for (size_t f = 0; f * 32 < total; ++f)
        for (unsigned k = 0; k < ch; ++k) {
            const size_t b = data + (f * ch + k) * 18;
            if (b + 18 > a.size() || be16(b) == 0x8001) goto done;  // (the end marker)
            const int scale = int(be16(b)) + 1;
            for (int i = 0; i < 32 && f * 32 + size_t(i) < total; ++i) {
                int n = (a[b + 2 + size_t(i / 2)] >> (i & 1 ? 0 : 4)) & 15;
                if (n & 8) n -= 16;
                const int v = std::clamp(n * scale + ((c1 * h1[k] + c2 * h2[k]) >> 12), -32768, 32767);
                h2[k] = h1[k], h1[k] = v;
                const float fv = float(v) / 32768.0f;
                pcm[(f * 32 + size_t(i)) * 2] = fv;
                if (ch == 1 || k == 1) pcm[(f * 32 + size_t(i)) * 2 + 1] = fv;
                if (ch == 1) pcm[(f * 32 + size_t(i)) * 2] = fv;
            }
        }
done:
    // to 48 kHz (linear)
    auto tr = std::make_shared<audio::apu::HostTrack>();
    std::vector<float>& out = tr->pcm;
    const size_t n48 = size_t(double(total) * 48000.0 / rate);
    out.resize(n48 * 2);
    for (size_t i = 0; i < n48; ++i) {
        const double t = double(i) * rate / 48000.0;
        const size_t j = std::min<size_t>(size_t(t), total - 1), j1 = std::min<size_t>(j + 1, total - 1);
        const float u = float(t - double(j));
        for (int k = 0; k < 2; ++k) out[i * 2 + size_t(k)] = (pcm[j * 2 + size_t(k)] * (1 - u) + pcm[j1 * 2 + size_t(k)] * u) * 0.55f;
    }  // (x 0.55: the level the game plays its music at, measured against its mission select)
    tr->loop_from = size_t(double(loop_from) * 48000.0 / rate);
    std::fprintf(stderr, "[training] music %s: %u samples at %u Hz, loop from %u\n", name, total, rate, loop_from);
    return tr;
}
std::mutex g_music_m;
std::shared_ptr<const audio::apu::HostTrack> g_track_menu, g_track_combat, g_track_match_load, g_track_match;
void load_music() {
    auto m = load_track("bgm018.adx"), c = load_track("bgm013.adx");
    // (the Shooting Match's, as the Wii's: bgm110 on its loading picture, bgm016 while it runs)
    auto ml = load_track("bgm110.adx"), mm = load_track("bgm016.adx");
    std::lock_guard lk(g_music_m);
    g_track_menu = m, g_track_combat = c, g_track_match_load = ml, g_track_match = mm;
}
// The menus' sounds, as the Wii's (snd/system_se.csb of the Wii import: the cursor on a choice, a choice made), and the
// Shooting Match's (system_se: panels opening / closing, the 3-2-1 beeps, the clock's last seconds and the result's
// count, a result row coming up; se_sansou.csb: the door kick under its "Quit").
constexpr unsigned kQMedalAt = 34;  // Quick Hit: vblanks into the stage table until the newest medal comes in (its sound 10 later)
enum Sound { kSndCursor, kSndChoose, kSndWindow, kSndCount, kSndTime, kSndRow, kSndKick, kSndBuzz, kSndMedal, kSndN };
std::mutex g_snd_m;
std::shared_ptr<const std::vector<float>> g_snd[kSndN];
void load_sounds() {
    std::map<std::string, std::vector<int16_t>> all;
    for (const char* f : {"system_se", "se_sansou"})
        try {  // (missing -- an import made before the file was copied -- or unreadable: no sounds, no stop)
            const fs::path file = fs::path("work/wiidata/files/snd") / (std::string(f) + ".csb");
            if (std::error_code ec; fs::exists(file, ec)) all.merge(ninja::csb_sounds(file, std::string("/") + f + "/"));
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[training] sounds (%s): %s\n", f, e.what());
        }
    // GSQUAD_TRAINING_DUMP_SOUNDS=dir (testing): every sound read, as raw mono s16 at 22.05 kHz
    if (const char* dd = std::getenv("GSQUAD_TRAINING_DUMP_SOUNDS")) {
        std::error_code ec;
        fs::create_directories(dd, ec);
        for (const auto& [nm, pcm] : all)
            if (FILE* o = std::fopen((fs::path(dd) / (nm + ".raw")).string().c_str(), "wb")) std::fwrite(pcm.data(), 2, pcm.size(), o), std::fclose(o);
    }
    const char* names[kSndN] = {"select_cursol_ido.wav", "select_kettei.wav", "window_open_close_012.wav", "select_count_down.wav",
                                "event_time_count_down.wav", "clear_hyouji_1.wav", "door_kick.wav",
                                "sippai_buzzer_02.wav", "syoukaku_item_get.wav"};
    int n = 0;
    for (int k = 0; k < kSndN; ++k) {
        const auto it = all.find(names[k]);
        if (it == all.end() || it->second.empty()) continue;
        const std::vector<int16_t>& m = it->second;  // (22.05 kHz mono -> 48 kHz stereo)
        auto out = std::make_shared<std::vector<float>>(size_t(double(m.size()) * 48000 / 22050) * 2);
        for (size_t i = 0; i < out->size() / 2; ++i) {
            const double t = double(i) * 22050 / 48000;
            const size_t j = std::min(size_t(t), m.size() - 1), j1 = std::min(j + 1, m.size() - 1);
            const float u = float(t - double(j)), v = (float(m[j]) * (1 - u) + float(m[j1]) * u) / 32768.0f * 0.8f;
            (*out)[2 * i] = (*out)[2 * i + 1] = v;
        }
        std::lock_guard lk(g_snd_m);
        g_snd[k] = out;
        ++n;
    }
    std::fprintf(stderr, "[training] sounds: %d of %d loaded\n", n, int(kSndN));
}
void sound(Sound k) {
    std::shared_ptr<const std::vector<float>> p;
    {
        std::lock_guard lk(g_snd_m);
        p = g_snd[k];
    }
    audio::apu::host_sfx(p);
}
// The cursor sound when the aim moves onto a choice (another one than before).
void hover_sound(int& last, int now) {
    if (now >= 0 && now != last) sound(kSndCursor);
    last = now;
}
// Texture 9's bytes in an .xts (for the renderer's texture rules, which know the shipped one by content).
std::vector<uint8_t> label_texture(const std::vector<uint8_t>& a) {
    auto le32 = [&](size_t o) { uint32_t v = 0; if (o + 4 <= a.size()) std::memcpy(&v, a.data() + o, 4); return v; };
    const uint32_t xpr = le32(4);
    const size_t at = size_t(xpr) + le32(xpr + 8) + le32(xpr + 12 + 20 * kLabelTex + 4);
    if (at + size_t(kTexSize) * kTexSize > a.size()) return {};
    return std::vector<uint8_t>(a.begin() + ptrdiff_t(at), a.begin() + ptrdiff_t(at + size_t(kTexSize) * kTexSize));
}

// ---- The screens.
enum class Screen { kNone, kMenu, kLevel, kRetry, kLoading, kBlack, kMatch };  // (kMatch: the Shooting Match's, over the running game)
Screen g_screen = Screen::kNone;
bool g_playing = false;
int g_level = 0;   // 0..15 (Lv.1..16)
int g_player = 0;  // who plays the exercise (who pressed START)
int g_hover_menu = -1, g_hover_level = -1;
uint64_t g_version = 1;
// The screens' animations (seconds, log::uptime()): when the screen opened; the menu button picked and when.
double g_open_t = 0, g_pick_t = 0, g_hover_t = 0;
int g_pick = -1, g_hover_was = -1;
int g_hover_sounded = -1;  // (the choice the cursor sound was last made for)
double now() { return log::uptime(); }
float clamp01(double v) { return float(std::clamp(v, 0.0, 1.0)); }
float ease_out(float v) { return 1 - (1 - v) * (1 - v); }
// The screen coming in from black (every screen of ours).
void fade_in(Draw& d, double from = 0, double len = 0.3) {
    if (const float k = 1 - clamp01((now() - g_open_t - from) / len); k > 0) d.wide_fill(rgba(0, 0, 0, int(255 * k)));
}

void backdrop(Draw& d, const Sheet& s, int map, int alpha = 110, uint32_t base = rgba(28, 30, 52)) {
    d.wide_fill(rgba(0, 0, 0));
    d.fill(0, 0, 640, 480, base);
    d.sprite(s, map, 0, 0, 1, rgba(255, 255, 255, alpha), 640, 480);
}
// Each active player's crosshair, as set in the launcher (style, size, colour, custom picture); the Wii's dot for a
// player whose crosshair is off (our screens need something to aim with).
bool active_player(int p) {
    float x, y;
    return g_joined[size_t(p)] && io::input::crosshair(p, x, y);
}
void dots(Draw& d) {
    const float sh = game_overlay::screen_height(), u = sh > 1 ? 480.0f / sh : 1.0f;  // (window pixels -> ours)
    for (int p = 0; p < 2; ++p) {
        const Pointer& q = g_ptr[size_t(p)];
        if (!q.on || !active_player(p)) continue;
        if (p != g_player && g_screen != Screen::kMenu) continue;  // (Combat Exercise screens: its player's alone)
        const gpu::CrosshairLook look = gpu::crosshair_look(p);
        if (!look.on) {
            d.centred(g_mode_sheet, kCursorDot, q.x, q.y, 1.6f, p == 0 ? rgba(255, 90, 90) : rgba(110, 160, 255));
            continue;
        }
        const float s = (sh > 1 ? sh : 480.0f) * look.size;  // (as the renderer's: 5% of the screen height across at 100%)
        if (look.custom)
            if (const auto* img = gpu::crosshair::get(p, std::max(8, int(s * 0.05f + 0.5f)))) {
                static std::array<std::shared_ptr<gpu::dev::UiTexture>, 2> tex;
                auto& t = tex[size_t(p)];
                if (!t || t->version != img->version || t->w != img->w || t->h != img->h) {
                    t = std::make_shared<gpu::dev::UiTexture>();
                    t->id = 0x7A100000 + p, t->w = img->w, t->h = img->h, t->version = img->version;
                    t->px.resize(img->px.size());
                    for (size_t k = 0; k < img->px.size(); ++k) {
                        const uint32_t c = img->px[k];  // 0xAARRGGBB -> r g b a bytes
                        t->px[k] = ((c >> 16) & 0xFF) | (c & 0xFF00) | ((c & 0xFF) << 16) | (c & 0xFF000000u);
                    }
                }
                const float w = float(img->w) * u, h = float(img->h) * u;
                d.quad(t, q.x - w / 2, q.y - h / 2, q.x + w / 2, q.y + h / 2, 0, 0, 1, 1, kWhite);
                continue;
            }
        // The standard crosshair: four arms (outlined) and a centre dot, in window pixels as the renderer draws it.
        const float arm = std::max(3.0f, std::round(s * 0.0183f)) * u, th = std::max(2.0f, std::round(s * 0.0045f)) * u,
                    gap = std::max(2.0f, std::round(s * 0.0067f)) * u, o = u;
        const uint32_t col = rgba(int(look.rgb >> 16) & 0xFF, int(look.rgb >> 8) & 0xFF, int(look.rgb) & 0xFF);
        const float arms[4][4] = {{q.x - gap - arm, q.y - th / 2, arm, th}, {q.x + gap, q.y - th / 2, arm, th},
                                  {q.x - th / 2, q.y - gap - arm, th, arm}, {q.x - th / 2, q.y + gap, th, arm}};
        for (const auto& a : arms) d.fill(a[0] - o, a[1] - o, a[0] + a[2] + o, a[1] + a[3] + o, rgba(0, 0, 0));
        for (const auto& a : arms) d.solid(a[0], a[1], a[0] + a[2], a[1] + a[3], col);
        d.solid(q.x - th / 2, q.y - th / 2, q.x + th / 2, q.y + th / 2, col);
    }
}
// A "Back" button (bottom right): plate, its light when aimed at.
constexpr float kBackX0 = 470, kBackY0 = 365, kBackX1 = 622, kBackY1 = 409;
void back_button(Draw& d, bool hover) {
    const Sheet& s = g_mode_sheet;
    d.sprite(s, kBackPlate, kBackX0, kBackY0, 1, kWhite, kBackX1 - kBackX0, kBackY1 - kBackY0);
    if (hover) {  // (aimed at: a red glow over the plate, as the Wii's buttons; the text stays white)
        d.add = true;
        d.sprite(s, kBackPlateRed, kBackX0, kBackY0, 1, rgba(255, 255, 255, 120), kBackX1 - kBackX0, kBackY1 - kBackY0);
        d.add = false;
    }
    d.centred(s, kBackTxt, (kBackX0 + kBackX1) / 2, (kBackY0 + kBackY1) / 2, 0.9f);
}

// The Training menu (laid out as the Wii's, from a picture of it): three buttons -- the picture on a green panel in a
// silver frame (red when aimed at) with silver corner pieces at its cut corners, the name inside at the bottom; the
// title at the top right over a red line, the subtitle below; the world map and the emblem behind.
struct MenuButton { int icon, name, help; bool ready; };
const MenuButton kMenu[3] = {{kIconShoot, kNameShoot, kHelpShoot, true}, {kIconQuick, kNameQuick, kHelpQuick, true},
                             {kIconCombat, kNameCombat, kHelpCombat, true}};
constexpr float kMenuY = 217, kMenuSize = 182;
float menu_x(int i) { return 108.0f + 212.0f * float(i); }
// The Wii's bottom bar: the help line between two red lines (the Wii Remote's icons before it left out).
void help_bar(Draw& d, int help, const Sheet& hs = g_mode_sheet, float x = 40, float y0 = 396, bool full = false) {
    const Sheet& s = g_mode_sheet;
    // (in widescreen the bar reaches halfway out over the sides, fading into their black; over the game -- full: --
    // right across)
    const float e = full ? std::ceil(game_overlay::screen_side()) : std::floor(game_overlay::screen_side() / 2);
    d.clip_ext = e;
    d.sprite(s, kBarBase, -e, y0, 1, kWhite, 640 + 2 * e, 50);
    if (e > 0 && !full) d.fill_h(-e, y0, 0, y0 + 50, rgba(0, 0, 0), rgba(0, 0, 0, 0)), d.fill_h(640, y0, 640 + e, y0 + 50, rgba(0, 0, 0, 0), rgba(0, 0, 0));
    d.clip_ext = 0;
    if (help < 0) d.sprite(s, kTxtPoint, x, y0, 1.0f);
    else d.sprite(hs, help, x, y0 + 25 - float(hs.spr[size_t(help)].y1 - hs.spr[size_t(help)].y0) / 2);
}
// A menu button's outline (the frame's middle line, around its centre; the cut corners top right and bottom left),
// counter-clockwise from the top left as the Wii's spark runs: the point at distance t along it.
void path_point(const float (*pts)[2], int n, float t, float& x, float& y) {  // (n segments, n + 1 points)
    float len = 0;
    for (int i = 0; i < n; ++i) len += std::hypot(pts[i + 1][0] - pts[i][0], pts[i + 1][1] - pts[i][1]);
    t = std::fmod(t, len);
    if (t < 0) t += len;
    for (int i = 0; i < n; ++i) {
        const float dx = pts[i + 1][0] - pts[i][0], dy = pts[i + 1][1] - pts[i][1], l = std::hypot(dx, dy);
        if (t <= l || i == n - 1) {
            const float f = std::min(1.0f, t / l);
            x = pts[i][0] + dx * f, y = pts[i][1] + dy * f;
            return;
        }
        t -= l;
    }
}
void frame_point(float t, float& x, float& y) {
    static const float pts[7][2] = {{-86, -85}, {-86, 37}, {-36, 87}, {87, 87}, {87, -35}, {35, -85}, {-86, -85}};
    path_point(pts, 6, t, x, y);
}
// The menu's animations (as the Wii's, timed from a video of it): the screen in from black; the corner pieces
// sliding in, then the buttons opening out from a line; aimed at: the red glow over the silver frame, the green
// light over the panel coming up, a white spark running round the frame; shot: the button pressed in and out with
// a growing ghost of itself, then the screen out to black and the next one.
constexpr double kMenuIntro = 0.5, kPickPress = 0.08, kPickFade = 0.8, kPickDone = 1.05;
void draw_menu(Draw& d) {
    const Sheet& s = g_mode_sheet;
    const double t = now() - g_open_t;
    backdrop(d, s, kMapBg, 190);
    d.centred(s, kEmblem, 320, 205, 0.76f, rgba(255, 255, 255, 110));
    d.sprite(s, kTitleTraining, 630 - 312 * 0.96f, 12, 0.96f);
    d.sprite(s, kTitleLine, 0, 62, 1, kWhite, 632, 4, true);  // (strong on the right, under the title)
    d.centred(s, kTxtNoReticle, 313, 83, 0.9f);
    const float corner_in = ease_out(clamp01((t - 0.15) / 0.25)), open = ease_out(clamp01((t - 0.3) / 0.15));
    for (int i = 0; i < 3; ++i) {
        const MenuButton& b = kMenu[i];
        const bool hover = g_hover_menu == i && g_pick < 0, picked = g_pick == i;
        const double u = picked ? now() - g_pick_t : 0;
        const float cx = menu_x(i), cy = kMenuY;
        // pressed in, out past its size, back
        float sc = 1;
        if (picked) sc = u < kPickPress ? 1 - 0.08f * float(u / kPickPress)
                       : u < 0.22 ? 0.92f + 0.12f * ease_out(float((u - kPickPress) / (0.22 - kPickPress)))
                       : 1.04f - 0.04f * clamp01((u - 0.22) / 0.15);
        const float sy = open;
        auto piece = [&](int n, float dx, float dy, float k, uint32_t c, float extra = 1) {
            if (n < 0 || size_t(n) >= s.spr.size() || sy <= 0) return;
            const Sprite& p = s.spr[size_t(n)];
            const float z = sc * extra, w = float(p.x1 - p.x0) * k * z, h = float(p.y1 - p.y0) * k * z * sy;
            d.sprite(s, n, cx + dx * z - w / 2, cy + dy * z * sy - h / 2, 1, c, w, h);
        };
        const uint32_t col = b.ready ? kWhite : rgba(110, 110, 110, 200);
        auto button = [&](uint32_t c, float extra) {
            piece(kButtonBase, 0, 0, 1.05f, c, extra);
            piece(b.icon, -4, -18, 1.0f, c, extra);
            piece(b.name, 6, 38, 0.95f, c, extra);
            piece(kFrameSilver, 0, 0, 1.0f, c, extra);
        };
        button(col, 1);
        // the corner pieces: in from outside
        const float off = 40 * (1 - corner_in);
        const uint32_t ccol = (col & 0x00FFFFFFu) | uint32_t(float(col >> 24) * corner_in) << 24;
        d.sprite(s, kCornerUp, cx + 39 * sc + off, cy - 91 * sc - off, sc, ccol);
        d.sprite(s, kCornerDown, cx - 91 * sc - off, cy + 39 * sc + off, sc, ccol);
        if (!hover && !picked) continue;
        if (hover && g_hover_was != i) g_hover_was = i, g_hover_t = now();
        const double h = picked ? g_pick_t - g_hover_t + u : now() - g_hover_t;
        d.add = true;
        // the green light (fading up, breathing), the red glow
        float green = 0.28f * clamp01(h / 0.5) * (0.8f + 0.2f * float(std::sin(h * 4.0)));
        float red = 1;
        if (picked) {
            const float out = 1 - clamp01((u - 0.5) / 0.25);
            green = std::max(green, 0.4f) * out, red = out;
            // the ghost: the button again, growing and fading
            if (const float v = clamp01((u - kPickPress) / 0.4); v < 1) {
                const uint32_t g = rgba(255, 255, 255, int(150 * (1 - v)));
                button(g, 1 + 0.25f * v);
                piece(kFrameRed, 0, 0, 1.0f, g, 1 + 0.25f * v);
            }
            piece(kFrameRed, 0, 0, 1.0f, rgba(255, 255, 255, int(255 * red * (1 - clamp01(u / 0.4)))), 1.06f);
        }
        piece(kLightGreen, 0, 0, 1.0f, rgba(255, 255, 255, int(255 * green)));
        piece(kFrameRed, 0, 0, 1.0f, rgba(255, 255, 255, int(255 * red)));
        // the spark and its short tail
        if (!picked || u < 0.5)
            for (int k = 0; k < 4; ++k) {
                float x, y;
                frame_point(float(h * 150.0) - float(k) * 5, x, y);
                d.centred(s, kSpark, cx + x * sc, cy + y * sc, 1.4f - 0.2f * float(k), rgba(255, 255, 255, 255 - 60 * k));
            }
        d.add = false;
    }
    if (g_hover_menu < 0 || g_pick >= 0) g_hover_was = -1;
    help_bar(d, g_pick >= 0 ? kMenu[g_pick].help : g_hover_menu >= 0 ? kMenu[g_hover_menu].help : -1);
    // (no Back: the Training menu is Training mode's home screen)
    fade_in(d);
    if (g_pick >= 0)
        if (const float k = clamp01((now() - g_pick_t - kPickFade) / (kPickDone - kPickFade)); k > 0) d.wide_fill(rgba(0, 0, 0, int(255 * k)));
    dots(d);
}

// The Combat Exercise level select, as the Wii's (laid out from a recording of it): the exercise's card on the left
// (its picture under a green-grid cover, the name at the top, "Lv. N" on the panel at its foot, green arrows blinking
// beside it: the Action button steps the level), High Score and the Log of the last five runs on the right, Back.
// Animations as the menu's: in from black, the card opening out from a line with static on its picture first; aimed
// at: the red glow and the spark round its frame; shot: pressed with a growing ghost, out to black, the loading picture.
constexpr float kCardCx = 170, kCardCy = 240, kCardK = 0.93f, kArrowY = 350, kArrowLx = 70, kArrowRx = 232;
constexpr double kLevelIntro = 0.9;
void number(Draw& d, long v, float right, float y, float scale, int (*digit)(int), float step) {  // right-aligned
    std::string t = std::to_string(std::max(0L, v));
    float x = right;
    for (auto it = t.rbegin(); it != t.rend(); ++it) {
        x -= step * scale;
        d.sprite(g_tr_sheet, digit(*it - '0'), x, y, scale);
    }
}
int score_big_digit(int d) { return 131 - d; }  // (TRAINING_SCORE_TXT0..9: the High Score's)
void draw_level(Draw& d) {
    const Sheet& s = g_tr_sheet;
    const double t = now() - g_open_t;
    backdrop(d, s, kTrMapBg);
    d.centred(s, kTrLevelSelect, 145, 36, 0.93f);
    d.sprite(g_mode_sheet, kTitleLine, 0, 56, 1, kWhite, 270, 4);
    // High Score and the Log: "Lv. N", the score, "pt" over a green line each
    d.centred(s, kTrHighScore, 369, 76, 0.82f);
    d.centred(s, kTrLog, 321, 167, 0.75f);
    auto row = [&](const LogEntry* e, float lvx, float cy, float line_x0, float line_x1, bool big) {
        d.sprite(s, kTrLine, line_x0, cy + 2, 1, kWhite, line_x1 - line_x0, 14);
        d.centred(s, kTrScoreLv, lvx, cy - 6, 0.75f);
        if (e && e->score >= 0) {
            const int l = e->level + 1;
            if (l >= 10) d.sprite(s, score_lv_digit(l / 10), lvx + 13, cy - 22, 0.75f);
            d.sprite(s, score_lv_digit(l % 10), lvx + (l >= 10 ? 26 : 13), cy - 22, 0.75f);
        }
        const long v = e && e->score >= 0 ? e->score : 0;
        if (big) number(d, v, 586, cy - 34, 0.85f, score_big_digit, 25);
        else number(d, v, 588, cy - 32, 1.05f, score_digit, 20);
        d.sprite(s, kTrPt, 590, cy - 26, 0.75f);
    };
    row(g_log.best.score >= 0 ? &g_log.best : nullptr, 391, 125, 287, 640, true);
    for (int i = 0; i < 5; ++i)
        row(size_t(i) < g_log.last.size() ? &g_log.last[size_t(i)] : nullptr, 426, 177 + 40.0f * float(i), 309, 624, false);
    back_button(d, g_hover_level == 3);
    // the card
    const bool hover = g_hover_level == 2 && g_pick < 0, picked = g_pick == 2;
    const double u = picked ? now() - g_pick_t : 0;
    float sc = 1;
    if (picked) sc = u < kPickPress ? 1 - 0.08f * float(u / kPickPress)
                   : u < 0.22 ? 0.92f + 0.12f * ease_out(float((u - kPickPress) / (0.22 - kPickPress)))
                   : 1.04f - 0.04f * clamp01((u - 0.22) / 0.15);
    const float sy = ease_out(clamp01((t - 0.25) / 0.15));
    auto piece = [&](int n, float dx, float dy, float k, uint32_t c, float extra = 1, bool flip = false) {
        if (n < 0 || size_t(n) >= s.spr.size() || sy <= 0) return;
        const Sprite& p = s.spr[size_t(n)];
        const float z = sc * extra, w = float(p.x1 - p.x0) * k * z, h = float(p.y1 - p.y0) * k * z * sy;
        d.sprite(s, n, kCardCx + dx * z - w / 2, kCardCy + dy * z * sy - h / 2, 1, c, w, h, flip);
    };
    const int lv = g_level + 1;
    auto card = [&](uint32_t c, float extra) {
        piece(kTrCardFrame, 0, 0, kCardK, c, extra);
        piece(kTrCombatName, 1, -98, 0.72f, c, extra);
        piece(kTrLvTxt, -54, 108, 0.95f, c, extra);
        if (lv >= 10) piece(lv_digit(lv / 10), -20, 106, 0.8f, c, extra), piece(lv_digit(lv % 10), 14, 106, 0.8f, c, extra);
        else piece(lv_digit(lv), -4, 106, 0.8f, c, extra);
    };
    if (t < 0.4 + 0.5) {  // (its picture comes up as static first)
        static int jitter = 0;
        ++jitter;
        piece(kTrNoise, 0, float(jitter % 3) - 1, kCardK, kWhite, 1, jitter & 2);
    } else piece(g_card_pic, 0, 0, kCardK, kWhite);
    piece(kTrCardCover, 0, 0, kCardK, kWhite);
    card(kWhite, 1);
    // the arrows, blinking (the Action button steps the level)
    if (t >= kLevelIntro && !picked && std::fmod(t - kLevelIntro, 0.4) < 0.25) {
        d.centred(s, kTrArrow, kArrowLx, kArrowY, g_hover_level == 0 ? 0.8f : 0.7f, kWhite, true);
        d.centred(s, kTrArrow, kArrowRx, kArrowY, g_hover_level == 1 ? 0.8f : 0.7f);
    }
    if (hover || picked) {
        if (hover && g_hover_was != 2) g_hover_was = 2, g_hover_t = now();
        const double h = picked ? g_pick_t - g_hover_t + u : now() - g_hover_t;
        const float red = picked ? 1 - clamp01((u - 0.5) / 0.25) : 1;
        d.add = true;
        if (picked)
            if (const float v = clamp01((u - kPickPress) / 0.4); v < 1) {
                const uint32_t g = rgba(255, 255, 255, int(150 * (1 - v)));
                card(g, 1 + 0.2f * v);
                piece(kTrCardRed, 0, 0, kCardK, g, 1 + 0.2f * v);
            }
        piece(kTrCardRed, 0, 0, kCardK, rgba(255, 255, 255, int(255 * red)));
        if (!picked || u < 0.5) {
            static const float path[12][2] = {{-69, -141}, {-94, -115}, {-94, 60}, {-80, 75}, {-91, 85}, {-91, 125}, {-82, 139},
                                              {44, 137},   {92, 90},    {92, -115}, {69, -141}, {-69, -141}};
            for (int k = 0; k < 4; ++k) {
                float x, y;
                path_point(path, 11, float(h * 150.0) - float(k) * 5, x, y);
                d.centred(g_mode_sheet, kSpark, kCardCx + x * kCardK * sc, kCardCy + y * kCardK * sc, 1.4f - 0.2f * float(k),
                          rgba(255, 255, 255, 255 - 60 * k));
            }
        }
        d.add = false;
    } else g_hover_was = -1;
    help_bar(d, kTrHelpLevel, s, 118, 418);
    fade_in(d);
    if (g_pick >= 0)
        if (const float k = clamp01((now() - g_pick_t - kPickFade) / (kPickDone - kPickFade)); k > 0) d.wide_fill(rgba(0, 0, 0, int(255 * k)));
    dots(d);
}

// Retry / End after a failed run (over the game's picture, dimmed).
void draw_retry(Draw& d) {
    const Sheet& s = g_tr_sheet;
    d.wide_fill(rgba(0, 0, 0, 150));
    for (int i = 0; i < 2; ++i) {
        const float cx = 200.0f + 240.0f * float(i), cy = 240;
        const bool hover = g_hover_level == i;
        d.centred(s, kTrPlateMetal, cx, cy, 1.15f);
        if (hover) d.add = true, d.centred(s, kTrPlateRed, cx, cy, 1.15f, rgba(255, 255, 255, 120)), d.add = false;  // (as Back)
        d.centred(s, i == 0 ? kTrRetry : kTrEnd, cx, cy, 0.75f);
    }
    dots(d);
}

enum class Game { kCombat, kShooting, kQuick };
bool range_game();  // (the Shooting Match or Quick Hit: on the firing range)
Game g_game = Game::kCombat;  // (what the game is started for)
void draw_match(Draw& d);  // (the Shooting Match's screen: below)
void draw_board(Draw& d);  // (its target board, drawn into the game's picture: game_overlay::set_scene)
bool board_ready();
void draw_quick(Draw& d);    // (Quick Hit's screen, and its targets in the game's picture)
void draw_qtargets(Draw& d);
bool quick_ready();

// The loading picture's opacity: it fades out into the mission once the arcade's own briefing has gone.
float g_loading_alpha = 1.0f;
float g_black_alpha = 1.0f;  // (the black's opacity: the Combat Exercise's end fades it in along the path)

void publish() {
    // The range's board goes into the game's picture, under the held gun (over it, it covered the gun).
    if (range_game() && board_ready() && (g_game != Game::kQuick || quick_ready()) && (g_screen == Screen::kMatch || g_screen == Screen::kLoading)) {
        Draw b;
        if (g_game == Game::kQuick) draw_qtargets(b);
        else draw_board(b);
        game_overlay::set_scene(b.done(++g_version));
    } else {
        game_overlay::set_scene(nullptr);
    }
    if (g_screen == Screen::kNone) {
        game_overlay::set(nullptr);
        return;
    }
    Draw d;
    switch (g_screen) {
        case Screen::kMenu: draw_menu(d); break;
        case Screen::kLevel: draw_level(d); break;
        case Screen::kRetry: draw_retry(d); break;
        case Screen::kMatch: g_game == Game::kQuick ? draw_quick(d) : draw_match(d); break;
        case Screen::kLoading: {
            if (g_game == Game::kShooting) draw_match(d);
            else if (g_game == Game::kQuick) draw_quick(d);  // (the range's board under the fading picture)
            // One layer, so that it all fades out evenly (a picture over a black fill, both fading, kept the
            // picture's 4:3 edge darker than the sides): the black sides, then the picture with its left and right
            // edges darkened into them by the vertex colours.
            const int a = int(255.0f * g_loading_alpha + 0.5f);
            d.clip_ext = 4000;
            d.fill(-4000, -4000, 0, 4480, rgba(0, 0, 0, a));
            d.fill(640, -4000, 4640, 4480, rgba(0, 0, 0, a));
            d.clip_ext = 0;
            if (size_t(kTrLoadImg) < g_tr_sheet.spr.size() && g_tr_sheet.spr[kTrLoadImg].tex >= 0) {
                const Sprite& p = g_tr_sheet.spr[kTrLoadImg];
                const auto& t = g_tr_sheet.tex[size_t(p.tex)];
                const float u0 = float(p.x0) / float(t->w), u1 = float(p.x1) / float(t->w);
                const float v0 = float(p.y0) / float(t->h), v1 = float(p.y1) / float(t->h);
                const auto u = [&](float x) { return u0 + (u1 - u0) * x / 640.0f; };
                const uint32_t dark = rgba(0, 0, 0, a), lit = rgba(255, 255, 255, a);
                constexpr float kEdge = 40;
                d.quad(t, 0, 0, kEdge, 480, u0, v0, u(kEdge), v1, dark);
                { auto& v = d.d->vtx; v[v.size() - 3].col = lit, v[v.size() - 2].col = lit; }
                d.quad(t, kEdge, 0, 640 - kEdge, 480, u(kEdge), v0, u(640 - kEdge), v1, lit);
                d.quad(t, 640 - kEdge, 0, 640, 480, u(640 - kEdge), v0, u1, v1, lit);
                { auto& v = d.d->vtx; v[v.size() - 3].col = dark, v[v.size() - 2].col = dark; }
            }
            break;
        }
        case Screen::kBlack:  // (a quick fade to black, as the Wii's cut)
            d.wide_fill(rgba(0, 0, 0, int(255.0f * g_black_alpha + 0.5f)));
            break;
        default: break;
    }
    game_overlay::set(d.done(++g_version));
}

// ---- The game side (set up in the exercise's part below).
void start_exercise();
void start_match();
void start_quick();
enum class Phase { kIdle, kStarting, kSelect, kRun, kCleared, kFailed, kExit };
void phase(Phase p);
Phase g_phase = Phase::kIdle;
bool g_result_started = false;  // (the arcade's mission result has begun: set by result_bonus)
// As the Wii (the user's video, 5:18.28-5:18.49): the door at the top of the stairs starts to swing open (path frame
// ~1606); once the room behind shows (the table) a 1/6 s fade to black; the stage clear behind the black.
constexpr float kFadeFrame = 1613.0f, kClearFrame = 1640.0f;  // (cleared once black; 1640 at the latest)
constexpr double kFadeVblanks = 10;
bool g_retry_after_exit = false;

void open(Screen s) {
    g_screen = s;
    g_hover_menu = g_hover_level = -1;
    g_open_t = now(), g_pick = -1, g_hover_was = -1, g_hover_sounded = -1;
    std::fprintf(stderr, "[training] %.2f s: screen %d\n", log::uptime(), int(s));
}

// Who shot what on each screen.
void run_menu() {
    if (g_pick >= 0) {  // (picked: its animation, then the next screen)
        if (now() - g_pick_t >= kPickDone) {
            if (g_pick == 0) start_match();
            else if (g_pick == 1) start_quick();
            else open(Screen::kLevel);
        }
        return;
    }
    hover_sound(g_hover_sounded, g_hover_menu);  // (last tick's)
    g_hover_menu = -1;
    if (now() - g_open_t < kMenuIntro) return;  // (still coming in)
    for (int p = 0; p < 2; ++p) {
        const Pointer& q = g_ptr[size_t(p)];
        int at = -1;
        for (int i = 0; i < 3; ++i)
            if (inside(q, menu_x(i) - kMenuSize / 2, kMenuY - kMenuSize / 2, menu_x(i) + kMenuSize / 2, kMenuY + kMenuSize / 2)) at = i;
        if (at >= 0 && !kMenu[at].ready) at = -1;  // dimmed: no frame, no shot
        if (at >= 0) g_hover_menu = at;
        if (!q.shot || at < 0) continue;
        sound(kSndChoose);
        g_player = p, g_pick = at, g_pick_t = now();  // (the Combat Exercise is one player's: who chose it)
        return;
    }
}
void run_level() {
    if (g_pick >= 0) {  // (the card shot: its animation, then the exercise)
        if (now() - g_pick_t >= kPickDone) g_game = Game::kCombat, start_exercise();
        return;
    }
    hover_sound(g_hover_sounded, g_hover_level);
    g_hover_level = -1;
    if (now() - g_open_t < kLevelIntro) return;  // (still coming in)
    for (int p = g_player; p == g_player; ++p) {  // (the exercise's player alone)
        const Pointer& q = g_ptr[size_t(p)];
        int at = -1;
        if (inside(q, kCardCx - 92, kCardCy - 135, kCardCx + 92, kCardCy + 135)) at = 2;
        if (inside(q, kArrowLx - 14, kArrowY - 22, kArrowLx + 10, kArrowY + 22)) at = 0;
        if (inside(q, kArrowRx - 10, kArrowY - 22, kArrowRx + 14, kArrowY + 22)) at = 1;
        if (inside(q, kBackX0, kBackY0, kBackX1, kBackY1)) at = 3;
        if (at >= 0) g_hover_level = at;
        // (the Action button steps the level up, as on the Wii)
        if (q.action) g_level = (g_level + 1) % 16, sound(kSndCursor);
        if (q.start) at = 2;
        else if (!q.shot || at < 0) continue;
        sound(at >= 2 ? kSndChoose : kSndCursor);
        if (at == 0) g_level = (g_level + 15) % 16;
        if (at == 1) g_level = (g_level + 1) % 16;
        if (at == 3) open(Screen::kMenu);
        if (at == 2) g_pick = 2, g_pick_t = now();
        return;
    }
}
void run_retry() {
    hover_sound(g_hover_sounded, g_hover_level);
    g_hover_level = -1;
    for (int p = g_player; p == g_player; ++p) {  // (the exercise's player alone)
        const Pointer& q = g_ptr[size_t(p)];
        int at = -1;
        for (int i = 0; i < 2; ++i)
            if (inside(q, 200.0f + 240.0f * float(i) - 110, 240 - 55, 200.0f + 240.0f * float(i) + 110, 240 + 55)) at = i;
        if (at >= 0) g_hover_level = at;
        if (!q.shot || at < 0) continue;
        sound(kSndChoose);
        if (g_phase == Phase::kFailed) {
            // (the game held behind the screen: let go, and out of the game first)
            g_retry_after_exit = at == 0;
            open(at == 0 ? Screen::kLoading : Screen::kMenu);
            phase(Phase::kExit);
        } else if (at == 0 && g_phase == Phase::kExit) g_retry_after_exit = true, open(Screen::kLoading);
        else if (at == 0) start_exercise();
        else open(Screen::kMenu);
        return;
    }
}

// ---- The exercise (the game side): the Wii's Combat Exercise (stage id 13 there) on the arcade's mission 1.
// The course: the restaurant, two routes (records {id, path, event list, next route, map section}) the arcade
// doesn't have, built here as the Wii has them: 0x4C = path 8 with the tail of route 9's event list (from its entry
// at path frame 1100; the camera jumps there at once), then 0x4D = path 9 with route 10's list up to the Time
// Attack (frame 1450) and a new end. get_stg_route_info (fn_00099ad0, the stage's first route) and
// get_route_from_index (fn_000999d0, ids 0..0x4B only) answer with them while the exercise runs.
// Flow: Start pressed for the player (the controls are ours otherwise) -> the Wii modes' short way to the mission
// select (hooks.cpp wii_next_state) -> the select ctrl (fn_000d07e0, its record: +4 panel, +0x50 step, +0x54[3]
// levels) commits mission 1 at the chosen level at once -> GameStart / GameLoop on our routes.
// Rules (as the Wii): the enemies' attack interval = the arcade's base x kLevelMul[level], no ramp over time
// (ene_reset_attack_interval fn_0006c680); the clear clock (the observer, task 0x29 +0 bit 1; +0x2C the frames)
// runs from the second route's start to the Time Attack's success; the Time Attack's time up = the run failed
// (Retry / End); dying by enemies never ends in game over (the continue countdown, record +0x19C, kept up).
// Success: the door opening, then our fade to black (from path frame 1613, 1/6 s); once black the stage is cleared (its slam ~0.85 s later, in the black) (player object +0x168 bit 0) -> the arcade's mission result ->
// back at the mission select the game is sent out (GameExit, state 34) and our level select comes back.
constexpr uint32_t kGw = 0x458460, kPlayers = 0x465A20, kPlayerStride = 0x1AC;
constexpr uint32_t kRoute9List = 0x2b07f8, kRoute10List = 0x2b0980;
constexpr float kLevelMul[16] = {1, 1, .75f, .75f, .75f, .5f, .5f, .5f, .5f, .25f, .25f, .25f, .25f, 0, 0, 0};
unsigned long g_phase_vb = 0, g_vb = 0;
uint32_t g_info = 0, g_route_a = 0, g_route_b = 0;  // pool memory

bool ram(uint32_t a) { return a >= 0x1000 && a < mem::kMemSize; }
uint32_t task_data(uint32_t id) {
    for (uint32_t t = 0x451030, n = 0; ram(t) && n < 512; t = rd<uint32_t>(t + 0x38), ++n)
        if (rd<uint32_t>(t) == id && rd<uint32_t>(t + 4) == id) return rd<uint32_t>(t + 0x10);
    return 0;
}
int flow() { return rd<int32_t>(kGw); }
void set_flow(int st) {  // fn_0007e090
    if (flow() != st) wr<int32_t>(kGw + 4, st);
}
uint32_t player_obj() {
    const uint32_t o = rd<uint32_t>(kPlayers + uint32_t(g_player) * kPlayerStride + 0xF4);
    return ram(o) ? o : 0;
}
void phase(Phase p) {
    g_phase = p, g_phase_vb = g_vb;
    std::fprintf(stderr, "[training] %.2f s, vblank %lu: phase %d (flow state %d)\n", log::uptime(), g_vb, int(p), flow());
}
void build_routes() {
    if (g_info) return;
    // Route 10's list up to `12 5ab <sound>` (word 118), then the Wii's end.
    constexpr uint32_t kKeep = 119;
    constexpr uint32_t kEnd[] = {0x00, 0x5dc, 0x10000, 0x09, 0x640, 0x10, 1, 0x11, 0x641, 0, 2, 5, 0x02, 0xffffffffu, 0x18, 0xffffffffu};
    // Route 9's list from its entry at frame 0x44C (words 78-96, to its end), as the Wii has it.
    constexpr uint32_t kTailFrom = 78, kTailTo = 97;
    const uint32_t na = kTailTo - kTailFrom;
    const uint32_t n = kKeep + uint32_t(std::size(kEnd));
    const uint32_t mem = kernel::mm::pool_alloc(12 + 2 * 0x14 + (n + na) * 4);
    if (!mem) return;
    g_info = mem, g_route_a = mem + 12, g_route_b = mem + 12 + 0x14;
    const uint32_t list_b = mem + 12 + 2 * 0x14, list_a = list_b + n * 4;
    for (uint32_t i = 0; i < kKeep; ++i) wr<uint32_t>(list_b + i * 4, rd<uint32_t>(kRoute10List + i * 4));
    for (uint32_t i = 0; i < std::size(kEnd); ++i) wr<uint32_t>(list_b + (kKeep + i) * 4, kEnd[i]);
    for (uint32_t i = kTailFrom; i < kTailTo; ++i) wr<uint32_t>(list_a + (i - kTailFrom) * 4, rd<uint32_t>(kRoute9List + i * 4));
    if (rd<uint32_t>(kRoute9List + kTailFrom * 4) != 0x11 || rd<uint32_t>(kRoute9List + kTailFrom * 4 + 4) != 0x44c ||
        rd<uint32_t>(kRoute9List + (kTailTo - 2) * 4) != 0x18 || rd<uint32_t>(kRoute10List + 113 * 4) != 0x5aa)
        std::fprintf(stderr, "[training] route lists not as expected\n");
    // (The records' own ids are the normal routes' (9, 10), the next-route link 0x4D: what the stage is drawn and lit
    // by -- the area table by route id and path frame, osoaClipArea -- knows 9 and 10 only; the Wii added its ids.)
    const uint32_t a[5] = {9, 8, list_a, 0x4d, 7}, b[5] = {10, 9, list_b, 0xffffffffu, 0xffffffffu};
    for (uint32_t i = 0; i < 5; ++i) wr<uint32_t>(g_route_a + i * 4, a[i]), wr<uint32_t>(g_route_b + i * 4, b[i]);
    wr<uint32_t>(g_info, g_route_a), wr<uint32_t>(g_info + 4, 0), wr<uint32_t>(g_info + 8, 0);
}
bool exercising() { return g_phase == Phase::kSelect || g_phase == Phase::kRun || g_phase == Phase::kCleared; }
void obs_clock(bool on) {
    const uint32_t w = task_data(0x29);
    if (!ram(w)) return;
    const uint8_t b = rd<uint8_t>(w);
    wr<uint8_t>(w, on ? uint8_t(b | 2) : uint8_t(b & ~2));
}
// The Time Attack's result (QTE slot 0: task 0x33 data + 4; +0 bit 0 in use, +0xC -1 pending / 0 failed / 1 done).
// A Time Attack's time ran out (any QTE slot: task 0x33 data + 4 + slot * 0x98, +0 bit 0 in use, +0x24 its init
// fn_000ada60 = the time attack's; +0x94 its private data: +0 frames left, +4 total, +8 time-up flag). On the Wii the
// exercise's time attacks end the run at once (1000 damage, then Retry / End).
// GSQUAD_TRAINING_HOLD_CLOCK=1 (testing): their time never runs down.
bool time_attack_up() {
    static const bool hold = std::getenv("GSQUAD_TRAINING_HOLD_CLOCK") != nullptr;
    const uint32_t d = task_data(0x33);
    if (!ram(d)) return false;
    for (uint32_t i = 0; i < 8; ++i) {
        const uint32_t q = d + 4 + i * 0x98;
        if (!(rd<uint32_t>(q) & 1) || rd<uint32_t>(q + 0x24) != 0x000ada60) continue;
        const uint32_t pv = rd<uint32_t>(q + 0x94);
        if (!ram(pv)) continue;
        if (hold) wr<int32_t>(pv, rd<int32_t>(pv + 4));
        if (rd<int32_t>(pv + 8) != 0) return true;
    }
    return false;
}
int qte_result() {
    const uint32_t d = task_data(0x33);
    if (!ram(d) || !(rd<uint32_t>(d + 4) & 1)) return -1;
    return rd<int32_t>(d + 4 + 0xC);
}

// ---- The firing range (Shooting Match, Quick Hit): mission 1 started as for the exercise, but the scene holds only the
// range's room (ninja::convert_range: appended to the stage set), no props (oso area), no route events, the path still,
// and the camera pinned where the Wii puts it: (0, 1.5, 0) looking down -z, fov 60 degrees (Wii 0x801a79e4).
bool g_range = false;
uint32_t g_range_mem = 0;  // pool: [0] the scene list {room, -1}, [8] position, [0x14] rotation, [0x20] interest
uint32_t g_scene_saved = 0;
constexpr uint32_t kSceneTable = 0x2D50D0, kLightTable = 0x2DF258;  // (by stage id; mission 1 = 0)
uint32_t g_light_saved = 0;
constexpr uint32_t kAmbientLight = 0x45B4D0 + 32 * 0x74;  // (light 32 = the scene ambient; lights 0x74 each, D3DLIGHT8 at +8: ambient +0x2C)
float g_ambient_saved[3] = {};  // (by stage id: mission 1 = stage 0)
void range_set(bool on) {
    if (on == g_range) return;
    if (on) {
        if (g_range_obj < 0) return;
        if (!g_range_mem) g_range_mem = kernel::mm::pool_alloc(0x60);
        if (!g_range_mem) return;
        wr<uint32_t>(g_range_mem, 0x00040000u | uint32_t(g_range_obj)), wr<uint32_t>(g_range_mem + 4, 0xFFFFFFFFu);
        const float v[9] = {0, 1.5f, 0, 0, 0, 0, 0, 1.5f, -1};
        for (int i = 0; i < 9; ++i) wr<float>(g_range_mem + 8 + 4 * uint32_t(i), v[i]);
        g_scene_saved = rd<uint32_t>(kSceneTable);
        wr<uint32_t>(kSceneTable, g_range_mem);
        // Its lights: the stage's light list (scnobj_light_table, by stage; records {object, count, light numbers[8]})
        // has no record for the appended room (unlit = black but for the material's emissive): light 32, as every
        // stage piece has. Light 32 is the scene ambient (flag 0x08: fn_000885D0 -> D3DRS_AMBIENT from its ambient
        // colour); the room's materials take ambient and diffuse from the vertex colour, so a white ambient = the Wii's
        // unlit look (texture x baked vertex colour). range_light() keeps it white while the range runs.
        const uint32_t l = g_range_mem + 0x40;
        wr<uint32_t>(l, 0x00040000u | uint32_t(g_range_obj)), wr<uint32_t>(l + 4, 1);
        wr<uint32_t>(l + 8, 0xFFFFFF20u), wr<uint32_t>(l + 12, 0xFFFFFFFFu);
        wr<uint32_t>(l + 16, 0xFFFFFFFFu);
        g_light_saved = rd<uint32_t>(kLightTable);
        wr<uint32_t>(kLightTable, l);
        for (uint32_t k = 0; k < 3; ++k) g_ambient_saved[k] = rd<float>(kAmbientLight + 0x2C + 4 * k);
    } else {
        wr<uint32_t>(kSceneTable, g_scene_saved);
        wr<uint32_t>(kLightTable, g_light_saved);
        for (uint32_t k = 0; k < 3; ++k) wr<float>(kAmbientLight + 0x2C + 4 * k, g_ambient_saved[k]);
    }
    g_range = on;
    gpu::pgraph::glb::hide_hud(on ? 1 : 0);
    std::fprintf(stderr, "[training] firing range %s\n", on ? "on" : "off");
}
void range_light() {
    if (!g_range) return;
    // (0.55: the Wii's picture -- its ceiling and floor about as dark; 1 would be the baked colours as they are)
    static const float a = std::getenv("GSQUAD_TEST_RANGE_AMB") ? std::strtof(std::getenv("GSQUAD_TEST_RANGE_AMB"), nullptr) : 0.55f;
    for (uint32_t k = 0; k < 3; ++k) wr<float>(kAmbientLight + 0x2C + 4 * k, a);
}
bool range_oso_area(Cpu& c) {  // fn_00095a30(stage, edx route) -> the route's prop area: none on the range
    if (!g_range) return false;
    c.eax = 0;
    c.esp += 4;
    return true;
}
bool range_camera(Cpu& c, uint32_t entry) {  // set_camera_normal(pos*, rot*) / set_camera_lookat(pos*, interest*, roll)
    if (!g_range) return false;
    wr<uint32_t>(c.esp + 4, g_range_mem + 8);
    if (entry == 0x00028c00) wr<uint32_t>(c.esp + 8, g_range_mem + 0x14);
    else wr<uint32_t>(c.esp + 8, g_range_mem + 0x20), wr<float>(c.esp + 12, 0.0f);
    return false;
}
bool range_fov(Cpu& c) {  // set_camera_fovx(float radians)
    // (60 degrees over the 4:3 picture, as the Wii's camera: f = 554 in 640 units)
    static const float fov = std::getenv("GSQUAD_TEST_RANGE_FOV") ? std::strtof(std::getenv("GSQUAD_TEST_RANGE_FOV"), nullptr) * 0.017453293f : 1.0471976f;
    if (g_range) wr<float>(c.esp + 4, fov);
    return false;
}

void end_exercise(bool retry);
// ---- The Shooting Match (the Wii's Training "Shooting Match", its unit 0x801a79e4..): on the firing range (range_set),
// each joined player in turn: the instructions (Action to go on), 3-2-1-START, then 10 shots in 10 s at the target
// board 6 m away; "PLAYER n" / "Quit", the board flown up to the camera with its holes, the result (Score, Shot speed =
// the time left, Total = Score x the seconds left when more than one is left); after the last player the rank table,
// then Retry (the other board) / End. The Wii's logic runs at 30 ticks a second: its tick counts are doubled here.
// The game itself runs on behind (mission 1 with nothing in it, the camera pinned): the players' shots are the game's
// (its gun sounds, recoil), each one scored here from where it was aimed (shot()); the board, its holes and the
// screens are ours, drawn over the game's picture (the Wii's own target models and sprites).
enum class MP { kOff, kSetup, kInstr, kInstrClose, kCount, kShoot, kTail, kEndText, kZoom, kResult, kResultWait, kResultClose,
                kRankIn, kRank, kChoose, kChosen };
struct MatchPlayer { bool played = false; long score = 0, total = 0; int left = 0; };  // (left: vblanks on the clock)
struct Hole { float x, y; };
struct Match {
    MP step = MP::kOff;
    unsigned long step_vb = 0;
    int board = 0;           // 0 the square board, 1 the tall one (Retry switches)
    int cur = 0;             // whose turn
    unsigned players = 1;    // who plays (bit per player)
    int shots = 0, hits = 0; // this turn's
    long score = 0;
    int clock = 600;         // vblanks left (10 s)
    bool clock_on = false;
    int tail = 0;            // (the clock runs 4 Wii ticks on after the round ends)
    float z = -6.0f;         // the board's place (its zoom)
    std::vector<Hole> holes;
    std::array<MatchPlayer, 2> res{};
    int rows = 0;            // result rows shown (1 Score, 2 Shot speed, 3 Total)
    long shown_total = 0;
    int choice = -1, hover = -1, hover_sounded = -1;
} g_m;
unsigned long since() { return g_vb - g_m.step_vb; }
void mstep(MP s) {
    g_m.step = s, g_m.step_vb = g_vb;
}

// The boards: the Wii's models (objset_oso_training.gos 0 / 40) as triangles with their texture coordinates kept inside
// 0..1 (the Wii repeats its textures; ours are clamped: each triangle is cut at the repeat lines), drawn far to near.
struct BoardTri { float x[3], y[3], z[3], u[3], v[3]; uint32_t col[3]; int tex; float mz; };
struct Board { std::vector<BoardTri> tris; float face = 0; };
std::array<Board, 2> g_boards;
std::vector<std::shared_ptr<gpu::dev::UiTexture>> g_board_tex;  // mato, mato_parts, mato_long; the hole
Sheet g_ag_sheet;  // ANIME_GAME.gvx (set 0x114): the clock's frame
std::atomic<bool> g_match_ready{false}, g_match_failed{false}, g_match_loading{false};
struct PV { float p[3], uv[2], c[4]; };
std::vector<PV> clip_axis(const std::vector<PV>& in, int axis, float lo, float hi) {
    auto clip = [&](const std::vector<PV>& poly, float lim, bool keep_above) {
        std::vector<PV> out;
        for (size_t i = 0; i < poly.size(); ++i) {
            const PV& a = poly[i];
            const PV& b = poly[(i + 1) % poly.size()];
            const float da = keep_above ? a.uv[axis] - lim : lim - a.uv[axis], db = keep_above ? b.uv[axis] - lim : lim - b.uv[axis];
            if (da >= 0) out.push_back(a);
            if ((da >= 0) != (db >= 0)) {
                const float t = da / (da - db);
                PV m;
                for (int k = 0; k < 3; ++k) m.p[k] = a.p[k] + (b.p[k] - a.p[k]) * t;
                for (int k = 0; k < 2; ++k) m.uv[k] = a.uv[k] + (b.uv[k] - a.uv[k]) * t;
                for (int k = 0; k < 4; ++k) m.c[k] = a.c[k] + (b.c[k] - a.c[k]) * t;
                m.uv[axis] = lim;
                out.push_back(m);
            }
        }
        return out;
    };
    std::vector<PV> r = clip(in, lo, true);
    return r.size() >= 3 ? clip(r, hi, false) : std::vector<PV>{};
}
void add_board_tri(Board& b, const ninja::TargetTri& t, int tex) {
    std::vector<PV> poly(3);
    for (int c = 0; c < 3; ++c) {
        poly[size_t(c)] = {{t.x[c], t.y[c], t.z[c]}, {t.u[c], t.v[c]},
                           {float(t.col[c] >> 24), float((t.col[c] >> 16) & 0xFF), float((t.col[c] >> 8) & 0xFF), float(t.col[c] & 0xFF)}};
    }
    auto range = [&](const std::vector<PV>& p, int axis, int& k0, int& k1) {
        float lo = 1e9f, hi = -1e9f;
        for (const PV& v : p) lo = std::min(lo, v.uv[axis]), hi = std::max(hi, v.uv[axis]);
        k0 = int(std::floor(lo + 1e-4f)), k1 = int(std::ceil(hi - 1e-4f)) - 1;
        if (k1 < k0) k1 = k0;
    };
    int u0, u1;
    range(poly, 0, u0, u1);
    for (int ku = u0; ku <= u1; ++ku) {
        std::vector<PV> pu = u0 == u1 ? poly : clip_axis(poly, 0, float(ku), float(ku + 1));
        if (pu.size() < 3) continue;
        int v0, v1;
        range(pu, 1, v0, v1);
        for (int kv = v0; kv <= v1; ++kv) {
            std::vector<PV> pv = v0 == v1 ? pu : clip_axis(pu, 1, float(kv), float(kv + 1));
            for (size_t i = 1; i + 1 < pv.size(); ++i) {
                BoardTri o{};
                const PV* vs[3] = {&pv[0], &pv[i], &pv[i + 1]};
                for (int c = 0; c < 3; ++c) {
                    o.x[c] = vs[c]->p[0], o.y[c] = vs[c]->p[1], o.z[c] = vs[c]->p[2];
                    o.u[c] = std::clamp(vs[c]->uv[0] - float(ku), 0.0f, 1.0f), o.v[c] = std::clamp(vs[c]->uv[1] - float(kv), 0.0f, 1.0f);
                    o.col[c] = uint32_t(std::lround(vs[c]->c[0])) | uint32_t(std::lround(vs[c]->c[1])) << 8 |
                               uint32_t(std::lround(vs[c]->c[2])) << 16 | uint32_t(std::lround(vs[c]->c[3])) << 24;
                }
                o.tex = tex;
                o.mz = (o.z[0] + o.z[1] + o.z[2]) / 3;
                b.tris.push_back(o);
            }
        }
    }
}
// A bullet hole: a dark ragged spot (the Wii's hole decal isn't in the import).
std::shared_ptr<gpu::dev::UiTexture> make_hole() {
    auto t = std::make_shared<gpu::dev::UiTexture>();
    constexpr int n = 32;
    t->id = 0x7A200010, t->w = t->h = n, t->version = 1, t->px.resize(n * n);
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            const float dx = (float(x) + 0.5f) / n * 2 - 1, dy = (float(y) + 0.5f) / n * 2 - 1, r = std::hypot(dx, dy), a = std::atan2(dy, dx);
            const float edge = 0.62f + 0.10f * std::sin(a * 5 + 1.3f) + 0.06f * std::sin(a * 11 + 0.4f);
            const float core = clamp01((edge - r) / 0.12f), rim = clamp01((edge + 0.3f - r) / 0.3f) * 0.45f;
            const float al = std::max(core, rim);
            const int c = int(14 + 40 * (1 - core));
            t->px[size_t(y * n + x)] = uint32_t(c) | uint32_t(c) << 8 | uint32_t(c) << 16 | uint32_t(al * 255 + 0.5f) << 24;
        }
    return t;
}
// The texture pack's (texset_oso_training.gts: +8 count, +0xC offsets; each entry: +4 its name, then "GVRT").
std::map<std::string, std::shared_ptr<gpu::dev::UiTexture>> load_gts(const fs::path& file, const std::vector<std::string>& names, int id_base) {
    std::map<std::string, std::shared_ptr<gpu::dev::UiTexture>> r;
    const std::vector<uint8_t> d = read_all(file);
    const uint16_t n = be16(d, 8);
    for (uint16_t i = 0; i < n; ++i) {
        const uint32_t o = be32(d, 0xC + 4u * i), e = i + 1 < n ? be32(d, 0xC + 4u * (i + 1)) : uint32_t(d.size());
        if (o + 0x24 > d.size() || e > d.size() || e <= o) break;
        std::string name;
        for (size_t k = 0; k < 0x20 && d[o + 4 + k]; ++k) name += char(d[o + 4 + k]);
        if (const auto dot = name.rfind('.'); dot != std::string::npos) name.resize(dot);
        const auto want = std::find(names.begin(), names.end(), name);
        if (want == names.end()) continue;
        size_t g = o;
        while (g + 16 <= e && std::memcmp(d.data() + g, "GVRT", 4) != 0) ++g;
        if (g + 16 > e) continue;
        auto t = std::make_shared<gpu::dev::UiTexture>();
        t->id = id_base + int(want - names.begin()), t->w = be16(d, g + 12), t->h = be16(d, g + 14), t->version = 1;
        if (t->w > 0 && t->h > 0 && t->w <= 2048 && t->h <= 2048 && decode(d, g + 16, d[g + 11], t->w, t->h, t->px)) r[name] = t;
    }
    return r;
}
void load_match() {
    const fs::path wii = "work/wiidata/files";
    const std::vector<std::string> names = {"mato", "mato_parts", "mato_long"};
    auto tex = load_gts(wii / "tex" / "texset_oso_training.gts", names, 0x7A200000);
    std::vector<std::shared_ptr<gpu::dev::UiTexture>> list;
    for (const auto& nm : names) {
        if (!tex.count(nm)) throw std::runtime_error("target texture " + nm + " missing");
        list.push_back(tex[nm]);
    }
    list.push_back(make_hole());
    for (int b = 0; b < 2; ++b) {
        Board bd;
        bd.face = -1e9f;
        for (const auto& t : ninja::range_target(wii, b == 0 ? 0 : 40)) {
            const auto it = std::find(names.begin(), names.end(), t.tex);
            if (it == names.end()) continue;
            add_board_tri(bd, t, int(it - names.begin()));
            if (t.tex != "mato_parts") bd.face = std::max({bd.face, t.z[0], t.z[1], t.z[2]});
        }
        std::stable_sort(bd.tris.begin(), bd.tris.end(), [](const BoardTri& a, const BoardTri& c) { return a.mz < c.mz; });
        g_boards[size_t(b)] = std::move(bd);
    }
    Sheet ag;
    if (!load_sheet(wii / "spr" / "ANIME_GAME.gvx", 0x7A000040, ag)) throw std::runtime_error("spr/ANIME_GAME.gvx unreadable");
    g_ag_sheet = std::move(ag);
    g_board_tex = std::move(list);
    std::fprintf(stderr, "[training] Shooting Match: boards %zu / %zu triangles\n", g_boards[0].tris.size(), g_boards[1].tris.size());
}

// Where a point of the board (metres around the rings' centre; the board at z) is on the 640x480 screen: the Wii's camera at
// (0, 1.5, 0) looking down -z, 60 degrees across the 4:3 picture.
constexpr float kF = 554.2563f;  // 320 / tan(30 degrees)
bool project(float x, float y, float z, float& sx, float& sy) {
    if (z > -0.05f) return false;
    sx = 320 + kF * x / -z, sy = 240 - kF * y / -z;
    return true;
}
bool board_ready() { return g_match_ready; }
bool quick_ready();
void draw_board(Draw& d) {
    const Board& b = g_boards[size_t(g_m.board & 1)];
    d.clip_ext = 4000;
    for (const BoardTri& t : b.tris) {
        gpu::dev::UiVert v[3];
        bool ok = true;
        for (int c = 0; c < 3; ++c) {
            ok = ok && project(t.x[c], t.y[c], t.z[c] + g_m.z, v[c].x, v[c].y);
            v[c].u = t.u[c], v[c].v = t.v[c], v[c].col = t.col[c];
        }
        if (ok) d.tri(g_board_tex[size_t(t.tex)], v[0], v[1], v[2]);
    }
    // the holes (on the board's face; 6 cm)
    for (const Hole& h : g_m.holes) {
        float x0, y0, x1, y1;
        const float z = b.face + 0.002f + g_m.z, r = 0.03f;
        if (project(h.x - r, h.y + r, z, x0, y0) && project(h.x + r, h.y - r, z, x1, y1))
            d.quad(g_board_tex[3], x0, y0, x1, y1, 0, 0, 1, 1, kWhite);
    }
    d.clip_ext = 0;
}

// TRAINING.gvx sprites of the match
enum : int {
    kTmPrompt = 34, kTmTxtHit = 54, kTmPanelEdge = 75, kTmPanelGrid = 184, kTmAim = 98, kTmNoShoot = 99, kTmQuit = 78,
    kTmPlayer1 = 105, kTmCount3 = 109, kTmHit = 106, kTmResult = 73, kTmRankHead = 66, kTmRankLine = 72, kTmDash = 6, kTmScoreBox = 30,
};
int player_sprite(int p) { return 105 - p; }      // PLAYER 1..4
int count_sprite(int n) { return 112 - n; }        // 3 -> 109, 2 -> 110, 1 -> 111
int hit_digit(int d) { return 95 - d; }            // red 0..9
int rank_digit(int d) {                            // gold 0..9
    static const int k[10] = {170, 169, 168, 167, 166, 165, 164, 69, 68, 67};
    return k[std::clamp(d, 0, 9)];
}
int rank_sprite(int i) { static const int k[4] = {108, 71, 70, 112}; return k[i & 3]; }
void digits_right(Draw& d, const Sheet& s, const std::string& t, float right, float y, float scale, int (*digit)(int), float step) {
    float x = right;
    for (auto it = t.rbegin(); it != t.rend(); ++it) {
        x -= step * scale;
        if (*it >= '0' && *it <= '9') d.sprite(s, digit(*it - '0'), x, y, scale);
    }
}
// A panel opening (k 0..1: its height from a line)
void panel(Draw& d, float cx, float cy, float w, float h, float k) {
    if (k <= 0) return;
    const Sheet& s = g_tr_sheet;
    // (the edge piece is the left side with its cut corners, mirrored for the right; the grid piece between them
    // repeated at its own size, not stretched)
    const Sprite& ep = s.spr[kTmPanelEdge];
    const Sprite& gp = s.spr[kTmPanelGrid];
    const float sc = h / float(ep.y1 - ep.y0), e = float(ep.x1 - ep.x0) * sc, hh = h * k, y0 = cy - hh / 2;
    d.sprite(s, kTmPanelEdge, cx - w / 2, y0, 1, kWhite, e, hh);
    d.sprite(s, kTmPanelEdge, cx + w / 2 - e, y0, 1, kWhite, e, hh, true);
    if (gp.tex < 0) return;
    const auto& gt = s.tex[size_t(gp.tex)];
    const float gw = float(gp.x1 - gp.x0) * sc, x1 = cx + w / 2 - e;
    for (float x = cx - w / 2 + e; x < x1 - 0.01f; x += gw) {
        const float wpart = std::min(gw, x1 - x);
        const float u0 = float(gp.x0) / float(gt->w), u1 = (float(gp.x0) + float(gp.x1 - gp.x0) * wpart / gw) / float(gt->w);
        d.quad(gt, x, y0, x + wpart, y0 + hh, u0, float(gp.y0) / float(gt->h), u1, float(gp.y1) / float(gt->h), kWhite);
    }
}
// The clock (top middle, as the Wii's event clock): seconds and hundredths in its green frame.
void draw_clock(Draw& d, int clock) {
    if (size_t(321) < g_ag_sheet.spr.size()) d.sprite(g_ag_sheet, 321, 320 - 171.0f / 2, 26, 1, kWhite, 171, 51);
    const int t = std::max(0, clock);
    const int sec = t / 60, hund = (t % 60) * 100 / 60;
    char a[16], b[16];
    std::snprintf(a, sizeof a, "%d", sec), std::snprintf(b, sizeof b, "%02d", hund);
    digits_right(d, g_tr_sheet, a, 311, 38, 0.8f, score_digit, 20);
    // the seconds mark
    d.solid(314, 39, 316.5f, 47, kWhite), d.solid(319, 39, 321.5f, 47, kWhite);
    digits_right(d, g_tr_sheet, b, 370, 45, 0.62f, score_digit, 22);
}
float pop(unsigned long t, float from = 1.35f, unsigned long len = 8) {  // a sprite's scale coming in
    return t >= len ? 1.0f : from + (1.0f - from) * ease_out(float(t) / float(len));
}
float fade_k(unsigned long t, unsigned long len = 8) { return clamp01(double(t) / double(len)); }
uint32_t alpha(float a) { return rgba(255, 255, 255, int(255 * std::clamp(a, 0.0f, 1.0f))); }

int range_cur();
// The turn's score box (the Wii's HUD: TRAINING's SCORE plate, ANIME_GAME's small digits), out at the widescreen
// picture's top left edge -- or the top right one in player 2's turn, as the game's weapon panel goes to their corner.
void score_box(Draw& d, long score, bool right) {
    const Sheet& s = g_tr_sheet;
    const float side = std::floor(game_overlay::screen_side()), w = d.width(s, kTmScoreBox, 0.91f);
    const float x = right ? 640 + side - 16 - w : -side + 16;
    d.clip_ext = 4000;
    d.sprite(s, kTmScoreBox, x, 15, 0.91f);
    const std::string v = std::to_string(score);
    for (size_t i = 0; i < v.size(); ++i)
        if (size_t(180) < g_ag_sheet.spr.size()) d.sprite(g_ag_sheet, 180 - (v[i] - '0'), x + 6 + 17 * 0.34f * float(i), 37, 0.34f);
    d.clip_ext = 0;
}
void draw_match(Draw& d) {
    if (!g_match_ready) return;
    const unsigned long t = since();
    const Sheet& s = g_tr_sheet;
    const MP st = g_m.step;
    // the board's "don't shoot yet" mark, until START
    if (st == MP::kSetup || st == MP::kInstr || st == MP::kInstrClose || st == MP::kCount)
        d.centred(s, kTmNoShoot, 320, 240, 0.78f, rgba(255, 255, 255, 210));
    draw_clock(d, g_m.clock);
    // the turn's score, top left (the Wii's HUD score box: TRAINING's SCORE plate, ANIME_GAME's small digits 171-180 =
    // 9..0; the game's own HUD is left out on the range but for its weapon panel)
    // (widescreen: out at the picture's left edge, as the game's own HUD panels)
    score_box(d, g_m.score, range_cur() == 1);
    if (st == MP::kShoot || st == MP::kTail) {  // "N hit"
        char n[8];
        std::snprintf(n, sizeof n, "%d", g_m.hits);
        digits_right(d, s, n, 538, 384, 0.55f, hit_digit, 46);
        d.sprite(s, kTmHit, 536, 398, 0.9f);
    }
    if (st == MP::kInstr || st == MP::kInstrClose) {
        const float k = st == MP::kInstr ? ease_out(fade_k(t, 8)) : 1 - ease_out(fade_k(t, 8));
        panel(d, 321, 220, 279, 189, k);
        if (k >= 1) {
            d.centred(s, kTmAim, 321, 195, 0.97f);
            d.centred(s, kTmTxtHit, 320, 261, 0.97f);
        }
        d.centred(s, player_sprite(g_m.cur), 320, 346, 0.87f, alpha(k));
        if (st == MP::kInstr && t >= 8) help_bar(d, kTmPrompt, s, 128.5f, 402, true);
    }
    if (st == MP::kCount) {
        const int n = int(t / 60);
        if (n < 3) d.centred(s, count_sprite(3 - n), 320, 232, pop(t % 60));
    }
    if (st == MP::kShoot && t < 40) d.centred(s, kTrStart, 320, 232, pop(t), alpha(1 - fade_k(t > 28 ? t - 28 : 0, 12)));
    if (st == MP::kEndText) {
        if (t >= 30) d.centred(s, player_sprite(g_m.cur), 319, 199, 0.87f);
        if (t >= 60) d.centred(s, kTmQuit, 320, 272, 0.95f * pop(t - 60, 1.4f, 6));
    }
    if (st == MP::kResult || st == MP::kResultWait || st == MP::kResultClose) {
        const MatchPlayer& r = g_m.res[size_t(g_m.cur)];
        const float a = st == MP::kResultClose ? 1 - fade_k(t, 8) : 1;
        d.sprite(s, kTmResult, 19, 119, 1, alpha(a));
        if (a >= 1) {
            if (g_m.rows >= 1) digits_right(d, s, std::to_string(r.score), 165, 156, 1, score_digit, 20);
            if (g_m.rows >= 2) {
                char hs[8];
                std::snprintf(hs, sizeof hs, "%02d", (r.left % 60) * 100 / 60);
                digits_right(d, s, std::to_string(r.left / 60), 85, 219, 1, score_digit, 20);
                digits_right(d, s, hs, 133, 219, 1, score_digit, 20);
            }
            if (g_m.rows >= 3) digits_right(d, s, std::to_string(g_m.shown_total), 165, 284, 1, score_digit, 20);
        }
        if (st == MP::kResultWait) help_bar(d, kTmPrompt, s, 128.5f, 402, true);
    }
    if (st == MP::kRankIn || st == MP::kRank || st == MP::kChoose || st == MP::kChosen) {
        const float bk = st == MP::kRankIn ? fade_k(t, 16) : 1;
        d.wide_fill(rgba(0, 0, 0, int(170 * bk)));
        const float a = st == MP::kRankIn ? fade_k(t > 22 ? t - 22 : 0, 12) : 1;
        // (each joined player's Total, best first; ties share a rank)
        std::vector<std::pair<long, int>> rows;
        for (int p = 0; p < 2; ++p)
            if (g_m.res[size_t(p)].played) rows.push_back({g_m.res[size_t(p)].total, p});
        std::stable_sort(rows.begin(), rows.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
        if (a > 0) {
            d.sprite(s, kTmRankHead, 358, 25, 0.92f, alpha(a));
            for (int i = 0; i < 4; ++i) {
                const float ly = 100.6f + 50.3f * float(i);
                d.sprite(s, kTmRankLine, 161, ly - 12, 1, alpha(a), 305, 24);
                int rank = i;
                if (size_t(i) < rows.size())
                    while (rank > 0 && rows[size_t(rank - 1)].first == rows[size_t(i)].first) --rank;
                d.sprite(s, rank_sprite(rank), 173, ly - 34, 0.8f, alpha(a));
                if (size_t(i) < rows.size() && a >= 1) {
                    d.sprite(s, rows[size_t(i)].second == 0 ? kTrP1 : kTrP2, 258, ly - 33, 0.6f);
                    digits_right(d, s, std::to_string(rows[size_t(i)].first), 451, ly - 35, 0.78f, rank_digit, 30);
                } else if (a >= 1) {
                    d.sprite(s, kTmDash, 258, ly - 26, 1, kWhite, 35, 14);
                    d.sprite(s, kTmDash, 368, ly - 26, 1, kWhite, 69, 14);
                }
            }
        }
        if (st == MP::kRank) help_bar(d, kTmPrompt, s, 128.5f, 402, true);
        if (st == MP::kChoose || st == MP::kChosen) {
            for (int i = 0; i < 2; ++i) {
                const float cx = i == 0 ? 208 : 433, cy = 390;
                const bool lit = g_m.hover == i || (st == MP::kChosen && g_m.choice == i);
                d.add = true;
                d.centred(s, lit ? kTrPlateYellow : kTrPlateRed, cx, cy, 0.86f, rgba(255, 255, 255, lit ? 230 : 150));
                d.add = false;
                d.centred(s, kTrPlateMetal, cx, cy, 0.83f);
                d.centred(s, i == 0 ? kTrRetry : kTrEnd, cx, cy, 0.8f);
            }
            dots(d);
        }
    }
}

// The game side of the match: who may shoot (the turn's player, while the round runs), their gun single shot with its
// magazine kept full (the Wii's weapon 37: 10 rounds, one per pull; the round counts its 10 shots itself).
uint32_t weapon_in_hand(int p) {
    const uint32_t d = task_data(3);
    if (!ram(d)) return 0;
    const uint32_t b = d + uint32_t(p) * 0x650 + 0x18, w = rd<uint32_t>(b + 0x20);
    return w >= b + 0x24 && w < b + 0x31C && ram(rd<uint32_t>(w)) ? w : 0;
}
bool match_shooting() { return g_game == Game::kShooting && (g_m.step == MP::kShoot || g_m.step == MP::kTail) && g_m.shots < 10; }
// The match's screens own the controls but while the round runs.
bool match_holds() { return g_game == Game::kShooting && g_screen == Screen::kMatch && !match_shooting(); }
void next_turn(int from) {
    for (int p = from; p < 2; ++p)
        if (g_m.players & (1u << p)) {
            g_m.cur = p;
            g_m.shots = g_m.hits = 0, g_m.score = 0, g_m.clock = 600, g_m.clock_on = false, g_m.z = -6.0f, g_m.holes.clear();
            g_m.rows = 0, g_m.shown_total = 0;
            std::fprintf(stderr, "[training] Shooting Match: P%d's turn (player states %d %d, weapons %08x %08x)\n", p + 1,
                         rd<uint8_t>(kPlayers + 8), rd<uint8_t>(kPlayers + kPlayerStride + 8), weapon_in_hand(0), weapon_in_hand(1));
            mstep(MP::kSetup);
            return;
        }
    mstep(MP::kRankIn);
}
void begin_match() {
    const unsigned keep_board = unsigned(g_m.board);
    g_m = Match{};
    g_m.board = int(keep_board);
    for (int p = 0; p < 2; ++p)
        if (g_joined[size_t(p)]) g_m.players |= 1u << p;
    std::fprintf(stderr, "[training] Shooting Match: players %u, board %d\n", g_m.players, g_m.board);
    next_turn(0);
}
// A shot of the turn's player (a round gone from their magazine, which is kept full): the Wii's test -- the aim's ray
// against the board's quad (4 cm in front of its centre, 6 m away), then the distance to the rings' centre: < 7.5 cm
// 100, 15 80, 22.5 60, 30 40, 37.5 20; farther = a miss.
void match_shot() {
    float x, y;
    io::shot_point(g_m.cur, x, y);
    ++g_m.shots;
    constexpr float kFace = 5.96f;
    const float hx = (x - 320) / kF * kFace, hy = -(y - 240) / kF * kFace;  // (on the board's plane, around its centre)
    // its quad (Wii 0x804a19c0 / 0x804a19f0) and the hit point kept 2 cm inside it (0x804a1a20)
    const bool tall = g_m.board == 1;
    const float qx = tall ? 0.43f : 0.58f, qy0 = tall ? -1.105f : -0.73f, qy1 = tall ? 0.693f : 0.73f;
    bool hit = false;
    int pts = 0;
    if (hx >= -qx && hx <= qx && hy >= qy0 && hy <= qy1) {
        const float cx = std::clamp(hx, -qx + 0.02f, qx - 0.02f), cy = std::clamp(hy, qy0 + 0.02f, qy1 - 0.02f);
        const float dd = std::sqrt(cx * cx + cy * cy + 0.04f * 0.04f);
        for (int i = 0; i < 5; ++i)
            if (dd < 0.075f * float(i + 1)) {
                hit = true, pts = 100 - 20 * i;
                break;
            }
        if (hit) g_m.holes.push_back({cx, cy});
    }
    if (hit) ++g_m.hits, g_m.score += pts;
    std::fprintf(stderr, "[training] vblank %lu: P%d shot %d at %.0f,%.0f: %s %d (score %ld)\n", g_vb, g_m.cur + 1, g_m.shots, x, y,
                 hit ? "hit" : "miss", pts, g_m.score);
}
// The clock's sounds in its last seconds (Wii ticks r left: every 30 above 5 s, every 10 above 3 s, 5 above 1 s, then 2).
void clock_beep() {
    if (g_m.clock <= 0 || g_m.clock % 2) return;
    const int r = g_m.clock / 2;
    const int every = r > 210 ? 0 : r > 150 ? 30 : r > 90 ? 10 : r > 30 ? 5 : 2;
    if (every && r % every == 0) sound(kSndTime);
}
// The players' guns while the match's game runs (from the mission's first frame, under the loading picture: no other
// gun seen first): the M209 handgun (the Wii's weapon 37 shows as it), one shot a pull, the magazine full. Run after
// run_match (which counts the rounds gone since the last vblank).
void match_guns() {
    // (A slot: +0 parameters (0x244000 + id * 0x64), +4 type entry (0x244E78 + id * 0x24: name, HUD pictures),
    // +8 weapon id, +0x0C rounds in the magazine, +0x20 rounds a pull.)
    constexpr uint32_t kM209 = 11, kM209Type = 0x244E78 + kM209 * 0x24;
    // its parameters copied (0x244000 + id * 0x64), the firing modes the shot selector offers (+0x5C, bit n = n rounds
    // a pull) cut down to single shots, as the Wii's match
    static uint32_t kM209Param = 0;
    if (!kM209Param) {
        constexpr uint32_t orig = 0x244000 + kM209 * 0x64;
        if (!(kM209Param = kernel::mm::pool_alloc(0x64))) return;
        for (uint32_t k = 0; k < 0x64; k += 4) wr<uint32_t>(kM209Param + k, rd<uint32_t>(orig + k));
        wr<uint32_t>(kM209Param + 0x5C, 2);
    }
    for (int p = 0; p < 2; ++p)
        if (const uint32_t w = weapon_in_hand(p)) {
            if (rd<uint32_t>(w) != kM209Param) {
                wr<uint32_t>(w, kM209Param), wr<uint32_t>(w + 4, kM209Type), wr<uint32_t>(w + 8, kM209);
                std::fprintf(stderr, "[training] vblank %lu: Shooting Match: P%d's gun -> M209\n", g_vb, p + 1);
            }
            wr<int32_t>(w + 0x20, 1);
            const int size = rd<int32_t>(rd<uint32_t>(w) + 4);
            if (size > 0 && size < 1000) wr<int32_t>(w + 0x0C, size);
        }
}
void run_match() {
    const unsigned long t = since();
    // the turn's player's shots: rounds gone from the magazine since the last vblank
    if (const uint32_t w = weapon_in_hand(g_m.cur); w && match_shooting()) {
        const int size = rd<int32_t>(rd<uint32_t>(w) + 4), mag = rd<int32_t>(w + 0x0C);
        for (int k = size > 0 && size < 1000 ? size - mag : 0; k > 0 && match_shooting(); --k) match_shot();
    }
    // GSQUAD_TRAINING_SHOTS=n (testing): the window (our screen included) every n vblanks -> work/sm/<vblank>.ppm
    static const int every = std::getenv("GSQUAD_TRAINING_SHOTS") ? std::atoi(std::getenv("GSQUAD_TRAINING_SHOTS")) : 0;
    if (every > 0 && g_vb % unsigned(every) == 0) {
        std::error_code ec;
        fs::create_directories("work/sm", ec);
        char f[64];
        std::snprintf(f, sizeof f, "work/sm/%06lu.ppm", g_vb);
        gpu::request_window_shot(f);
    }
    if (g_m.clock_on) {
        clock_beep();
        if (g_m.clock > 0) --g_m.clock;
    }
    MatchPlayer& me = g_m.res[size_t(g_m.cur & 1)];
    switch (g_m.step) {
        case MP::kOff: break;
        case MP::kSetup:
            if (t >= 12) mstep(MP::kInstr), sound(kSndWindow);
            break;
        case MP::kInstr:
            if (t >= 12 && (g_ptr[size_t(g_m.cur)].action || g_ptr[size_t(g_m.cur)].start)) mstep(MP::kInstrClose), sound(kSndWindow);
            break;
        case MP::kInstrClose:
            if (t >= 10) mstep(MP::kCount);
            break;
        case MP::kCount:
            if (t % 60 == 0 && t < 180) sound(kSndCount);
            if (t >= 182) {
                sound(kSndChoose);
                g_m.clock_on = true;
                mstep(MP::kShoot);
            }
            break;
        case MP::kShoot:
            if (g_m.shots >= 10 || g_m.clock <= 0) mstep(MP::kTail);
            break;
        case MP::kTail:
            if (t >= 8) {
                g_m.clock_on = false;
                me.played = true, me.score = g_m.score, me.left = g_m.clock;
                // Total = Score x the seconds left (truncated), Score alone with a second or less left
                me.total = me.left <= 60 || me.score == 0 ? me.score : long(double(me.score) * double(me.left) / 60.0);
                std::fprintf(stderr, "[training] Shooting Match: P%d score %ld, %d hits, %.2f s left, total %ld\n", g_m.cur + 1, me.score,
                             g_m.hits, me.left / 60.0, me.total);
                mstep(MP::kEndText);
            }
            break;
        case MP::kEndText:
            if (t == 60) sound(kSndKick);
            if (t >= 120) mstep(MP::kZoom);
            break;
        case MP::kZoom:  // (the board up to the camera with its holes: 7.5 cm a Wii tick, 61 ticks)
            g_m.z = std::min(-1.425f, -6.0f + 0.0375f * float(t + 1));
            if (t + 1 >= 122) mstep(MP::kResult);
            break;
        case MP::kResult:
            // a row every 16 Wii ticks: Score, Shot speed, Total (= Score); then, with more than a second left, the
            // Total counted up to Score x seconds over 16 steps, ticking on every other one
            if (t > 0 && t % 32 == 0 && g_m.rows < 3) {
                ++g_m.rows, sound(kSndRow);
                if (g_m.rows == 3) g_m.shown_total = me.score;
            }
            if (g_m.rows == 3 && t > 96) {
                const bool counts = me.left > 60 && me.score != 0;
                const unsigned long k = (t - 96) / 2;
                if (!counts || k >= 16) {
                    g_m.shown_total = me.total;
                    if (!counts || t >= 96 + 32 + 32) mstep(MP::kResultWait);
                } else if ((t - 96) % 2 == 0) {
                    g_m.shown_total = me.score + long(double(me.total - me.score) * double(k) / 15.0);
                    if (k % 2 == 0) sound(kSndTime);
                }
            }
            break;
        case MP::kResultWait:
            if (t >= 8 && (g_ptr[size_t(g_m.cur)].action || g_ptr[size_t(g_m.cur)].start)) mstep(MP::kResultClose), sound(kSndWindow);
            break;
        case MP::kResultClose:
            if (t >= 10) {
                g_m.z = -6.0f, g_m.holes.clear();
                next_turn(g_m.cur + 1);
            }
            break;
        case MP::kRankIn:
            if (t >= 40) mstep(MP::kRank);
            break;
        case MP::kRank:
            for (int p = 0; p < 2; ++p)
                if ((g_m.players & (1u << p)) && t >= 8 && (g_ptr[size_t(p)].action || g_ptr[size_t(p)].start)) {
                    sound(kSndWindow);
                    mstep(MP::kChoose);
                    break;
                }
            break;
        case MP::kChoose: {
            hover_sound(g_m.hover_sounded, g_m.hover);
            g_m.hover = -1;
            for (int p = 0; p < 2; ++p) {
                const Pointer& q = g_ptr[size_t(p)];
                if (!(g_m.players & (1u << p))) continue;
                int at = -1;
                for (int i = 0; i < 2; ++i) {
                    const float cx = i == 0 ? 208 : 433;
                    if (inside(q, cx - 87, 390 - 46, cx + 87, 390 + 46)) at = i;
                }
                if (at >= 0) g_m.hover = at;
                if (q.shot && at >= 0 && t >= 8) {
                    sound(kSndChoose);
                    g_m.choice = at;
                    mstep(MP::kChosen);
                    break;
                }
            }
            break;
        }
        case MP::kChosen:
            if (t >= 20) {
                if (g_m.choice == 0) {  // Retry: the other board, everyone again
                    g_m.board ^= 1;
                    begin_match();
                } else {
                    mstep(MP::kOff);
                    end_exercise(false);
                    open(Screen::kMenu);
                }
            }
            break;
    }
}
// The boards and pictures, read in the background at the start (a second's work: not on the menu's pick).
void preload_match() {
    if (g_match_loading.exchange(true)) return;
    try {
        load_match();
        g_match_ready = true;
    } catch (const std::exception& e) {
        g_match_failed = true;
        std::fprintf(stderr, "[training] Shooting Match can't start: %s (import the Wii files again: Game files page)\n", e.what());
    }
}
void start_match() {
    g_game = Game::kShooting;
    g_m = Match{};
    if (!g_match_loading) preload_match();
    for (int i = 0; i < 3000 && !g_match_ready && !g_match_failed; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (!g_match_ready) {
        open(Screen::kMenu);
        return;
    }
    g_player = 0;
    start_exercise();
    range_set(true);
}

// ---- Quick Hit (the Wii's Training "Quick Hit", its unit 0x801a4d18..0x801a79e4; work notes: task 0x57): on the firing
// range, 5 stages of 10 s; in each stage every joined player in turn shoots the round targets that pop up 4 m away in
// waves (blue 10 points, red 20, crossed penalty targets -30), the points growing with the run of hits (combo: x1.0 +
// 0.1 a hit in a row from the second on); the stage's score counted up, the stage table after each stage, the rank table
// and Retry / End after the fifth. The Wii's logic runs at 30 ticks a second: its tick counts doubled here, its speeds
// halved. Targets and their pieces are drawn into the game's picture (under the held gun, as the board), the rest over it.
enum class QP { kOff, kSetup, kInstr, kInstrClose, kWait, kCount, kRun, kTail, kDark, kResult, kResultWait, kTableIn, kTable,
                kRankIn, kRank, kChoose, kChosen };
struct QTarget {
    bool active = false;     // up and shootable
    int kind = 0;            // 0 blue, 1 red, 2 penalty
    int move = 0, life = 0;  // move type; vblanks left
    float x = 0, y = 0, vx = 0, vy = 0, scale = 3;  // centre (metres, z -4); velocity (a vblank)
    long dead_vb = -1;       // shot: its pieces fly from then
    uint32_t seed = 0;
};
struct QPopup { float x, y; int pts; unsigned long vb; };
struct Quick {
    QP step = QP::kOff;
    unsigned long step_vb = 0;
    int stage = 0, cur = 0;
    unsigned players = 1;
    std::array<std::array<long, 5>, 2> sc{};  // stage scores
    std::array<std::array<bool, 5>, 2> done{};
    int combo = 0;
    int clock = 600;
    bool clock_on = false;
    std::array<QTarget, 8> t{};
    bool pending = false;
    int countdown = 0;
    std::vector<QPopup> pops;
    int prev_mag = -1;
    long shown = 0;  // the result's count
    int choice = -1, hover = -1, hover_sounded = -1;
    uint32_t rng = 12345;
} g_q;
unsigned long qsince() { return g_vb - g_q.step_vb; }
void qstep(QP s) { g_q.step = s, g_q.step_vb = g_vb; }
int qrand() {  // (0..32767, as the Wii's rand)
    g_q.rng = g_q.rng * 1103515245u + 12345u;
    return int((g_q.rng >> 16) & 0x7FFF);
}
float qrand(float a, float b) { return a + (b - a) * float(qrand()) / 32767.0f; }
long qtotal(int p) {
    long s = 0;
    for (long v : g_q.sc[size_t(p)]) s += v;
    return s;
}

// The stages (Wii tables 0x804a1700..): per kind (blue, red, penalty) how many a wave, their life (s), move type (0 still,
// 1 0.3 m/s, 2 0.6 m/s), size class (scale 3, 2.5, 2: radius 0.1 x scale); the regions' weights (6 regions, below).
struct QStage { int count[3]; float life[3]; int move[3], size[3]; int weight[3][6]; };
const QStage kQStages[5] = {
    {{3, 1, 0}, {5.0f, 2.5f, 5.0f}, {0, 0, 0}, {0, 0, 0}, {{0, 40, 20, 0, 40, 0}, {50, 0, 0, 0, 0, 50}, {0, 0, 0, 0, 0, 0}}},
    {{4, 1, 0}, {4.5f, 2.5f, 4.5f}, {0, 1, 0}, {0, 0, 0}, {{10, 30, 10, 10, 30, 10}, {25, 0, 25, 25, 0, 25}, {0, 0, 0, 0, 0, 0}}},
    {{5, 1, 1}, {4.0f, 2.0f, 4.0f}, {1, 1, 1}, {0, 1, 0}, {{30, 10, 10, 10, 10, 30}, {10, 0, 30, 30, 30, 0}, {0, 10, 30, 30, 20, 0}}},
    {{6, 2, 1}, {3.5f, 2.0f, 3.5f}, {1, 2, 1}, {1, 1, 1}, {{25, 0, 25, 25, 0, 25}, {0, 50, 0, 0, 50, 0}, {0, 50, 0, 0, 50, 0}}},
    {{0, 5, 3}, {4.0f, 4.0f, 4.0f}, {2, 2, 2}, {1, 2, 0}, {{0, 40, 20, 0, 40, 0}, {20, 20, 10, 10, 20, 20}, {10, 20, 20, 20, 20, 10}}},
};
// regions {x0, y0, x1, y1} on the plane z = -4 (3 columns x 2 rows)
const float kQRegion[6][4] = {{-1.7f, 0.8f, -0.5f, 1.5f}, {-0.5f, 0.8f, 0.5f, 1.5f}, {0.5f, 0.8f, 1.7f, 1.5f},
                              {-1.7f, 1.5f, -0.5f, 2.2f}, {-0.5f, 1.5f, 0.5f, 2.2f}, {0.5f, 1.5f, 1.7f, 2.2f}};
constexpr float kQZ = -4.0f;
const float kQSpeed[3] = {0.0f, 0.005f, 0.01f};  // metres a vblank (the Wii's 0.01 / 0.02 a tick)
float qscale(int size) { return size == 0 ? 3.0f : size == 1 ? 2.5f : 2.0f; }
float qradius(const QTarget& t) { return 0.1f * t.scale; }

// The target models (objset_oso_training.gos training_quickhit_b/r/e _1, and _2 their blink), in their own space
// (metres at scale 1), cut into pieces for the shot (by the angle round the centre).
struct QModel { std::vector<BoardTri> tris; std::vector<int> piece; float r = 0; };
std::array<QModel, 6> g_qmodels;  // kind k: A = k, B = 3 + k
std::vector<std::shared_ptr<gpu::dev::UiTexture>> g_qtex;
std::atomic<bool> g_quick_ready{false};
bool quick_ready() { return g_quick_ready; }
constexpr int kQPieces = 7;
void load_quick() {
    const fs::path wii = "work/wiidata/files";
    std::vector<std::string> names;
    std::vector<std::vector<ninja::TargetTri>> raw(6);
    const char* kinds[3] = {"b", "r", "e"};
    for (int m = 0; m < 6; ++m) {
        raw[size_t(m)] = ninja::range_target(wii, std::string("training_quickhit_") + kinds[m % 3] + (m < 3 ? "_1" : "_2"));
        for (const auto& t : raw[size_t(m)])
            if (std::find(names.begin(), names.end(), t.tex) == names.end()) names.push_back(t.tex);
    }
    auto tex = load_gts(wii / "tex" / "texset_oso_training.gts", names, 0x7A200100);
    if (const char* dd = std::getenv("GSQUAD_TRAINING_DUMP_SPRITES"))  // (testing: the targets' textures too)
        for (const auto& [nm, t] : tex)
            if (FILE* o = std::fopen((fs::path(dd) / ("tex_" + nm + ".ppm")).string().c_str(), "wb")) {
                std::fprintf(o, "P6 %d %d 255\n", t->w, t->h);
                for (uint32_t c : t->px) {
                    const unsigned a = c >> 24;
                    for (int k = 0; k < 3; ++k) std::fputc(int((((c >> (8 * k)) & 0xFF) * a + 70 * (255 - a)) / 255), o);
                }
                std::fclose(o);
            }
    for (int m = 0; m < 6; ++m) {
        std::fprintf(stderr, "[training] Quick Hit model %d textures:", m);
        std::vector<std::string> seen;
        for (const auto& t : raw[size_t(m)])
            if (std::find(seen.begin(), seen.end(), t.tex) == seen.end()) seen.push_back(t.tex), std::fprintf(stderr, " %s", t.tex.c_str());
        std::fprintf(stderr, "\n");
    }
    std::vector<std::shared_ptr<gpu::dev::UiTexture>> list;
    for (const auto& nm : names) {
        if (!tex.count(nm)) throw std::runtime_error("target texture " + nm + " missing");
        list.push_back(tex[nm]);
    }
    // (The _1 models are the break motion's pieces, folded up in their bind pose -- their motion unfolds them: the
    // disc of _2 is drawn for both, with _1's texture (same layout; _2's is the darker blink). The shot's break: ours.)
    for (int m = 0; m < 6; ++m) {
        Board b;
        const std::string own = raw[size_t(m)].empty() ? std::string() : raw[size_t(m)][0].tex;
        const int ti = int(std::find(names.begin(), names.end(), own) - names.begin());
        for (const auto& t : raw[size_t(3 + m % 3)]) add_board_tri(b, t, ti);
        std::stable_sort(b.tris.begin(), b.tris.end(), [](const BoardTri& a, const BoardTri& c) { return a.mz < c.mz; });
        QModel q;
        float z0 = 1e9f, z1 = -1e9f;
        for (const BoardTri& t : b.tris) {
            const float cx = (t.x[0] + t.x[1] + t.x[2]) / 3, cy = (t.y[0] + t.y[1] + t.y[2]) / 3;
            q.piece.push_back(int(std::floor((std::atan2(cy, cx) + 3.14159265f) / 6.2831853f * kQPieces)) % kQPieces);
            for (int c = 0; c < 3; ++c) q.r = std::max(q.r, std::hypot(t.x[c], t.y[c])), z0 = std::min(z0, t.z[c]), z1 = std::max(z1, t.z[c]);
        }
        q.tris = std::move(b.tris);
        std::fprintf(stderr, "[training] Quick Hit target %d: %zu triangles, radius %.3f, depth %.3f..%.3f\n", m, q.tris.size(), q.r, z0, z1);
        g_qmodels[size_t(m)] = std::move(q);
    }
    g_qtex = std::move(list);
}

// A target up at one of the free slots (Wii 0x801a6a70): at a random place in the region not overlapping another; false
// when 11 places all overlapped.
bool qspawn(int kind, int region) {
    const QStage& st = kQStages[g_q.stage];
    int slot = -1;
    for (int i = 0; i < 8 && slot < 0; ++i)
        if (!g_q.t[size_t(i)].active) slot = i;
    if (slot < 0) return true;  // (no room: left out)
    QTarget n;
    n.kind = kind, n.move = st.move[kind], n.scale = qscale(st.size[kind]);
    n.life = int(30.0f * st.life[kind]) * 2;
    const float* r = kQRegion[region];
    for (int k = 0; k < 11; ++k) {
        n.x = qrand(r[0], r[2]), n.y = qrand(r[1], r[3]);
        bool clear = true;
        for (const QTarget& o : g_q.t)
            if (o.active && std::hypot(o.x - n.x, o.y - n.y) < qradius(o) + qradius(n)) clear = false;
        if (!clear) continue;
        const float a = float(qrand() % 36) * 10.0f * 0.017453293f, sp = kQSpeed[n.move];
        n.vx = -sp * std::sin(a), n.vy = sp * std::cos(a);
        n.active = true, n.dead_vb = -1, n.seed = uint32_t(qrand()) * 2654435761u + uint32_t(slot);
        g_q.t[size_t(slot)] = n;
        return true;
    }
    return false;
}
// A wave (0x801a728c): penalty targets first, then red, then blue (at most 8 in all); each one's region picked by the
// stage's weights, no more than 2 of the wave in one.
void qwave() {
    const QStage& st = kQStages[g_q.stage];
    int count[3] = {st.count[0], st.count[1], st.count[2]};
    if (count[0] + count[1] + count[2] > 8) count[0] = 8 - count[1] - count[2];
    int used[6] = {};
    for (int kind : {2, 1, 0})
        for (int n = 0; n < count[kind]; ++n)
            for (int tries = 0; tries < 30; ++tries) {
                int sum = 0;
                for (int r = 0; r < 6; ++r) sum += used[r] < 2 ? st.weight[kind][r] : 0;
                if (sum <= 0) break;
                int pick = qrand() % sum, region = 0;
                for (; region < 6; ++region) {
                    const int w = used[region] < 2 ? st.weight[kind][region] : 0;
                    if (pick < w) break;
                    pick -= w;
                }
                if (region >= 6) break;
                if (qspawn(kind, region)) {
                    ++used[region];
                    break;
                }
            }
}
// Moving targets: off the walls (x -2..2, y 0.5..2.5) and off each other (0x801a7064 / 0x801a7500), their speed kept.
void qmove() {
    for (size_t i = 0; i < 8; ++i) {
        QTarget& a = g_q.t[i];
        if (!a.active || !a.move) continue;
        a.x += a.vx, a.y += a.vy;
        const float r = qradius(a);
        if (a.x < -2 + r) a.x = -2 + r, a.vx = std::fabs(a.vx);
        if (a.x > 2 - r) a.x = 2 - r, a.vx = -std::fabs(a.vx);
        if (a.y < 0.5f + r) a.y = 0.5f + r, a.vy = std::fabs(a.vy);
        if (a.y > 2.5f - r) a.y = 2.5f - r, a.vy = -std::fabs(a.vy);
        for (size_t j = 0; j < 8; ++j) {
            QTarget& b = g_q.t[j];
            if (j == i || !b.active) continue;
            const float dx = a.x - b.x, dy = a.y - b.y, d = std::hypot(dx, dy), need = r + qradius(b);
            if (d >= need || d < 1e-5f) continue;
            const float nx = dx / d, ny = dy / d, over = need - d;
            if (b.move) a.x += nx * over / 2, a.y += ny * over / 2, b.x -= nx * over / 2, b.y -= ny * over / 2;
            else a.x += nx * over, a.y += ny * over;
            auto reflect = [&](QTarget& t, float sx, float sy) {
                const float dot = t.vx * sx + t.vy * sy;
                if (dot < 0) t.vx -= 2 * dot * sx, t.vy -= 2 * dot * sy;
                const float sp = kQSpeed[t.move], v = std::hypot(t.vx, t.vy);
                if (v > 1e-6f) t.vx *= sp / v, t.vy *= sp / v;
            };
            reflect(a, nx, ny);
            if (b.move) reflect(b, -nx, -ny);
        }
    }
}
// Where a point on the targets' plane is on the screen.
void qproject(float x, float y, float& sx, float& sy) { project(x, y - 1.5f, kQZ, sx, sy); }
// A shot of the turn's player (a round gone from the magazine): the first target in its way (0x801a67b4).
void qshot() {
    float sx, sy;
    io::shot_point(g_q.cur, sx, sy);
    const float hx = (sx - 320) / kF * -kQZ, hy = 1.5f - (sy - 240) / kF * -kQZ;  // (on the targets' plane)
    long& score = g_q.sc[size_t(g_q.cur)][size_t(g_q.stage)];
    // GSQUAD_TEST_QUICK_AUTOHIT=n (testing): every shot but each n-th hits the first target up (scripts can't aim)
    static const int autohit = std::getenv("GSQUAD_TEST_QUICK_AUTOHIT") ? std::atoi(std::getenv("GSQUAD_TEST_QUICK_AUTOHIT")) : 0;
    static int shots = 0;
    const bool auto_hit = autohit > 0 && ++shots % autohit != 0;
    for (QTarget& t : g_q.t) {
        if (!t.active || (!auto_hit && std::hypot(hx - t.x, hy - t.y) > qradius(t))) continue;
        const int base = t.kind == 0 ? 10 : t.kind == 1 ? 20 : -30;
        int pts = base;
        if (t.kind == 2) {
            g_q.combo = 0;
            sound(kSndBuzz);
        } else if (++g_q.combo > 1) {
            pts = int(float(base) * (1.0f + 0.1f * float(g_q.combo)));
        }
        score = std::max(0L, score + pts);
        t.active = false, t.dead_vb = long(g_vb);
        float px, py;
        qproject(t.x, t.y, px, py);
        g_q.pops.push_back({px, py, pts, g_vb});
        std::fprintf(stderr, "[training] vblank %lu: Quick Hit P%d hit a %s target: %+d (combo %d, stage score %ld)\n", g_vb,
                     g_q.cur + 1, t.kind == 0 ? "blue" : t.kind == 1 ? "red" : "penalty", pts, g_q.combo, score);
        return;
    }
    g_q.combo = 0;
}

bool quick_shooting() { return g_game == Game::kQuick && (g_q.step == QP::kRun || g_q.step == QP::kTail); }
bool quick_holds() { return g_game == Game::kQuick && g_screen == Screen::kMatch && !quick_shooting(); }
void qturn(int from) {
    for (int p = from; p < 2; ++p)
        if (g_q.players & (1u << p)) {
            g_q.cur = p;
            g_q.combo = 0, g_q.clock = 600, g_q.clock_on = false, g_q.pending = false, g_q.countdown = 0, g_q.prev_mag = -1;
            g_q.sc[size_t(p)][size_t(g_q.stage)] = 0;
            for (QTarget& t : g_q.t) t = QTarget{};
            g_q.pops.clear();
            std::fprintf(stderr, "[training] Quick Hit: stage %d, P%d's turn\n", g_q.stage + 1, p + 1);
            qstep(QP::kSetup);
            return;
        }
    qstep(g_q.stage >= 4 ? QP::kRankIn : QP::kTableIn);
}
void begin_quick() {
    g_q = Quick{};
    g_q.rng = uint32_t(g_vb * 2654435761u + 1);
    for (int p = 0; p < 2; ++p)
        if (g_joined[size_t(p)]) g_q.players |= 1u << p;
    std::fprintf(stderr, "[training] Quick Hit: players %u\n", g_q.players);
    qturn(0);
}
// The players' guns: the XM-2119 (the Wii's weapon 38: 24 rounds, one a pull), reloaded as usual.
void quick_guns() {
    constexpr uint32_t kXm = 1, kXmType = 0x244E78 + kXm * 0x24;
    static uint32_t param = 0;
    if (!param) {
        constexpr uint32_t orig = 0x244000 + kXm * 0x64;
        if (!(param = kernel::mm::pool_alloc(0x64))) return;
        for (uint32_t k = 0; k < 0x64; k += 4) wr<uint32_t>(param + k, rd<uint32_t>(orig + k));
        wr<uint32_t>(param + 0x5C, 2);  // (single shots only)
        wr<int32_t>(param + 4, 24);     // (its magazine)
    }
    for (int p = 0; p < 2; ++p)
        if (const uint32_t w = weapon_in_hand(p)) {
            if (rd<uint32_t>(w) != param) {
                wr<uint32_t>(w, param), wr<uint32_t>(w + 4, kXmType), wr<uint32_t>(w + 8, kXm), wr<int32_t>(w + 0x0C, 24);
                std::fprintf(stderr, "[training] vblank %lu: Quick Hit: P%d's gun -> XM-2119, single shot\n", g_vb, p + 1);
            }
            wr<int32_t>(w + 0x20, 1);
            if (g_q.step == QP::kSetup) wr<int32_t>(w + 0x0C, 24);  // (each turn starts with a full magazine)
        }
}
void run_quick() {
    const unsigned long t = qsince();
    // the turn's player's shots: rounds gone from the magazine since the last vblank (a reload fills it: no shot)
    if (const uint32_t w = weapon_in_hand(g_q.cur)) {
        const int mag = rd<int32_t>(w + 0x0C);
        if (quick_shooting() && g_q.prev_mag >= 0)
            for (int k = g_q.prev_mag - mag; k > 0; --k) qshot();
        g_q.prev_mag = mag;
    }
    static const int every = std::getenv("GSQUAD_TRAINING_SHOTS") ? std::atoi(std::getenv("GSQUAD_TRAINING_SHOTS")) : 0;
    if (every > 0 && g_vb % unsigned(every) == 0) {
        std::error_code ec;
        fs::create_directories("work/sm", ec);
        char f[64];
        std::snprintf(f, sizeof f, "work/sm/%06lu.ppm", g_vb);
        gpu::request_window_shot(f);
    }
    if (g_q.clock_on) {
        if (g_q.clock > 0 && g_q.clock % 2 == 0) {  // (the clock's last seconds, as the match's)
            const int r = g_q.clock / 2, e = r > 210 ? 0 : r > 150 ? 30 : r > 90 ? 10 : r > 30 ? 5 : 2;
            if (e && r % e == 0) sound(kSndTime);
        }
        if (g_q.clock > 0) --g_q.clock;
    }
    std::erase_if(g_q.pops, [](const QPopup& p) { return g_vb - p.vb > 30; });
    const int me = g_q.cur, stage = g_q.stage;
    switch (g_q.step) {
        case QP::kOff: break;
        case QP::kSetup:
            if (t >= 12) qstep(QP::kInstr), sound(kSndWindow);
            break;
        case QP::kInstr:
            if (t >= 12 && (g_ptr[size_t(me)].action || g_ptr[size_t(me)].start)) qstep(QP::kInstrClose), sound(kSndWindow);
            break;
        case QP::kInstrClose:
            if (t >= 10) qstep(QP::kWait);
            break;
        case QP::kWait:
            if (t >= 112) qstep(QP::kCount);
            break;
        case QP::kCount:
            if (t % 60 == 0 && t < 180) sound(kSndCount);
            if (t >= 182) {
                qwave();
                g_q.clock_on = true;
                sound(kSndChoose);
                qstep(QP::kRun);
            }
            break;
        case QP::kRun:
        case QP::kTail: {
            // life and the blink of its last 1.5 s (0x803c6490: the Wii's ticks left; even windows the target, odd
            // its blink model)
            for (QTarget& q : g_q.t)
                if (q.active && --q.life <= 0) q.active = false;
            qmove();
            bool scoring = false;
            for (const QTarget& q : g_q.t) scoring = scoring || (q.active && q.kind != 2);
            if (!scoring && !g_q.pending) g_q.pending = true, g_q.countdown = 30;
            if (g_q.pending && --g_q.countdown <= 0) g_q.pending = false, qwave();
            if (g_q.step == QP::kRun && g_q.clock <= 0) qstep(QP::kTail);
            if (g_q.step == QP::kTail && t >= 8) {
                g_q.clock_on = false;
                for (QTarget& q : g_q.t) q.active = false;
                g_q.done[size_t(me)][size_t(stage)] = true;
                std::fprintf(stderr, "[training] Quick Hit: stage %d, P%d scored %ld (total %ld)\n", stage + 1, me + 1, g_q.sc[size_t(me)][size_t(stage)], qtotal(me));
                qstep(QP::kDark);
            }
            break;
        }
        case QP::kDark:
            if (t >= 22) g_q.shown = 0, qstep(QP::kResult);
            break;
        case QP::kResult: {  // (the count: 31 ticks, a tick sound every k)
            const long score = g_q.sc[size_t(me)][size_t(stage)];
            const unsigned long k = t / 2;
            if (score <= 0 || k >= 31) {
                g_q.shown = score;
                qstep(QP::kResultWait);
                break;
            }
            g_q.shown = score * long(k) / 30;
            const long every = std::clamp(30L / std::max(1L, score), 2L, 15L);
            if (t % 2 == 0 && long(k) % every == 0) sound(kSndTime);
            break;
        }
        case QP::kResultWait:
            if (t >= 182 || (t >= 8 && (g_ptr[size_t(me)].action || g_ptr[size_t(me)].start))) qturn(me + 1);
            break;
        case QP::kTableIn:
            if (t >= 30) qstep(QP::kTable), sound(kSndWindow);
            break;
        case QP::kTable:
            if (t == kQMedalAt + 10) sound(kSndMedal);
            {  // (block for the static below)
                // GSQUAD_TEST_QUICK_TABLE_HOLD=n (testing): the table takes no Action before n vblanks (scripts press it at once)
                static const unsigned long table_hold =
                    std::getenv("GSQUAD_TEST_QUICK_TABLE_HOLD") ? std::strtoul(std::getenv("GSQUAD_TEST_QUICK_TABLE_HOLD"), nullptr, 10) : 8;
            for (int p = 0; p < 2; ++p)
                if ((g_q.players & (1u << p)) && t >= table_hold && (g_ptr[size_t(p)].action || g_ptr[size_t(p)].start)) {
                    sound(kSndWindow);
                    ++g_q.stage;
                    qturn(0);
                    break;
                }
            }
            break;
        case QP::kRankIn:
            if (t >= 40) qstep(QP::kRank);
            break;
        case QP::kRank:
            for (int p = 0; p < 2; ++p)
                if ((g_q.players & (1u << p)) && t >= 8 && (g_ptr[size_t(p)].action || g_ptr[size_t(p)].start)) {
                    sound(kSndWindow);
                    qstep(QP::kChoose);
                    break;
                }
            break;
        case QP::kChoose: {
            hover_sound(g_q.hover_sounded, g_q.hover);
            g_q.hover = -1;
            for (int p = 0; p < 2; ++p) {
                const Pointer& q = g_ptr[size_t(p)];
                if (!(g_q.players & (1u << p))) continue;
                int at = -1;
                for (int i = 0; i < 2; ++i) {
                    const float cx = i == 0 ? 208 : 433;
                    if (inside(q, cx - 87, 390 - 46, cx + 87, 390 + 46)) at = i;
                }
                if (at >= 0) g_q.hover = at;
                if (q.shot && at >= 0 && t >= 8) {
                    sound(kSndChoose);
                    g_q.choice = at;
                    qstep(QP::kChosen);
                    break;
                }
            }
            break;
        }
        case QP::kChosen:
            if (t >= 20) {
                if (g_q.choice == 0) {
                    begin_quick();
                } else {
                    qstep(QP::kOff);
                    end_exercise(false);
                    open(Screen::kMenu);
                }
            }
            break;
    }
}

// ---- Quick Hit's drawing
// The targets (into the game's picture): each up at its place, its blink model in the blink windows; shot ones break
// into pieces flying out and falling (the Wii plays the model's break motion) for half a second.
void draw_qtargets(Draw& d) {
    static const int kBlink[19] = {-1, 0, 1, 3, 5, 7, 9, 11, 13, 15, 18, 21, 24, 27, 30, 33, 37, 41, 45};
    d.clip_ext = 4000;
    for (const QTarget& t : g_q.t) {
        const bool dead = !t.active && t.dead_vb >= 0 && g_vb - unsigned(t.dead_vb) < 30;
        if (!t.active && !dead) continue;
        int m = t.kind;
        if (t.active) {
            const int ticks = (t.life + 1) / 2;
            for (int i = 1; i < 18; ++i)
                if (ticks > kBlink[i] && ticks <= kBlink[i + 1]) m = i % 2 ? 3 + t.kind : t.kind;
        }
        const QModel& qm = g_qmodels[size_t(m)];
        if (qm.tris.empty()) continue;
        const float age = dead ? float(g_vb - unsigned(t.dead_vb)) : 0;
        const float fade = dead ? clamp01((30.0 - age) / 12.0) : 1.0f;
        for (size_t i = 0; i < qm.tris.size(); ++i) {
            const BoardTri& b = qm.tris[i];
            float ox = 0, oy = 0, oz = 0, rot = 0, cx = 0, cy = 0;
            if (dead) {
                const int k = qm.piece[i];
                const uint32_t h = (t.seed ^ uint32_t(k) * 0x9E3779B9u) * 2246822519u;
                const float a = (float(k) + 0.5f) / kQPieces * 6.2831853f - 3.14159265f;
                const float sp = 0.010f + 0.008f * float(h & 0xFF) / 255.0f;
                cx = std::cos(a) * qm.r * 0.6f, cy = std::sin(a) * qm.r * 0.6f;
                ox = std::cos(a) * sp * age, oy = std::sin(a) * sp * age + 0.012f * age - 0.0011f * age * age, oz = 0.006f * age;
                rot = (float((h >> 8) & 0xFF) / 255.0f - 0.5f) * 0.5f * age;
            }
            gpu::dev::UiVert v[3];
            bool ok = true;
            for (int c = 0; c < 3; ++c) {
                float mx = b.x[c], my = b.y[c];
                if (dead) {
                    const float rx = mx - cx, ry = my - cy, cr = std::cos(rot), sr = std::sin(rot);
                    mx = cx + rx * cr - ry * sr, my = cy + rx * sr + ry * cr;
                }
                ok = ok && project(t.x + t.scale * mx + ox, t.y + t.scale * my + oy - 1.5f, kQZ + t.scale * b.z[c] + oz, v[c].x, v[c].y);
                v[c].u = b.u[c], v[c].v = b.v[c];
                const uint32_t col = b.col[c];
                v[c].col = (col & 0x00FFFFFFu) | uint32_t(float(col >> 24) * fade + 0.5f) << 24;
            }
            if (ok) d.tri(g_qtex[size_t(b.tex)], v[0], v[1], v[2]);
        }
    }
    d.clip_ext = 0;
}
// TRAINING.gvx sprites of Quick Hit
enum : int {
    kQhStage = 77, kQhFinal = 53, kQhTotal = 7, kQhPlus = 97, kQhMinus = 132, kQhCell = 14, kQhRow = 13, kQhWin = 15,
    kQhDash = 8, kQhMedal = 16, kQhBlue = 101, kQhRed = 100, kQhCross = 99, kQh10p = 59, kQh20p = 58, kQhM30p = 57,
};
int qh_head_digit(int n) { return n <= 4 ? 137 - n : 43; }        // 1 -> 136 .. 4 -> 133, 5 -> 43
int qh_big_stage_digit(int n) { return 152 - n; }                 // "Stage n": 1 -> 151 .. 4 -> 148
int qh_big_digit(int d) { return 161 - d; }                       // the result's count: 0 -> 161 .. 9 -> 152
int qh_pop_digit(int d) { return 181 - d; }                       // SCORE_NUM 0..9 = 181..172
int qh_label(int p) { static const int k[4] = {163, 162, 107, 65}; return k[p & 3]; }  // 1P..4P (big)
int qh_small_label(int p) { return 12 - p; }                      // 1P..4P (small: 12..9)
void ag_digits(Draw& d, long v, float right, float y, float scale) {  // (ANIME_GAME's small white digits, right-aligned)
    const std::string s = std::to_string(v);
    float x = right;
    for (auto it = s.rbegin(); it != s.rend(); ++it)
        if (size_t(180) < g_ag_sheet.spr.size()) {  // (31-wide cells, glyph in the middle; the Wii sets them 17 apart)
            const int n = 180 - (*it - '0');
            x -= 17 * scale;
            d.sprite(g_ag_sheet, n, x + 8.5f * scale - d.width(g_ag_sheet, n, scale) / 2, y, scale);
        }
}
// "Stage n" / "Final Stage" centred on (320, y)
void qh_stage_label(Draw& d, int stage, float y, float a = 1, float size = 1) {
    const Sheet& s = g_tr_sheet;
    if (stage >= 4) {
        d.centred(s, kQhFinal, 320, y, 0.78f * size, alpha(a));
        return;
    }
    const float k = 0.75f * size, w = d.width(s, kQhStage, k) + d.width(s, qh_big_stage_digit(stage + 1), k) + 4;
    d.sprite(s, kQhStage, 320 - w / 2, y - 30 * k, k, alpha(a));
    d.sprite(s, qh_big_stage_digit(stage + 1), 320 + w / 2 - d.width(s, qh_big_stage_digit(stage + 1), k), y - 30 * k, k, alpha(a));
}
// The stage table (between stages and under the rank), as the Wii's: 1P-4P x stages 1-5 and Total, six equal columns of
// blue cells (TRAINING sprite 14's inside) between thin light lines; numbers right-aligned in ANIME_GAME's white digits,
// "-" for who doesn't play a stage that was played, nothing in the stages still to come; each played stage's best score
// with its medal (16) at the cell's left. y0: the header's centre. mt: vblanks since the newest stage's medal came in
// (< 0: not yet). As the Wii (video, 30 fps): it fades in from a little larger over 12 vblanks, then glints white (its
// light, 15, added) 18 vblanks after it began and every 30 after that, each glint gone in 8.
void qh_table(Draw& d, float y0, float a, long mt) {
    const Sheet& s = g_tr_sheet;
    constexpr float x0 = 181, x1 = 514, rowh = 26.7f;
    const float colw = (x1 - x0) / 6, gy = y0 + 13;
    const Sprite& cp = s.spr[kQhCell];
    if (cp.tex >= 0) {  // (the cell sprite's blue inside, stretched over the grid)
        const auto& ct = s.tex[size_t(cp.tex)];
        const float u0 = (float(cp.x0) + 4) / float(ct->w), u1 = (float(cp.x1) - 4) / float(ct->w);
        const float v0 = (float(cp.y0) + 8) / float(ct->h), v1 = (float(cp.y0) + 30) / float(ct->h);
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 6; ++c)
                d.quad(ct, x0 + float(c) * colw, gy + float(r) * rowh, x0 + float(c + 1) * colw, gy + float(r + 1) * rowh, u0, v0, u1, v1,
                       rgba(255, 255, 255, int(255 * a)));
    }
    const uint32_t line = rgba(200, 210, 220, int(230 * a));
    for (int c = 0; c <= 6; ++c) d.solid(x0 + float(c) * colw - 0.6f, gy, x0 + float(c) * colw + 0.6f, gy + 4 * rowh, line);
    for (int r = 0; r <= 4; ++r) d.solid(x0, gy + float(r) * rowh - 0.6f, x1, gy + float(r) * rowh + 0.6f, line);
    for (int c = 0; c < 5; ++c) d.centred(s, qh_head_digit(c + 1), x0 + (float(c) + 0.5f) * colw, y0, 0.75f, alpha(a));
    d.centred(s, kQhTotal, x0 + 5.5f * colw, y0, 0.75f, alpha(a));
    for (int p = 0; p < 4; ++p) d.centred(s, qh_label(p), x0 - 31, gy + (float(p) + 0.5f) * rowh, 0.6f, alpha(a));
    if (a < 1) return;
    // the stages played so far (by everyone who plays) and each one's best
    int played = 0;
    while (played < 5 && g_q.done[size_t(g_q.cur)][size_t(played)]) ++played;
    for (int p = 0; p < 2; ++p)
        if (g_q.players & (1u << p)) {
            int n = 0;
            while (n < 5 && g_q.done[size_t(p)][size_t(n)]) ++n;
            played = std::max(played, n);
        }
    for (int c = 0; c < 6; ++c) {
        if (c < 5 && c >= played) continue;  // (still to come: empty)
        long best = -1;
        if (c < 5)
            for (int p = 0; p < 2; ++p)
                if ((g_q.players & (1u << p)) && g_q.done[size_t(p)][size_t(c)]) best = std::max(best, g_q.sc[size_t(p)][size_t(c)]);
        const float cx0 = x0 + float(c) * colw, cx1 = cx0 + colw;
        for (int p = 0; p < 4; ++p) {
            const float ry = gy + (float(p) + 0.5f) * rowh;
            const bool joined = p < 2 && (g_q.players & (1u << p));
            if (!joined || (c < 5 && !g_q.done[size_t(p)][size_t(c)])) {
                d.solid((cx0 + cx1) / 2 - 18, ry - 1, (cx0 + cx1) / 2 + 18, ry + 1, kWhite);
                continue;
            }
            const long v = c == 5 ? qtotal(p) : g_q.sc[size_t(p)][size_t(c)];
            const bool newest = c == played - 1;
            if (c < 5 && v == best && (!newest || mt >= 0)) {
                const float in = newest ? clamp01(double(mt) / 12) : 1;
                d.centred(s, kQhMedal, cx0 + 11, ry, 1.15f - 0.15f * in, alpha(in));
                if (newest && mt >= 18) {  // (the glint)
                    const float g = 1 - clamp01(double((mt - 18) % 30) / 8);
                    if (g > 0) {
                        d.add = true;
                        d.centred(s, kQhWin, cx0 + 11, ry, 1.0f, rgba(255, 255, 255, int(255 * g)));
                        d.centred(s, kQhMedal, cx0 + 11, ry, 1.0f, rgba(255, 255, 255, int(255 * g)));
                        d.add = false;
                    }
                }
            }
            ag_digits(d, v, cx1 - 4, ry - 13.5f, 0.66f);
        }
    }
}
void draw_quick(Draw& d) {
    if (!g_quick_ready) return;
    const unsigned long t = qsince();
    const Sheet& s = g_tr_sheet;
    const QP st = g_q.step;
    const int me = g_q.cur;
    draw_clock(d, g_q.clock);
    // the turn's stage score, top left (out at the widescreen picture's left edge), as the match's
    const float side = std::floor(game_overlay::screen_side());
    const bool p2 = range_cur() == 1;  // (player 2's turn: the score box right, the stage table left)
    score_box(d, g_q.sc[size_t(me)][size_t(g_q.stage)], p2);
    d.clip_ext = 4000;
    // the stage table, top right (out at the right edge): the stage's score and the total of each player. Its rows are
    // the row sprite (110 x 20: lines at x 4, 48, 105) one under the other, their lines shared; the numbers right-aligned
    // in the cells (the Wii's x 549 / 606), "-" for who doesn't play.
    {
        const float x0 = p2 ? -side + 16 + 28 : side + 503, y0 = 22, rh = 19;
        d.centred(s, qh_head_digit(g_q.stage + 1), x0 + 26, y0 - 10, 0.5f);
        d.centred(s, kQhTotal, x0 + 76.5f, y0 - 10, 0.5f);
        for (int p = 0; p < 4; ++p) {
            const float y = y0 + rh * float(p);
            d.sprite(s, kQhRow, x0, y, 1, kWhite, 110, 20);
            d.centred(s, qh_small_label(p), x0 - 14, y + 10, 0.6f);
            const bool joined = p < 2 && (g_q.players & (1u << p));
            if (!joined) {
                d.solid(x0 + 26 - 7, y + 9, x0 + 26 + 7, y + 11.5f, kWhite);
                d.solid(x0 + 76.5f - 18, y + 9, x0 + 76.5f + 18, y + 11.5f, kWhite);
                continue;
            }
            const bool played = p < me || (p == me && st != QP::kSetup) || g_q.done[size_t(p)][size_t(g_q.stage)];
            if (played) ag_digits(d, g_q.sc[size_t(p)][size_t(g_q.stage)], x0 + 46, y + 3.5f, 0.3f);
            else d.solid(x0 + 26 - 7, y + 9, x0 + 26 + 7, y + 11.5f, kWhite);
            ag_digits(d, qtotal(p), x0 + 103, y + 3.5f, 0.3f);
        }
    }
    d.clip_ext = 0;
    // the popups (+N white, -30 with a red minus), and the run of hits
    for (const QPopup& p : g_q.pops) {
        // (the Wii's size, ~21 px high, each glyph at its own width: they overlapped at 20 apart)
        constexpr float k = 0.7f, gap = 1;
        const std::string v = std::to_string(std::abs(p.pts));
        const int sign = p.pts < 0 ? kQhMinus : kQhPlus;
        float w = d.width(s, sign, k);
        for (char c : v) w += gap + d.width(s, qh_pop_digit(c - '0'), k);
        float x = p.x - w / 2;
        d.sprite(s, sign, x, p.y - 14, k, p.pts < 0 ? rgba(255, 40, 40) : kWhite);
        x += d.width(s, sign, k) + gap;
        for (char c : v) {
            d.sprite(s, qh_pop_digit(c - '0'), x, p.y - 14, k);
            x += d.width(s, qh_pop_digit(c - '0'), k) + gap;
        }
    }
    if ((st == QP::kRun || st == QP::kTail) && g_q.combo >= 2) {
        char n[8];
        std::snprintf(n, sizeof n, "%d", g_q.combo);
        digits_right(d, s, n, 538, 384, 0.55f, hit_digit, 46);
        d.sprite(s, kTmHit, 536, 398, 0.9f);
    }
    // the stage's instructions
    if (st == QP::kInstr || st == QP::kInstrClose) {
        const float k = st == QP::kInstr ? ease_out(fade_k(t, 8)) : 1 - ease_out(fade_k(t, 8));
        static const float pw[5] = {279, 338, 378, 338, 339}, ph[5] = {186, 147, 190, 150, 186}, pcy[5] = {217, 216, 215, 216, 220};
        const int g = g_q.stage;
        panel(d, 321, pcy[g], pw[g], ph[g], k);
        if (k >= 1) switch (g) {
                case 0:
                    d.centred(s, kQhBlue, 265, 170, 0.8f), d.centred(s, kQhRed, 375, 170, 0.8f);
                    d.centred(s, kQh10p, 265, 214, 0.8f), d.centred(s, kQh20p, 375, 214, 0.8f);
                    d.centred(s, 56, 320, 247, 0.97f), d.centred(s, 55, 320, 280, 0.97f);
                    break;
                case 1: d.centred(s, 28, 321, 200, 0.97f), d.centred(s, 27, 321, 240, 0.97f); break;
                case 2:
                    d.centred(s, kQhCross, 204, 178, 0.72f), d.centred(s, kQhM30p, 204, 225, 0.8f);
                    d.centred(s, 26, 350, 200, 0.97f), d.centred(s, 25, 350, 250, 0.97f);
                    break;
                case 3: d.centred(s, 24, 321, 198, 0.97f), d.centred(s, 23, 321, 242, 0.97f); break;
                default: d.centred(s, 22, 321, 186, 0.97f), d.centred(s, 21, 321, 239, 0.97f); break;
            }
        d.centred(s, player_sprite(me), 320, 351, 0.87f, alpha(k));
        if (st == QP::kInstr && t >= 8) help_bar(d, kTmPrompt, s, 128.5f, 402, true);
    }
    if (st == QP::kInstr || st == QP::kInstrClose || st == QP::kWait || (st == QP::kCount && t < 120))
        qh_stage_label(d, g_q.stage, 96, st == QP::kCount && t > 104 ? 1 - fade_k(t - 104, 16) : 1);
    if (st == QP::kCount) {
        const int n = int(t / 60);
        if (n < 3) d.centred(s, count_sprite(3 - n), 320, 235, 0.75f * pop(t % 60));
    }
    // the stage's result: the picture darkened, "Stage n" and the score counted up
    if (st == QP::kDark || st == QP::kResult || st == QP::kResultWait) {
        d.wide_fill(rgba(0, 0, 0, int(180 * (st == QP::kDark ? fade_k(t, 22) : 1))));
        if (st != QP::kDark) {
            qh_stage_label(d, g_q.stage, 155, 1, 1.2f);  // (sizes as the Wii's: label ~36 px high, digits ~39 set close)
            const std::string v = std::to_string(g_q.shown);
            // (glyphs ~49 wide in their 78-wide sprites: 46 at this size, set 48 apart; ~44 high as the Wii's)
            const float step = 48, x0 = 320 - step * float(v.size()) / 2;
            for (size_t i = 0; i < v.size(); ++i) d.centred(s, qh_big_digit(v[i] - '0'), x0 + step * (float(i) + 0.5f), 229, 0.93f);
        }
    }
    if (st == QP::kTableIn || st == QP::kTable) {
        d.wide_fill(rgba(0, 0, 0, 180));
        qh_table(d, 170, st == QP::kTableIn ? fade_k(t, 30) : 1, st == QP::kTable ? long(t) - long(kQMedalAt) : -1);
        if (st == QP::kTable) help_bar(d, kTmPrompt, s, 128.5f, 402, true);
    }
    if (st == QP::kRankIn || st == QP::kRank || st == QP::kChoose || st == QP::kChosen) {
        d.wide_fill(rgba(0, 0, 0, int(180 * (st == QP::kRankIn ? fade_k(t, 16) : 1))));
        const float a = st == QP::kRankIn ? fade_k(t > 22 ? t - 22 : 0, 12) : 1;
        std::vector<std::pair<long, int>> rows;
        for (int p = 0; p < 2; ++p)
            if (g_q.players & (1u << p)) rows.push_back({qtotal(p), p});
        std::stable_sort(rows.begin(), rows.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
        if (a > 0) {
            d.sprite(s, kTmRankHead, 358, 15, 0.92f, alpha(a));
            for (int i = 0; i < 4; ++i) {
                const float ly = 85.0f + 50.0f * float(i);
                d.sprite(s, kTmRankLine, 161, ly - 12, 1, alpha(a), 305, 24);
                int rank = i;
                if (size_t(i) < rows.size())
                    while (rank > 0 && rows[size_t(rank - 1)].first == rows[size_t(i)].first) --rank;
                d.sprite(s, rank_sprite(rank), 173, ly - 34, 0.8f, alpha(a));
                if (size_t(i) < rows.size() && a >= 1) {
                    d.sprite(s, rows[size_t(i)].second == 0 ? kTrP1 : kTrP2, 258, ly - 33, 0.6f);
                    digits_right(d, s, std::to_string(rows[size_t(i)].first), 451, ly - 35, 0.78f, rank_digit, 30);
                } else if (a >= 1) {
                    d.sprite(s, kTmDash, 258, ly - 26, 1, kWhite, 35, 14);
                    d.sprite(s, kTmDash, 368, ly - 26, 1, kWhite, 69, 14);
                }
            }
        }
        if (st == QP::kRankIn || st == QP::kRank) qh_table(d, 278, a, long(t) + 12);
        if (st == QP::kRank) help_bar(d, kTmPrompt, s, 128.5f, 402, true);
        if (st == QP::kChoose || st == QP::kChosen) {
            for (int i = 0; i < 2; ++i) {
                const float cx = i == 0 ? 208 : 433, cy = 390;
                const bool lit = g_q.hover == i || (st == QP::kChosen && g_q.choice == i);
                d.add = true;
                d.centred(s, lit ? kTrPlateYellow : kTrPlateRed, cx, cy, 0.86f, rgba(255, 255, 255, lit ? 230 : 150));
                d.add = false;
                d.centred(s, kTrPlateMetal, cx, cy, 0.83f);
                d.centred(s, i == 0 ? kTrRetry : kTrEnd, cx, cy, 0.8f);
            }
            dots(d);
        }
    }
}
void preload_quick() {
    try {
        load_quick();
        g_quick_ready = true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[training] Quick Hit can't start: %s (import the Wii files again: Game files page)\n", e.what());
    }
}
void start_quick() {
    g_game = Game::kQuick;
    g_q = Quick{};
    for (int i = 0; i < 3000 && (!g_match_ready || !g_quick_ready) && !g_match_failed; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (!g_quick_ready || !g_match_ready) {
        open(Screen::kMenu);
        return;
    }
    g_player = 0;
    start_exercise();
    range_set(true);
}
bool range_game() { return g_game == Game::kShooting || g_game == Game::kQuick; }
int range_cur() { return g_game == Game::kQuick ? (g_q.step == QP::kOff ? 0 : g_q.cur) : (g_m.step == MP::kOff ? 0 : g_m.cur); }

// Who is sent into the game (Start pressed for them): the Combat Exercise's player; the match's players.
unsigned starters() {
    if (g_game == Game::kCombat) return 1u << g_player;
    unsigned m = 0;
    for (int p = 0; p < 2; ++p)
        if (g_joined[size_t(p)]) m |= 1u << p;
    return m;
}

void start_exercise() {
    g_result_started = false;
    if (g_game == Game::kCombat) std::fprintf(stderr, "[training] Combat Exercise, level %d, player %d\n", g_level + 1, g_player + 1);
    build_routes();
    g_playing = true;
    open(Screen::kLoading);
    phase(Phase::kStarting);
}
void end_exercise(bool retry) {
    g_retry_after_exit = retry;
    phase(Phase::kExit);
}

constexpr unsigned long kLoadingOutFrom = 50, kLoadingOutEnd = 70;  // vblanks into the run

void run_exercise() {
    const int st = flow();
    switch (g_phase) {
        case Phase::kIdle: break;
        case Phase::kStarting: {
            // Start for the player, pressed and let go, until the game has started.
            const unsigned long t = g_vb - g_phase_vb;
            io::force_start(t % 30 < 8 ? starters() : 0);
            if (st >= 2 && st <= 7) io::force_start(0), phase(Phase::kSelect);
            else if (t > 60 * 90) io::force_start(0), end_exercise(false);  // didn't start
            break;
        }
        case Phase::kSelect:
            if (st == 14) phase(Phase::kRun);  // (our loading picture stays up a little longer, see kRun)
            break;
        case Phase::kFailed: break;  // (Retry / End up, the game held; run_retry goes on)
        case Phase::kRun:
        case Phase::kCleared: {
            if (range_game()) {
                // (the loading picture fades out over the range and its board; then the match / Quick Hit)
                const unsigned long t = g_vb - g_phase_vb;
                if (g_screen == Screen::kLoading) {
                    g_loading_alpha = t <= kLoadingOutFrom ? 1.0f : 1.0f - float(t - kLoadingOutFrom) / float(kLoadingOutEnd - kLoadingOutFrom);
                    if (t >= kLoadingOutEnd) g_loading_alpha = 1.0f, open(Screen::kMatch);
                }
                if (g_game == Game::kQuick) {
                    if (g_screen == Screen::kMatch && g_q.step == QP::kOff && g_phase == Phase::kRun) begin_quick();
                    if (g_q.step != QP::kOff) run_quick();
                } else {
                    if (g_screen == Screen::kMatch && g_m.step == MP::kOff && g_phase == Phase::kRun) begin_match();
                    if (g_m.step != MP::kOff) run_match();
                }
                if (st == 26 || st == 0) end_exercise(false), open(Screen::kMenu);  // (out some other way)
                break;
            }
            if (g_screen == Screen::kLoading) {
                // The arcade's "MISSION 1" briefing still shows for ~40 vblanks into state 14, fading into the
                // mission: our loading picture stays up over it, then fades out into the mission itself.
                const unsigned long t = g_vb - g_phase_vb;
                if (t >= kLoadingOutEnd) g_loading_alpha = 1.0f, open(Screen::kNone);
                else g_loading_alpha = t <= kLoadingOutFrom ? 1.0f : 1.0f - float(t - kLoadingOutFrom) / float(kLoadingOutEnd - kLoadingOutFrom);
            }
            const uint32_t o = player_obj();
            const uint32_t route = o ? rd<uint32_t>(o + 0x100) : 0;
            const float frame = o ? rd<float>(o + 0x10C) : 0;
            static bool clock_started = false, clock_stopped = false;
            if (g_vb - g_phase_vb < 2 && g_phase == Phase::kRun) clock_started = clock_stopped = false;
            if (route && route == g_route_a && frame < 1100.0f) {
                // (both players' objects: the path the game follows is P1's even when P2 plays alone)
                for (uint32_t p = 0; p < 2; ++p)
                    if (const uint32_t po = rd<uint32_t>(kPlayers + p * kPlayerStride + 0xF4); ram(po) && rd<uint32_t>(po + 0x100) == g_route_a)
                        wr<float>(po + 0x10C, 1100.0f);
                obs_clock(false);
            }
            if (g_phase == Phase::kRun && time_attack_up()) {
                // (The Wii: 1000 damage, then Retry / End. Here Retry / End at once, the game held still behind it.)
                std::fprintf(stderr, "[training] Time Attack: time up\n");
                phase(Phase::kFailed);
                open(Screen::kRetry);
                break;
            }
            if (route && route == g_route_b) {
                if (!clock_started && frame <= 10.0f) {
                    clock_started = true;
                    if (const uint32_t w = task_data(0x29); ram(w)) wr<int32_t>(w + 0x28, 0), wr<int32_t>(w + 0x2C, 0);
                    obs_clock(true);
                }
                const int q = qte_result();
                if (q == 1 && !clock_stopped) clock_stopped = true, obs_clock(false);
                static const float clear_at = [] {
                    const char* e = std::getenv("GSQUAD_TEST_CLEAR_AT");
                    return e ? float(std::atof(e)) : kClearFrame;
                }();
                static const bool trace_path = std::getenv("GSQUAD_TRACE_PATH") != nullptr;
                if (trace_path && frame > 1590.0f && frame < 1650.0f)
                    std::fprintf(stderr, "[training] vblank %lu: path frame %.1f flow %d\n", g_vb, frame, st);
                // (as the Wii: the door at the top of the stairs swings open, then a quick fade to black; the
                // arcade's stage clear -- its MISSION ABORTED text, then the mission result -- comes behind it)
                static unsigned long fade_vb = 0;
                if (frame > kFadeFrame && g_screen == Screen::kNone && !g_result_started) open(Screen::kBlack), fade_vb = g_vb;
                if (g_screen == Screen::kBlack) g_black_alpha = clamp01(double(g_vb - fade_vb + 1) / kFadeVblanks);
                if ((frame > clear_at || (g_screen == Screen::kBlack && g_black_alpha >= 1.0f)) && g_phase == Phase::kRun) {
                    for (uint32_t p = 0; p < 2; ++p)  // stage cleared (both objects, as the frame above)
                        if (const uint32_t po = rd<uint32_t>(kPlayers + p * kPlayerStride + 0xF4); ram(po) && rd<uint32_t>(po + 0x100) == g_route_b)
                            wr<uint32_t>(po + 0x168, rd<uint32_t>(po + 0x168) | 1);
                    phase(Phase::kCleared);
                }
            }
            // No game over: the continue countdown kept up (record +0x19C).
            const uint32_t rec = kPlayers + uint32_t(g_player) * kPlayerStride;
            if (rd<uint8_t>(rec + 8) == 8 && rd<int16_t>(rec + 0x19C) < 600) wr<int16_t>(rec + 0x19C, 1439);
            // The arcade's stage clear (state 19) says MISSION ABORTED (no mission success flag): our black stays
            // over it until its mission result begins (inside state 19).
            if (g_screen == Screen::kBlack && (g_result_started || (st != 14 && st != 19))) g_black_alpha = 1.0f, open(Screen::kNone);
            if (g_phase == Phase::kCleared && st == 7) {
                const long score = rd<int32_t>(rec + 0x30);
                std::fprintf(stderr, "[training] cleared: score %ld\n", score);
                log_run(score, g_level, g_player);
                end_exercise(false);
                open(Screen::kLevel);
            }
            if (st == 26 || st == 0) end_exercise(false), open(Screen::kLevel);  // (out some other way)
            break;
        }
        case Phase::kExit:
            // The game sent out of its game (GameExit) and back to the attract.
            if (st != 34 && st >= 2 && st < 34) set_flow(34);
            if (g_vb - g_phase_vb > 30 && (st < 2 || st > 34)) {
                g_playing = false;
                range_set(false), g_m.step = MP::kOff, g_q.step = QP::kOff;
                phase(Phase::kIdle);
                const bool retry = g_retry_after_exit;
                g_retry_after_exit = false;
                if (retry) start_exercise();
            }
            if (g_vb - g_phase_vb > 60 * 30) g_playing = false, range_set(false), g_m.step = MP::kOff, g_q.step = QP::kOff, phase(Phase::kIdle);
            break;
    }
}

// The hooks (hooks.cpp guest_hook sends these entries here while Training mode is on).
bool select_ctrl(Cpu& c) {  // fn_000d07e0(SEL_STAGE*)
    const uint32_t s = rd<uint32_t>(c.esp + 4);
    if (g_phase != Phase::kSelect || !ram(s)) return false;
    const int32_t step = rd<int32_t>(s + 0x50);
    // Choosing (step 1), once the panels are open: the countdown runs out now, with mission 1 (panel 0) and the
    // chosen level as the choice. (Written once: the panel set every frame restarts its preview each time.)
    if (step == 1 && rd<int32_t>(s) > 1 && rd<int32_t>(s) < 1800 - 90) {
        wr<int32_t>(s + 4, 0);
        for (uint32_t i = 0; i < 3; ++i) wr<int32_t>(s + 0x54 + i * 4, g_level), wr<int32_t>(s + 0x64 + i * 4, g_level);
        wr<int32_t>(s, 1);
    }
    return false;
}
bool route_info(Cpu& c) {  // fn_00099ad0(stage id) -> {first route, 0, 0}
    if (!exercising() || !g_info) return false;
    c.eax = g_info;
    c.esp += 4;
    return true;
}
bool route_from_index(Cpu& c) {  // fn_000999d0(id) -> route record
    const uint32_t id = rd<uint32_t>(c.esp + 4);
    if (!g_info || (id != 0x4c && id != 0x4d)) return false;
    c.eax = id == 0x4c ? g_route_a : g_route_b;
    c.esp += 4;
    return true;
}
// The route's event runner (fn_0009c280(player record), every frame): on the first route past frame 1100 the Wii
// removes every enemy each frame (its 0x800bbd64; the arcade's fn_0006c340: the 24 enemy slots at [0x450FE4]) --
// the guards met on the way to the basement door aren't part of the exercise. The second route's enemies (the
// basement Time Attack on) come after.
bool route_events(Cpu& c) {
    if (g_range) {  // (the range: no events at all, and no enemies -- mission 1's own would shoot past the camera)
        const Cpu saved = c;
        call_indirect(c, 0x0006c340, 0);
        c = saved;
        c.esp += 4;
        return true;
    }
    if (g_phase != Phase::kRun || !g_route_a) return false;
    const uint32_t rec = rd<uint32_t>(c.esp + 4), o = ram(rec) ? rd<uint32_t>(rec + 0xF4) : 0;
    if (!ram(o) || rd<uint32_t>(o + 0x100) != g_route_a || rd<float>(o + 0x10C) < 1100.0f) return false;
    const Cpu saved = c;
    call_indirect(c, 0x0006c340, 0);
    c = saved;
    return false;
}
bool g_attack_in_call = false;
bool attack_interval(Cpu& c) {  // fn_0006c680(eax ENEMY*, mode): enemy work (+0x14) +0x28 interval, +0x3C count
    if (g_attack_in_call || !exercising()) return false;
    const uint32_t e = c.eax, w = ram(e) ? rd<uint32_t>(e + 0x14) : 0;
    if (!ram(w)) return false;
    const int32_t old_iv = rd<int32_t>(w + 0x28), old_n = rd<int32_t>(w + 0x3C);
    g_attack_in_call = true;
    const Cpu saved = c;
    jump_indirect(c, 0x0006c680);
    c = saved;
    g_attack_in_call = false;
    if (rd<int32_t>(w + 0x3C) == 0 && (old_n != 0 || rd<int32_t>(w + 0x28) != old_iv)) {
        // Reset: base (byte 0x21B47C[type], seconds) / (missions done + 1) / (level 0 ? 1 : 2) x the level's factor.
        const int lv = std::clamp(rd<int32_t>(kGw + 0x30), 0, 15), count = rd<int8_t>(kGw + 0x40);
        const float base = float(rd<uint8_t>(0x21B47C + rd<uint32_t>(w + 0x40)));
        const float t = base / float(count + 1) / float(std::min(lv, 1) + 1) * kLevelMul[lv];
        wr<int32_t>(w + 0x28, int32_t(std::lround(t * 60.0f)));
    }
    c.esp += 4;  // (returned)
    return true;
}

// The result's EVENT row is the Wii's LEVEL row in the Combat Exercise: its level's bonus (1000 at Lv.1 .. 35000 at
// Lv.16), doubled for each event cleared after the first. init_stage_result_sub (fn_000b84f0, RESWORK* arg) puts the
// EVENT bonus (5000, doubled per event) at +0x2C+p*4 (shown from its copy at +0x4C) and adds the rows to the score.
constexpr int32_t kLevelBonus[16] = {1000, 2000, 3000, 4000, 5000, 7000, 9000, 11000, 13000, 15000, 18000, 21000, 24000, 27000, 30000, 35000};
bool g_result_in_call = false;
bool result_bonus(Cpu& c) {
    if (g_result_in_call || !exercising()) return false;
    const uint32_t res = rd<uint32_t>(c.esp + 4);
    g_result_in_call = true;
    const Cpu saved = c;
    jump_indirect(c, 0x000b84f0);
    c = saved;
    g_result_in_call = false;
    if (ram(res))
        for (int p = 0; p < 2; ++p) {
            const uint32_t stats = kPlayers + uint32_t(p) * kPlayerStride + 0x28;  // (get_player_score)
            const int n = std::clamp(rd<int32_t>(stats + 0xA0), 1, 12);
            const int32_t level = kLevelBonus[std::clamp(g_level, 0, 15)] << (n - 1), event = rd<int32_t>(res + 0x2C + 4 * p);
            wr<int32_t>(res + 0x2C + 4 * p, level);
            wr<int32_t>(res + 0x4C + 4 * p, level);
            wr<int32_t>(stats + 8, std::clamp(rd<int32_t>(stats + 8) + level - event, 0, 99999999));
            std::fprintf(stderr, "[training] vblank %lu: result P%d: level bonus %d (events %d; the event bonus was %d)\n", g_vb, p + 1, level, n, event);
        }
    g_result_started = true;
    c.esp += 4;  // (returned)
    return true;
}

}  // namespace

// (before the match begins -- the mission loading under our picture -- the first turn's, player 1's: both guns showed
// at the start)
bool gun_hidden(int p) { return on() && range_game() && g_playing && p != range_cur(); }

bool on() {
    static const bool v = [] {
        const char* m = std::getenv("GSQUAD_GAME_MODE");
        return kBuilt && m && !std::strcmp(m, "training") && fs::exists("work/wiidata/import.txt");
    }();
    return v;
}
fs::path overlay_dir() {
    static std::once_flag once;
    static fs::path dir;
    std::call_once(once, [] {
        if (!on()) return;
        std::error_code ec;
        const fs::path file = kOverlay / "spr_anime_game.xts", stamp = kOverlay / "version.txt";
        int v = 0;
        if (std::ifstream f(stamp); f) f >> v;
        if (v == kLabelVersion && fs::is_regular_file(file, ec)) {
            dir = kOverlay;
            if (std::ifstream r(kOverlay / "range.txt"); r) r >> g_range_obj;
            return;
        }
        std::vector<uint8_t> a = read_all(media_dir() / "spr_anime_game.xts");
        if (!make_level_label(a)) {
            std::fprintf(stderr, "[training] spr_anime_game.xts isn't as expected: the result keeps its EVENT label\n");
            return;
        }
        fs::create_directories(kOverlay, ec);
        std::ofstream o(file, std::ios::binary);
        o.write(reinterpret_cast<const char*>(a.data()), std::streamsize(a.size()));
        // The firing range's room (Shooting Match, Quick Hit): appended to mission 1's stage set.
        fs::remove(kOverlay / "range.txt", ec);
        try {
            g_range_obj = ninja::convert_range("work/wiidata/files", media_dir(), kOverlay);
            std::ofstream(kOverlay / "range.txt") << g_range_obj << '\n';
        } catch (const std::exception& e) {
            g_range_obj = -1;
            for (const char* f : {"mdl_stage1.bin", "tex_stage1.bin"}) fs::remove(kOverlay / f, ec);
            std::fprintf(stderr, "[training] the firing range's room isn't converted (%s): no Shooting Match / Quick Hit\n", e.what());
        }
        std::ofstream s(stamp);
        s << kLabelVersion << '\n';
        if (!o || !s) {
            std::fprintf(stderr, "[training] can't write %s\n", file.string().c_str());
            return;
        }
        dir = kOverlay;
    });
    return dir;
}
bool playing() { return g_playing; }
bool active() { return on() && g_phase != Phase::kIdle; }

bool guest_hook(Cpu& c, uint32_t entry) {
    if (!on()) return false;
    switch (entry) {
        case 0x000d07e0: return select_ctrl(c);
        case 0x00099ad0: return route_info(c);
        case 0x000999d0: return route_from_index(c);
        case 0x0006c680: return attack_interval(c);
        case 0x0009c280: return route_events(c);
        case 0x000b84f0: return result_bonus(c);
        case 0x00095a30: return range_oso_area(c);
        case 0x00028c00: case 0x00028dc0: return range_camera(c, entry);
        case 0x00029730: return range_fov(c);
    }
    return false;
}

// While the game is held behind Retry / End (the window loop's pass, game_overlay::tick): that screen goes on.
// Our menus hold the game still (nothing of the attract plays behind them, not even its sound) -- not while the
// game is still being sent out of a finished run (it must run for that) or started.
std::atomic<bool> g_voices_silenced{false};
bool voices_silenced() { return g_voices_silenced.load(std::memory_order_relaxed); }
bool want_hold() {
    return (g_screen == Screen::kMenu || g_screen == Screen::kLevel || g_screen == Screen::kRetry) &&
           (g_phase == Phase::kIdle || g_phase == Phase::kFailed);
}
// The music: the menu's on the Training menu, the Combat Exercise's on its level select and loading picture; the
// game's own silenced meanwhile.
void update_music() {
    std::shared_ptr<const audio::apu::HostTrack> t;
    // (once the mission runs, its music and the commander's first line come in while our loading picture fades)
    const bool loading = g_screen == Screen::kLoading && g_phase != Phase::kRun;
    {
        std::lock_guard lk(g_music_m);
        t = g_screen == Screen::kMenu ? g_track_menu : g_screen == Screen::kLevel || loading ? g_track_combat : nullptr;
        // (the Shooting Match: bgm110 under its loading picture, bgm016 from the range on; the mission's never)
        if (range_game() && g_playing)
            t = g_screen == Screen::kLoading && g_phase != Phase::kRun ? g_track_match_load : g_screen == Screen::kMatch || g_screen == Screen::kLoading ? g_track_match : nullptr;
    }
    audio::apu::host_music_play(t);
    audio::apu::set_game_music_muted(g_screen == Screen::kMenu || g_screen == Screen::kLevel || loading || (range_game() && g_playing));
}
void held_tick() {
    read_input();
    update_music();
    switch (g_screen) {
        case Screen::kMenu: run_menu(); break;
        case Screen::kLevel: run_level(); break;
        case Screen::kRetry: run_retry(); break;
        default: break;
    }
    game_overlay::request_hold(want_hold());
    publish();
}

void per_vblank(unsigned long vblank) {
    if (!on()) return;
    g_vb = vblank;
    range_light();
    if (g_range) gpu::pgraph::glb::hide_hud(1 + range_cur());  // (only the turn's player's weapon panel)
    static bool first = true;
    if (first) {
        first = false;
        load_log();
        std::thread([] {
            try {
                load_music(), load_sounds();
                preload_match();
                preload_quick();
            } catch (const std::exception& e) {
                std::fprintf(stderr, "[training] menu music / sounds: %s\n", e.what());
            }
        }).detach();
        game_overlay::set_tick(&held_tick);
        // (the changed label's texture keeps its place in the widescreen HUD rules, which know it by content)
        if (const fs::path d = overlay_dir(); !d.empty()) {
            const auto now = label_texture(read_all(d / "spr_anime_game.xts")), orig = label_texture(read_all(media_dir() / "spr_anime_game.xts"));
            if (!now.empty() && now.size() == orig.size()) gpu::pgraph::glb::alias_texture(now.data(), orig.data(), now.size());
        }
        // GSQUAD_TRAINING_LEVEL=1..16 (testing): the level select starts there.
        if (const char* l = std::getenv("GSQUAD_TRAINING_LEVEL")) g_level = std::clamp(std::atoi(l) - 1, 0, 15);
        // GSQUAD_TRAINING_OPEN=menu|level|retry|start|shoot (testing): that screen at once.
        if (const char* t = std::getenv("GSQUAD_TRAINING_OPEN"))
        {
            // (start: the exercise at once -- test scripts run by vblanks, which stand still while a menu holds the game)
            if (!std::strcmp(t, "shoot") || !std::strcmp(t, "quick")) {
                // (GSQUAD_TRAINING_PLAYER=2: P2 has joined too)
                if (const char* w = std::getenv("GSQUAD_TRAINING_PLAYER"); w && *w == '2') g_joined[1] = true;
                if (*t == 'q') start_quick();
                else start_match();
            }
            else if (!std::strcmp(t, "start")) {
                // (GSQUAD_TRAINING_PLAYER=2: P2 plays it)
                if (const char* w = std::getenv("GSQUAD_TRAINING_PLAYER"); w && *w == '2') g_player = 1;
                start_exercise();
            }
            else open(!std::strcmp(t, "level") ? Screen::kLevel : !std::strcmp(t, "retry") ? Screen::kRetry : Screen::kMenu);
        }
    }
    read_input();
    // The Training menu is the home screen: up whenever nothing else is (no arcade attract in Training mode).
    if (g_screen == Screen::kNone && !g_playing && g_phase == Phase::kIdle && load()) open(Screen::kMenu);
    if (g_screen != Screen::kNone && !load()) g_screen = Screen::kNone;
    switch (g_screen) {
        case Screen::kMenu: run_menu(); break;
        case Screen::kLevel: run_level(); break;
        case Screen::kRetry: run_retry(); break;
        default: break;
    }
    run_exercise();
    if (g_game == Game::kShooting && g_playing && g_phase != Phase::kExit) match_guns();  // (after run_match: see there)
    if (g_game == Game::kQuick && g_playing && g_phase != Phase::kExit) quick_guns();
    io::set_held(!g_playing || (g_screen != Screen::kNone && g_screen != Screen::kMatch) || match_holds() || quick_holds());
    if (range_game()) {
        // The match / Quick Hit: everyone who plays joins the game; then only the turn's player shoots.
        io::set_players_off(g_screen == Screen::kMatch ? 3u & ~(1u << range_cur()) : 3u & ~starters());
        gpu::pgraph::glb::hide_status(3u);
    } else {
        // The Combat Exercise is one player's (P1 or P2, who chose it): the other one never joins the game, and their
        // "PRESS START BUTTON" isn't shown.
        io::set_players_off(1u << (1 - g_player));
        gpu::pgraph::glb::hide_status(1u << (1 - g_player));
    }
    game_overlay::request_hold(want_hold());
    update_music();
    // A screen of ours over the game while it runs on behind (into the exercise: the arcade's mission select and its
    // "Mission 1"; out of it): its sound effects and voices silenced, the music plays on -- the Wii has no such voice.
    // (The announcer's lines -- "Mission 1" -- are streamed .adx files, which the APU can't tell from the music:
    // kernel/io.cpp reads them as silence meanwhile, voices_silenced().)
    static bool muted = false;
    // (The arcade's mission-start sound bite starts with state 14, under our loading picture: silent to its end.
    // The voices come back with state 14 though: the commander's first line starts while our picture fades out.)
    // (not under the Combat Exercise's end black: the stage clear's slam plays there, as on the Wii)
    // (the match: the game's own sounds -- the shots -- go on under its screen; its voices never: the range has none)
    const bool m = g_screen != Screen::kNone && g_screen != Screen::kBlack && g_screen != Screen::kMatch && !want_hold();
    g_voices_silenced = (m && g_phase != Phase::kRun) || (range_game() && g_playing);
    if (m != muted) {
        muted = m;
        audio::apu::set_game_muted(m);
        std::fprintf(stderr, "[training] %.2f s: game sound %s\n", log::uptime(), m ? "effects silenced (our screen over the running game)" : "effects back");
    }
    publish();
}

}  // namespace gsq::training
