// Ninja mode (ninja.h): the Wii version's Ninja enemies, props and voice lines, converted from the player's own files.
//
// Wii side (big-endian): media sets (.gos "gos1": count u16 @8, offsets u32 @0xC; an entry = 0x40 name header + an
// NN model file) and texture sets (.gts "gts1", same layout; an entry = name + GVRT texture, GameCube CMPR). An NN
// model = chunks NGIF/NGTL/NGOB/NOF0/NFN0/NEND, pointers relative to file+0x20: object header -> materials, vertex
// lists (positions f32x3 in the bind pose, normals s8x3/64, uvs s16x2/256, skin weights), GX display lists, nodes
// (19 skinning matrices, the same skeleton as the arcade enemies) and mesh sets.
// Arcade side (little-endian): an enemy set (mdl_chr_*.bin) = one object per body part (objdb index order), each
// drawn with up to 4 bone matrices that the game's part tables (in the program, per enemy model) name, the part's
// own bone first; a vertex has n-1 blend weights (the last bone gets the rest), a packed normal and a uv. Textures
// (tex_chr_*.bin) = an XPR0 resource pack with id and name tables; materials refer to them by index.
// The conversion gives every Wii triangle to the part whose own bone carries most of its weight, re-expresses its
// weights over that part's bones (a bone the part doesn't use folds into its nearest listed ancestor), and turns the
// CMPR textures into DXT1 (the same blocks, reordered).
#include "ninja.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <deque>
#include <memory>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include <cstdio>

namespace gsq {
extern uint8_t* g_mem;
}
namespace gsq::ninja {
namespace fs = std::filesystem;
namespace {
using Bytes = std::vector<uint8_t>;
// Bump when the output changes: converted files from an older version are made again.
constexpr int kVersion = 67;
// The Wii mode being converted: "ninja" or "paradise" (its folders mdl/<mode>, tex/<mode>, snd/<mode>; the same
// sets, slots and file layout), and its voice lines' folder tag in the sound bank (VO_GENQ_nin / VO_GENQ_par).
std::string g_mode = "ninja";
std::string voice_tag() { return g_mode == "paradise" ? "_par/" : "_nin/"; }

struct Bad : std::runtime_error {
    using std::runtime_error::runtime_error;
};

Bytes read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw Bad("can't read " + p.filename().string());
    return Bytes(std::istreambuf_iterator<char>(f), {});
}

// Range-checked readers (the files are the player's: a damaged one must fail cleanly).
struct View {
    const uint8_t* p = nullptr;
    size_t n = 0;
    void need(size_t o, size_t len) const {
        if (o > n || len > n - o) throw Bad("damaged file (offset " + std::to_string(o) + " len " + std::to_string(len) + " of " + std::to_string(n) + ")");
    }
    uint8_t u8(size_t o) const { need(o, 1); return p[o]; }
    uint16_t be16(size_t o) const { need(o, 2); return uint16_t(p[o] << 8 | p[o + 1]); }
    uint32_t be32(size_t o) const { need(o, 4); return uint32_t(p[o]) << 24 | uint32_t(p[o + 1]) << 16 | uint32_t(p[o + 2]) << 8 | p[o + 3]; }
    float bef(size_t o) const { const uint32_t v = be32(o); float f; std::memcpy(&f, &v, 4); return f; }
    uint32_t le32(size_t o) const { need(o, 4); uint32_t v; std::memcpy(&v, p + o, 4); return v; }
    View sub(size_t o, size_t len) const { need(o, len); return View{p + o, len}; }
};

void put32(Bytes& b, uint32_t v) { b.insert(b.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4); }
void putf(Bytes& b, float f) { uint32_t v; std::memcpy(&v, &f, 4); put32(b, v); }
void put16(Bytes& b, uint16_t v) { b.push_back(uint8_t(v)); b.push_back(uint8_t(v >> 8)); }
void set32(Bytes& b, size_t o, uint32_t v) { std::memcpy(b.data() + o, &v, 4); }
void align(Bytes& b, size_t a, uint8_t fill = 0) { while (b.size() % a) b.push_back(fill); }

// ---- the arcade program's part tables ------------------------------------------------------------
struct Xbe {
    Bytes data;
    View v;
    struct Sec { uint32_t va, vs, raw, rs; };
    std::vector<Sec> secs;
    explicit Xbe(const fs::path& p) : data(read_file(p)) {
        v = View{data.data(), data.size()};
        const uint32_t base = v.le32(0x104);
        const uint32_t n = v.le32(0x11c), hdr = v.le32(0x120) - base;
        for (uint32_t i = 0; i < n && i < 64; ++i)
            secs.push_back({v.le32(hdr + 56 * i + 4), v.le32(hdr + 56 * i + 8), v.le32(hdr + 56 * i + 12), v.le32(hdr + 56 * i + 16)});
    }
    int32_t at(uint32_t va) const {
        for (const auto& s : secs)
            if (va >= s.va && va - s.va + 4 <= s.rs) return int32_t(v.le32(s.raw + va - s.va));
        throw Bad("unexpected program file");
    }
};
struct Part { uint32_t obj; std::vector<int> bones; uint32_t entry = 0; };  // (entry: its list entry in the program)
// Enemy model k's parts: the always-drawn list, then the hand list (shared by several models).
struct Model { std::vector<Part> parts, hands; };

std::vector<Part> part_list(const Xbe& x, uint32_t va, uint32_t stride, uint32_t skip) {
    std::vector<Part> r;
    for (int i = 0; i < 64; ++i, va += stride) {
        const int32_t obj = x.at(va + skip + 8), cnt = x.at(va + skip + 12);
        if (obj == -2 || cnt < 0 || cnt > 4) break;
        Part p{uint32_t(obj), {}, va + skip};
        for (int k = 0; k < cnt; ++k) p.bones.push_back(x.at(va + skip + 16 + 4 * k));
        r.push_back(std::move(p));
    }
    return r;
}
// An enemy model's descriptor (0x24 bytes, in the program's table 0x2cc64c..): +4 its part list, +8 its hand list.
Model model_at(const Xbe& x, uint32_t d, uint32_t setid) {
    Model m;
    m.parts = part_list(x, uint32_t(x.at(d + 4)), 0x20, 0);
    if (const uint32_t h = uint32_t(x.at(d + 8))) m.hands = part_list(x, h, 0x24, 4);
    if (m.parts.empty() || (m.parts[0].obj >> 16) != setid) throw Bad("unexpected program file");
    return m;
}
// The enemy sets converted: each model = a Wii set entry and the arcade descriptor it replaces.
struct SetSpec {
    const char* name;  // objset_chr_<name>.gos / texset_chr_<name>.gts / mdl_chr_<name>.bin / tex_chr_<name>.bin
    uint32_t setid;
    std::vector<std::pair<int, uint32_t>> models;  // (Wii entry, arcade descriptor)
    // (a variant: the Wii mode's own files objset_chr_<gos>.gos / texset_chr_<gts>.gts, written as mdl_chr_<out>.bin /
    //  tex_chr_<out>.bin and served in place of <name>'s when the mode uses them: media_name)
    const char* gos = nullptr;
    const char* gts = nullptr;
    const char* out = nullptr;
};
const std::vector<SetSpec>& set_specs() {
    static const std::vector<SetSpec> v = [] {
        std::vector<SetSpec> r;
        SetSpec g{"guerrilla", 32, {}};
        for (int k = 0; k < 12; ++k) g.models.push_back({k, 0x2cd024u + 0x24u * uint32_t(k)});  // GRL_01..08, GRL_LOW_01/04/05/07
        r.push_back(g);
        r.push_back({"heisi", 26, {{0, 0x2ccf70}, {1, 0x2ccf94}}});                 // KEI_HEISI_B/C -> asigaru
        // (as the Wii's enemy type table 0x803fbffc +0x24 pairs them: SWAT_C_R = entry 2, the kunoichi -- her cries
        //  follow the type, hooks.cpp ninja_cry; K_SWAT_C / K_SWAT_C_R = entries 0 / 1, jyounin)
        r.push_back({"swat", 27, {{2, 0x2ccfb8}, {0, 0x2ccfdc}, {1, 0x2cd000}}});
        // (Ninja's mission 2: the same set with the lord, tono, as entry 2 -- the Wii's set loaders 0x800455a0 /
        //  0x800459c8 take these files for stage 1)
        r.push_back({"swat", 27, {{2, 0x2ccfb8}, {0, 0x2ccfdc}, {1, 0x2cd000}}, "ninja_swat_tono", "swat_tono", "swat_tono"});
        r.push_back({"kurofuku", 30, {{0, 0x2cd1d4}, {1, 0x2cd1f8}}});             // KUROFUKU_A/B -> asigaru
        r.push_back({"zimon", 33, {{3, 0x2ccf28}, {4, 0x2ccf4c},                   // HEISI_B/C -> kunoichi
                                   {0, 0x2cd438},                                  // ZIMON -> boss_tono_jmn
                                   {1, 0x2cd45c}, {2, 0x2cd480},                   // PILOT_A/B
                                   {5, 0x2cd4a4}, {6, 0x2cd4c8}}});                // PRESIDENT_SP_B/D (guards)
        r.push_back({"stage3", 50, {{1, 0x2cd510},                                 // CHU_BOSS -> jyounin
                                    {0, 0x2cd534},                                 // DINGO -> boss_busho_dng
                                    {2, 0x2cd4ec},                                 // MACCOY
                                    {7, 0x2cd558}, {8, 0x2cd57c}, {9, 0x2cd5a0}, {10, 0x2cd5c4}}});  // HOSTAGE_WORKER_A..D
        r.push_back({"havoc", 31, {{0, 0x2cd414}}});                               // HAVOC -> boss_busho_hvk
        r.push_back({"president", 34, {{0, 0x2cd384}}});                           // PRESIDENT
        r.push_back({"hostage", 29, {{0, 0x2cd21c}, {1, 0x2cd240}, {2, 0x2cd264}, {3, 0x2cd288},  // CASUAL_BM/BW/WM_A/WM_B
                                     {6, 0x2cd2ac}, {7, 0x2cd2d0}, {8, 0x2cd2f4}, {9, 0x2cd318},  // SUITS_WM_A/WM_B(c)/WW_A/WW_B
                                     {4, 0x2cd33c}, {5, 0x2cd360},                              // SUITS_BM/BW
                                     {10, 0x2cd3a8}, {11, 0x2cd3cc}, {12, 0x2cd3f0}}});         // LEADER_ENGLAND/FRANCE/ROSSIYA
        return r;
    }();
    return v;
}

// Arcade skeleton bone -> the Wii models' matrix.
int a2w(int a) {
    static const std::map<int, int> m = {{0, 10}, {1, 9}, {2, 7}, {3, 8}, {6, 11}, {7, 15}, {8, 12}, {9, 16}, {10, 13}, {11, 17},
                                         {12, 14}, {13, 18}, {14, 0}, {15, 1}, {16, 4}, {17, 2}, {18, 5}, {19, 3}, {20, 6}};
    const auto it = m.find(a);
    if (it == m.end()) throw Bad("unexpected program file");
    return it->second;
}
int w2a(int w) {
    for (int a = 0; a <= 20; ++a)
        if (a != 4 && a != 5 && a2w(a) == w) return a;
    throw Bad("unexpected Wii model");
}

// ---- Wii NN models ---------------------------------------------------------------------------------
struct Vtx {
    float pos[3], nrm[3], uv[2], uv1[2] = {0, 0};  // (uv1: the second set, a decal stage's)
    uint32_t col = 0xFFFFFFFFu;  // (RGBA8, white when the list has none)
    std::vector<std::pair<int, float>> w;  // (matrix, weight)
};
struct Tri { int pass, mat; Vtx v[3]; bool uv = true; int mesh = 0; bool uv1 = false; uint32_t sub = 0; };  // (sub: its subobject's type: 0x101 opaque, 0x104 alpha-tested, 0x102 / 0x201 blended)  // (mesh: its vertex list)
// decal: the second stage's texture (a name index) when that stage is laid over with the second uv set by its alpha
// (stage flags 0x0247 in a two-stage material, type bit 0x40000): Paradise's egg helicopter's paint (palm, flowers).
struct Mat { int diffuse = -1, spec = -1; uint32_t flags = 0; float spec_col[3] = {1, 1, 1}; int decal = -1; };  // indices into the model's texture names; flags: word 0 (0x20000: drawn added on, sparks); spec_col: words 8-10, the specular colour
struct NN {
    View b;
    uint32_t obj = 0;
    uint32_t nMat, pMat, nVtx, pVtx, nPrim, pPrim, nNode, pNode, nSub, pSub;
    size_t P(uint32_t x) const { return size_t(x) + 0x20; }
    explicit NN(View v) : b(v) {
        size_t p = 0, ob = 0;
        for (int i = 0; i < 64; ++i) {
            const uint32_t len = b.le32(p + 4);
            if (!std::memcmp(b.p + p, "NGOB", 4)) ob = p;
            if (!std::memcmp(b.p + p, "NEND", 4)) break;
            p += 8 + size_t(len);
        }
        if (!ob) throw Bad("damaged Wii model");
        obj = uint32_t(P(b.be32(ob + 8)));
        nMat = b.be32(obj + 16); pMat = b.be32(obj + 20);
        nVtx = b.be32(obj + 24); pVtx = b.be32(obj + 28);
        nPrim = b.be32(obj + 32); pPrim = b.be32(obj + 36);
        nNode = b.be32(obj + 40); pNode = b.be32(obj + 48);
        nSub = b.be32(obj + 56); pSub = b.be32(obj + 60);
        if (nMat > 1024 || nVtx > 2048 || nPrim > 4096 || nNode > 1024 || nSub > 16) throw Bad("damaged Wii model");
    }
    std::vector<std::string> tex_names() const {
        const size_t hdr = P(b.be32(0x28));
        const uint32_t n = b.be32(hdr), p = b.be32(hdr + 4);
        std::vector<std::string> r;
        for (uint32_t i = 0; i < n && i < 256; ++i) {
            size_t s = P(b.be32(P(p) + 20 * i + 4));
            std::string name;
            while (b.u8(s)) name += char(b.u8(s++));
            r.push_back(name);
        }
        return r;
    }
    std::vector<Mat> materials() const {
        std::vector<Mat> r;
        for (uint32_t i = 0; i < nMat; ++i) {
            const size_t m = P(b.be32(P(pMat) + 8 * i + 4));
            r.push_back({int(b.be32(m + 4 * 24)), int(b.be32(m + 4 * 29)), b.be32(m), {b.bef(m + 4 * 8), b.bef(m + 4 * 9), b.bef(m + 4 * 10)}});
            if ((b.be32(P(pMat) + 8 * i) & 0x40000) && (b.be32(m + 4 * 28) & 0xffff) == 0x0247) r.back().decal = int(b.be32(m + 4 * 29));
            if (std::getenv("GSQUAD_TRACE_NINJA_MAT")) {
                std::fprintf(stderr, "[ninja] mat %u type %08x:", i, b.be32(P(pMat) + 8 * i));
                for (int k = 0; k < 32; ++k) std::fprintf(stderr, " %08x", b.be32(m + 4 * size_t(k)));
                std::fprintf(stderr, "\n");
            }
        }
        return r;
    }
    // Matrix -> its joint's bind-pose position (the inverse bind matrix's translation turned round), when the
    // bind pose has no rotation (true of every model seen); empty otherwise.
    std::map<int, std::array<float, 3>> joints() const {
        std::map<int, std::array<float, 3>> r;
        for (uint32_t i = 0; i < nNode; ++i) {
            const size_t o = P(pNode) + 0x80 * i;
            const int mtx = int16_t(b.be16(o + 4));
            if (mtx < 0) continue;
            float m[16];
            for (int k = 0; k < 16; ++k) m[k] = b.bef(o + 48 + 4 * size_t(k));
            for (int rr = 0; rr < 3; ++rr)
                for (int cc = 0; cc < 3; ++cc)
                    if (std::fabs(m[rr * 4 + cc] - (rr == cc ? 1.0f : 0.0f)) > 1e-3f) return {};
            r[mtx] = {-m[3], -m[7], -m[11]};
        }
        return r;
    }
    // The nodes: matrix (-1 none), parent node, type, inverse bind matrix (row-major, translation in 3/7/11).
    struct Node { int mtx, parent; uint32_t type; std::array<float, 16> inv; };
    std::vector<Node> node_list() const {
        std::vector<Node> r;
        for (uint32_t i = 0; i < nNode; ++i) {
            const size_t o = P(pNode) + 0x80 * i;
            Node nd{int16_t(b.be16(o + 4)), int16_t(b.be16(o + 6)), b.be32(o), {}};
            for (int k = 0; k < 16; ++k) nd.inv[size_t(k)] = b.bef(o + 48 + 4 * size_t(k));
            r.push_back(nd);
        }
        return r;
    }
    // Matrix -> parent matrix (nodes without a matrix skipped), -1 at the root.
    std::map<int, int> parents() const {
        std::vector<int> mtx(nNode), par(nNode);
        for (uint32_t i = 0; i < nNode; ++i) {
            const size_t o = P(pNode) + 0x80 * i;
            mtx[i] = int16_t(b.be16(o + 4));
            par[i] = int16_t(b.be16(o + 6));
        }
        std::map<int, int> r;
        for (uint32_t i = 0; i < nNode; ++i) {
            if (mtx[i] < 0) continue;
            int p = par[i];
            for (int guard = 0; p >= 0 && size_t(p) < nNode && mtx[p] < 0 && guard < 256; ++guard) p = par[p];
            r[mtx[i]] = (p >= 0 && size_t(p) < nNode) ? mtx[p] : -1;
        }
        return r;
    }
    struct List {
        std::vector<std::array<float, 3>> pos, nrm;
        std::vector<std::array<float, 2>> uv, uv1;
        std::vector<uint32_t> col;  // (baked vertex colours, RGBA8 as read: the training range room)
        std::vector<std::vector<std::pair<int, float>>> w;  // per position (empty: rigid list)
    };
    std::vector<List> lists() const {
        std::vector<List> r(nVtx);
        for (uint32_t i = 0; i < nVtx; ++i) {
            const size_t d = P(b.be32(P(pVtx) + 8 * i + 4));
            uint16_t kind[7], cnt[7];
            uint32_t ptr[7];
            for (int k = 0; k < 7; ++k) {
                kind[k] = b.be16(d + 8 * k);
                cnt[k] = b.be16(d + 8 * k + 2);
                ptr[k] = b.be32(d + 8 * k + 4);
            }
            List& l = r[i];
            if (std::getenv("GSQUAD_TRACE_NINJA_VL")) {
                std::fprintf(stderr, "[ninja] vlist %u:", i);
                for (int k = 0; k < 7; ++k) std::fprintf(stderr, " %u/%u", kind[k], cnt[k]);
                if (kind[5] == 1) {
                    std::fprintf(stderr, " w:");
                    for (int j = 0; j < cnt[5] && j < 24; ++j) std::fprintf(stderr, " %08x", b.be32(P(ptr[5]) + 4 * size_t(j)));
                }
                if (cnt[6]) {
                    std::fprintf(stderr, " s6:");
                    for (int j = 0; j < cnt[6] && j < 12; ++j) std::fprintf(stderr, " %08x", b.be32(P(ptr[6]) + 4 * size_t(j)));
                }
                std::fprintf(stderr, "\n");
            }
            // (positions: kind 1 = f32; else s16 with 2 * kind - 4 fraction bits: the stage props)
            if (kind[0] == 1)
                for (int j = 0; j < cnt[0]; ++j) l.pos.push_back({b.bef(P(ptr[0]) + 12 * j), b.bef(P(ptr[0]) + 12 * j + 4), b.bef(P(ptr[0]) + 12 * j + 8)});
            else if (kind[0] >= 3 && kind[0] <= 11) {
                const float sc = 1.0f / float(1 << (2 * kind[0] - 4));
                for (int j = 0; j < cnt[0]; ++j)
                    l.pos.push_back({int16_t(b.be16(P(ptr[0]) + 6 * j)) * sc, int16_t(b.be16(P(ptr[0]) + 6 * j + 2)) * sc, int16_t(b.be16(P(ptr[0]) + 6 * j + 4)) * sc});
            } else if (cnt[0]) throw Bad("unsupported Wii model");
            for (int j = 0; j < cnt[1]; ++j)
                l.nrm.push_back({int8_t(b.u8(P(ptr[1]) + 3 * j)) / 64.0f, int8_t(b.u8(P(ptr[1]) + 3 * j + 1)) / 64.0f, int8_t(b.u8(P(ptr[1]) + 3 * j + 2)) / 64.0f});
            if (kind[2] == 1)
                for (int j = 0; j < cnt[2]; ++j) l.col.push_back(b.be32(P(ptr[2]) + 4 * size_t(j)));
            for (int j = 0; j < cnt[3]; ++j)
                l.uv.push_back({int16_t(b.be16(P(ptr[3]) + 4 * j)) / 256.0f, int16_t(b.be16(P(ptr[3]) + 4 * j + 2)) / 256.0f});
            if (kind[4] == 2)
                for (int j = 0; j < cnt[4]; ++j)
                    l.uv1.push_back({int16_t(b.be16(P(ptr[4]) + 4 * j)) / 256.0f, int16_t(b.be16(P(ptr[4]) + 4 * j + 2)) / 256.0f});
            if (std::getenv("GSQUAD_TRACE_NINJA")) {
                int mn = 1 << 30, mx = -(1 << 30);
                for (int j = 0; j < cnt[3]; ++j)
                    for (int h = 0; h < 2; ++h) { const int v = int16_t(b.be16(P(ptr[3]) + 4 * j + 2 * h)); mn = std::min(mn, v); mx = std::max(mx, v); }
                std::fprintf(stderr, "[ninja] list %u kinds %u %u %u %u %u %u %u counts %u %u %u %u %u %u %u uv raw %d..%d\n", i, kind[0], kind[1], kind[2], kind[3], kind[4], kind[5], kind[6],
                             cnt[0], cnt[1], cnt[2], cnt[3], cnt[4], cnt[5], cnt[6], mn, mx);
            }
            if (kind[5] == 8) {
                for (int j = 0; j < cnt[6]; ++j) {
                    const uint16_t c = b.be16(P(ptr[6]) + 4 * j), f = b.be16(P(ptr[6]) + 4 * j + 2);
                    std::vector<std::pair<int, float>> ws;
                    for (int k = 0; k < c && k < 8; ++k) {
                        if (f + k >= cnt[5]) throw Bad("damaged Wii model");
                        ws.emplace_back(b.be16(P(ptr[5]) + 4 * (f + k)), b.be16(P(ptr[5]) + 4 * (f + k) + 2) / 16384.0f);
                    }
                    if (std::getenv("GSQUAD_TRACE_NINJA_WSUM")) {
                        float t = 0;
                        for (auto& e : ws) t += e.second;
                        std::fprintf(stderr, "[ninja] wsum %zu %.3f\n", ws.size(), t);
                    }
                    l.w.push_back(std::move(ws));
                }
            } else if (kind[5] == 1) {  // per vertex: u8 bone a, u8 bone b, u16 a's weight (b gets the rest)
                for (int j = 0; j < cnt[5]; ++j) {
                    const size_t o = P(ptr[5]) + 4 * size_t(j);
                    const int ma = b.u8(o), mb = b.u8(o + 1);
                    const float wa = std::min(1.0f, b.be16(o + 2) / 16384.0f);
                    std::vector<std::pair<int, float>> ws{{ma, wa}};
                    if (wa < 1.0f) {
                        if (mb == ma) ws[0].second = 1.0f;
                        else ws.emplace_back(mb, 1.0f - wa);
                    }
                    l.w.push_back(std::move(ws));
                }
            }
        }
        return r;
    }
    // A GX display list -> triangles of (pos, nrm, uv) indices.
    std::vector<std::array<std::array<int, 5>, 3>> prim(uint32_t pi) const {  // (pos, nrm, uv, uv1, colour)
        const size_t pd = P(b.be32(P(pPrim) + 8 * pi + 4));
        size_t q = P(b.be32(pd + 4));
        const size_t end = q + b.be32(pd + 8);
        b.need(q, end - q);
        uint32_t lo = 0, hi = 0;
        std::vector<std::array<std::array<int, 5>, 3>> tris;
        auto rd = [&](uint32_t mode) -> int {
            if (mode == 2) return b.u8(q++);
            if (mode == 3) { const int v = b.be16(q); q += 2; return v; }
            if (mode == 1) throw Bad("unsupported Wii model");
            return -1;
        };
        while (q < end) {
            const uint8_t cmd = b.u8(q++);
            if (cmd == 0) continue;
            if (cmd == 0x08) {
                const uint8_t reg = b.u8(q);
                const uint32_t val = b.be32(q + 1);
                q += 5;
                if (reg == 0x50) lo = val;
                if (reg == 0x60) hi = val;
                continue;
            }
            if (cmd == 0x10) { q += 4 + 4 * size_t((b.be32(q) >> 16) + 1); continue; }
            if (cmd == 0x20 || cmd == 0x28 || cmd == 0x30 || cmd == 0x38) { q += 4; continue; }
            if (!(cmd & 0x80)) throw Bad("unsupported Wii model");
            const uint8_t op = cmd & 0xf8;
            const int n = b.be16(q);
            q += 2;
            std::vector<std::array<int, 5>> vs;
            for (int i = 0; i < n; ++i) {
                if (lo & 1) q++;
                for (int k = 0; k < 8; ++k) if (lo & (2u << k)) q++;
                std::array<int, 5> a;
                a[0] = rd((lo >> 9) & 3);
                a[1] = rd((lo >> 11) & 3);
                a[4] = -1;
                for (int sh : {13, 15})
                    if ((lo >> sh) & 3) {
                        const int v = rd((lo >> sh) & 3);
                        if (sh == 13) a[4] = v;
                    }
                a[2] = rd(hi & 3);
                a[3] = -1;
                for (int k = 1; k < 8; ++k)
                    if ((hi >> (2 * k)) & 3) {
                        const int v = rd((hi >> (2 * k)) & 3);
                        if (k == 1) a[3] = v;
                    }
                vs.push_back(a);
            }
            if (op == 0x90) for (int i = 0; i + 2 < n; i += 3) tris.push_back({vs[i], vs[i + 1], vs[i + 2]});
            else if (op == 0x98) for (int i = 0; i + 2 < n; ++i) tris.push_back(i % 2 == 0 ? std::array{vs[i], vs[i + 1], vs[i + 2]} : std::array{vs[i + 1], vs[i], vs[i + 2]});
            else if (op == 0xa0) for (int i = 1; i + 1 < n; ++i) tris.push_back({vs[0], vs[i], vs[i + 1]});
            else if (op == 0x80) for (int i = 0; i + 3 < n; i += 4) { tris.push_back({vs[i], vs[i + 1], vs[i + 2]}); tris.push_back({vs[i], vs[i + 2], vs[i + 3]}); }
            else throw Bad("unsupported Wii model");
        }
        return tris;
    }
    std::vector<Tri> triangles() const {
        const auto ls = lists();
        std::vector<Tri> out;
        for (uint32_t k = 0; k < nSub; ++k) {
            const size_t so = P(pSub) + 20 * k;
            const uint32_t type = b.be32(so), n = b.be32(so + 4), pm = b.be32(so + 8);
            for (uint32_t j = 0; j < n && j < 1024; ++j) {
                const size_t m = P(pm) + 36 * j;
                const int mtx = int32_t(b.be32(m + 20)), mat = int32_t(b.be32(m + 24));
                const uint32_t vl = b.be32(m + 28), pr = b.be32(m + 32);
                if (vl >= ls.size() || pr >= nPrim) throw Bad("damaged Wii model");
                const List& l = ls[vl];
                for (const auto& t : prim(pr)) {
                    Tri tri{type == 0x201 ? 1 : 0, mat, {}, !l.uv.empty(), int(vl), !l.uv1.empty(), type};
                    for (int c = 0; c < 3; ++c) {
                        const auto [pi, ni, ti, t1, ci] = t[c];
                        if (pi < 0 || size_t(pi) >= l.pos.size()) throw Bad("damaged Wii model");
                        Vtx& v = tri.v[c];
                        std::copy(l.pos[pi].begin(), l.pos[pi].end(), v.pos);
                        if (ni >= 0 && size_t(ni) < l.nrm.size()) std::copy(l.nrm[ni].begin(), l.nrm[ni].end(), v.nrm);
                        else v.nrm[0] = 0, v.nrm[1] = 1, v.nrm[2] = 0;
                        if (ti >= 0 && size_t(ti) < l.uv.size()) std::copy(l.uv[ti].begin(), l.uv[ti].end(), v.uv);
                        else v.uv[0] = v.uv[1] = 0;
                        if (ci >= 0 && size_t(ci) < l.col.size()) v.col = l.col[size_t(ci)];
                        if (t1 >= 0 && size_t(t1) < l.uv1.size()) std::copy(l.uv1[t1].begin(), l.uv1[t1].end(), v.uv1);
                        else tri.uv1 = false;
                        if (!l.w.empty() && mtx < 0) {
                            if (size_t(pi) >= l.w.size()) throw Bad("damaged Wii model");
                            for (const auto& [mm, x] : l.w[pi]) {
                                auto it = std::find_if(v.w.begin(), v.w.end(), [&](auto& e) { return e.first == mm; });
                                if (it == v.w.end()) v.w.emplace_back(mm, x); else it->second += x;
                            }
                        } else {
                            v.w = {{mtx, 1.0f}};
                        }
                    }
                    out.push_back(std::move(tri));
                }
            }
        }
        return out;
    }
};

// Entry j of a gos/gts set: (name, contents).
std::vector<std::pair<std::string, View>> set_entries(const Bytes& d) {
    const View v{d.data(), d.size()};
    const uint16_t n = v.be16(8);
    std::vector<uint32_t> offs;
    for (uint16_t i = 0; i < n; ++i) offs.push_back(v.be32(0xC + 4 * i));
    std::vector<std::pair<std::string, View>> r;
    for (uint16_t i = 0; i < n; ++i) {
        const uint32_t o = offs[i];
        const uint32_t e = i + 1 < n ? offs[i + 1] : uint32_t(d.size());
        if (e <= o || e > d.size()) throw Bad("damaged Wii file");
        std::string name;
        for (size_t k = 0; k < 0x20 && v.u8(o + k); ++k) name += char(v.u8(o + k));
        r.emplace_back(name, v.sub(o, e - o));
    }
    return r;
}

// The Wii draws its models without back-face culling. The arcade's materials have a double-sided kind (bit 0x4:
// 0x5406 hair cards, paper chips); GSQUAD_NINJA_BACKCOPY=1 (testing) writes each triangle twice instead, as before.
bool back_copies() {
    static const bool b = std::getenv("GSQUAD_NINJA_BACKCOPY") && !std::strcmp(std::getenv("GSQUAD_NINJA_BACKCOPY"), "1");
    return b;
}

// ---- arcade object writer --------------------------------------------------------------------------
struct Templates { std::array<uint32_t, 22> opaque{}, transl{}, added{}; Bytes light; };  // (added: pass 2, drawn added on)

uint32_t pack_normal(const float* n) {
    const float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    const float s = l > 0 ? 1.0f / l : 1.0f;
    const uint32_t x = uint32_t(int(std::lround(n[0] * s * 1023))) & 0x7ff;
    const uint32_t y = uint32_t(int(std::lround(n[1] * s * 1023))) & 0x7ff;
    const uint32_t z = uint32_t(int(std::lround(n[2] * s * 511))) & 0x3ff;
    return x | y << 11 | z << 22;
}
std::array<float, 4> sphere(const std::vector<std::array<float, 3>>& pts) {
    if (pts.empty()) return {0, 0, 0, 0};
    float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
    for (const auto& p : pts) for (int k = 0; k < 3; ++k) mn[k] = std::min(mn[k], p[k]), mx[k] = std::max(mx[k], p[k]);
    std::array<float, 4> c{(mn[0] + mx[0]) / 2, (mn[1] + mx[1]) / 2, (mn[2] + mx[2]) / 2, 0};
    for (const auto& p : pts) c[3] = std::max(c[3], std::sqrt((p[0] - c[0]) * (p[0] - c[0]) + (p[1] - c[1]) * (p[1] - c[1]) + (p[2] - c[2]) * (p[2] - c[2])));
    return c;
}
struct OutVtx { float pos[3], nrm[3], uv[2]; std::vector<float> sw; uint32_t col = 0xFFFFFFFFu; };  // (col: D3DCOLOR ARGB, written with `colours`)
struct OutTri { int pass, mat; OutVtx v[3]; };

Bytes write_object(const std::vector<OutTri>& tris, int nbones, const std::map<int, std::pair<int, int>>& texmap, const Templates& t,
                   bool colours = false) {
    const int nw = nbones - 1;
    // (D3D FVF: normal, one uv set, position XYZ / XYZB1 / XYZB2 / XYZB3 by the blend weights; with `colours` (rigid
    // only) a diffuse colour after the normal: 0x152, as the arcade stage's vertex-lit pieces)
    if (colours && nw) throw Bad("unsupported");
    const uint32_t fvf = colours ? 0x152 : 0x110 | (nw == 1 ? 0x6 : nw == 2 ? 0x8 : nw == 3 ? 0xa : 0x2);
    const uint32_t stride = 24 + 4 * uint32_t(nw) + (colours ? 4 : 0);
    std::map<std::pair<int, int>, std::vector<const OutTri*>> groups;
    for (const auto& tr : tris) groups[{tr.pass, tr.mat}].push_back(&tr);
    Bytes vb, ib;
    struct S4 { int base, mat, s5, cnt; std::array<float, 4> sph; };
    std::vector<S4> s4;
    std::vector<std::array<int, 4>> s5;
    std::vector<std::array<uint32_t, 22>> mats;
    std::vector<std::array<float, 3>> all;
    std::vector<int> op, tr;
    for (const auto& [key, list] : groups) {
        std::map<std::vector<uint32_t>, int> vmap;
        const int base = int(vb.size() / stride), first = int(ib.size() / 2);
        std::vector<std::array<float, 3>> pts;
        for (const OutTri* tri : list)
            for (const OutVtx& v : tri->v) {
                std::vector<uint32_t> k(9 + v.sw.size());
                std::memcpy(k.data(), v.pos, 12);
                std::memcpy(k.data() + 3, v.nrm, 12);
                std::memcpy(k.data() + 6, v.uv, 8);
                k[8] = colours ? v.col : 0;
                std::memcpy(k.data() + 9, v.sw.data(), 4 * v.sw.size());
                auto [it, fresh] = vmap.emplace(k, int(vmap.size()));
                if (fresh) {
                    for (float f : v.pos) putf(vb, f);
                    for (int w = 0; w < nw; ++w) putf(vb, v.sw[size_t(w)]);
                    put32(vb, pack_normal(v.nrm));
                    if (colours) put32(vb, v.col);
                    putf(vb, v.uv[0]);
                    putf(vb, v.uv[1]);
                    pts.push_back({v.pos[0], v.pos[1], v.pos[2]});
                }
                if (it->second > 0xffff) throw Bad("Wii model too large");
                put16(ib, uint16_t(it->second));
            }
        const int ntri = (int(ib.size() / 2) - first) / 3;
        s5.push_back({5, first, ntri, ntri});
        auto m = key.first == 2 ? t.added : key.first ? t.transl : t.opaque;
        const auto tx = texmap.count(key.second) ? texmap.at(key.second) : std::pair{0, -1};
        m[0] = 0;
        if ((m[1] & 0xff00) == 0x5400 && !back_copies()) m[1] |= 0x4;  // (double-sided: no back-face culling)
        m[6] = uint32_t(tx.first);
        m[11] = uint32_t(tx.second >= 0 ? tx.second : tx.first);
        mats.push_back(m);
        (key.first ? tr : op).push_back(int(s4.size()));
        s4.push_back({base, int(mats.size()) - 1, int(s5.size()) - 1, 1, sphere(pts)});
        all.insert(all.end(), pts.begin(), pts.end());
    }
    const uint32_t mask = (op.empty() ? 0 : 1) | (tr.empty() ? 0 : 2);
    Bytes body;
    std::vector<uint32_t> sec;
    const uint32_t o0 = 0x34;
    sec.push_back(o0);
    put32(body, mask);
    for (float f : sphere(all)) putf(body, f);
    for (uint32_t v : {0u, 0u, ~0u, ~0u, ~0u, 0u, ~0u, ~0u, ~0u}) put32(body, v);
    sec.push_back(o0 + uint32_t(body.size()));
    sec.push_back(o0 + uint32_t(body.size()));
    put32(body, 0); put32(body, 1);
    sec.push_back(o0 + uint32_t(body.size()));
    for (int v : {0, op.empty() ? -1 : op[0], tr.empty() ? -1 : tr[0], int(op.size()), int(tr.size())}) put32(body, uint32_t(v));
    sec.push_back(o0 + uint32_t(body.size()));
    for (const auto& r : s4) {
        for (int v : {r.base, r.mat, r.s5, r.cnt}) put32(body, uint32_t(v));
        for (float f : r.sph) putf(body, f);
    }
    sec.push_back(o0 + uint32_t(body.size()));
    for (const auto& r : s5) for (int v : r) put32(body, uint32_t(v));
    sec.push_back(o0 + uint32_t(body.size()));
    const size_t s6 = body.size();
    body.resize(body.size() + 44);
    sec.push_back(o0 + uint32_t(body.size()));
    for (const auto& m : mats) for (uint32_t v : m) put32(body, v);
    sec.push_back(o0 + uint32_t(body.size()));
    body.insert(body.end(), t.light.begin(), t.light.end());
    align(body, 4);
    const uint32_t idx_off = o0 + uint32_t(body.size());
    body.insert(body.end(), ib.begin(), ib.end());
    align(body, 4);
    const uint32_t vtx_off = o0 + uint32_t(body.size());
    body.insert(body.end(), vb.begin(), vb.end());
    const uint32_t s6v[11] = {1, idx_off, vtx_off, 0, 0, 0, uint32_t(ib.size()), uint32_t(vb.size()), fvf, stride, 0};
    std::memcpy(body.data() + s6, s6v, 44);
    Bytes out;
    for (uint32_t s : sec) put32(out, s);
    for (uint32_t v : {1u, uint32_t(s4.size()), uint32_t(s5.size()), 1u}) put32(out, v);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

// GameCube CMPR (8x8 tiles of four big-endian DXT1 blocks, indices MSB first) -> DXT1.
Bytes cmpr_to_dxt1(int w, int h, View src) {
    const int bw = w / 4, bh = h / 4;
    Bytes dst(size_t(bw) * size_t(bh) * 8);
    size_t p = 0;
    for (int ty = 0; ty < bh; ty += 2)
        for (int tx = 0; tx < bw; tx += 2)
            for (int s = 0; s < 4; ++s, p += 8) {
                const int bx = tx + (s & 1), by = ty + (s >> 1);
                if (bx >= bw || by >= bh) continue;
                uint8_t* o = dst.data() + (size_t(by) * size_t(bw) + size_t(bx)) * 8;
                const uint16_t c0 = src.be16(p), c1 = src.be16(p + 2);
                o[0] = uint8_t(c0); o[1] = uint8_t(c0 >> 8); o[2] = uint8_t(c1); o[3] = uint8_t(c1 >> 8);
                for (int k = 0; k < 4; ++k) {
                    const uint8_t x = src.u8(p + 4 + size_t(k));
                    o[4 + k] = uint8_t(((x >> 6) & 3) | ((x >> 4) & 3) << 2 | ((x >> 2) & 3) << 4 | (x & 3) << 6);
                }
            }
    return dst;
}
// GameCube RGB5A3 (4x4 tiles of big-endian texels: bit 15 set = RGB555, else A3 RGB444) -> A8R8G8B8 swizzled
// (Morton order, as the arcade's swizzled textures).
// A see-through texture's clear texels take their opaque neighbours' colour (8 rounds outward): they were white
// (the Wii's RGB5A3 hair), and the texture filter mixed that white in at the cut-out edges -- pale blotches on the
// Paradise women's hair. (dst: swizzled ARGB as the converters below write it)
void bleed_clear(Bytes& dst, int w, int h) {
    auto morton = [](uint32_t x, uint32_t y, uint32_t w2, uint32_t h2) {
        uint32_t r = 0, bit = 0;
        for (uint32_t m = 1; m < w2 || m < h2; m <<= 1) {
            if (m < w2) r |= (x & m ? 1u : 0u) << bit++;
            if (m < h2) r |= (y & m ? 1u : 0u) << bit++;
        }
        return r;
    };
    const size_t n = size_t(w) * size_t(h);
    std::vector<size_t> at(n);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) at[size_t(y) * size_t(w) + size_t(x)] = size_t(morton(uint32_t(x), uint32_t(y), uint32_t(w), uint32_t(h))) * 4;
    std::vector<uint8_t> done(n);
    for (size_t i = 0; i < n; ++i) done[i] = dst[at[i] + 3] != 0;
    for (int round = 0; round < 8; ++round) {
        std::vector<std::pair<size_t, std::array<uint8_t, 3>>> fill;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const size_t i = size_t(y) * size_t(w) + size_t(x);
                if (done[i]) continue;
                int s[3] = {0, 0, 0}, c = 0;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int xx = (x + dx + w) % w, yy = (y + dy + h) % h;  // (wraps: textures repeat)
                        const size_t j = size_t(yy) * size_t(w) + size_t(xx);
                        if (!done[j]) continue;
                        for (int k = 0; k < 3; ++k) s[k] += dst[at[j] + size_t(k)];
                        ++c;
                    }
                if (c) fill.push_back({i, {uint8_t(s[0] / c), uint8_t(s[1] / c), uint8_t(s[2] / c)}});
            }
        if (fill.empty()) break;
        for (const auto& [i, col] : fill) {
            for (int k = 0; k < 3; ++k) dst[at[i] + size_t(k)] = col[size_t(k)];
            done[i] = 1;
        }
    }
}

Bytes rgb5a3_to_argb(int w, int h, View src, bool& alpha) {
    Bytes dst(size_t(w) * size_t(h) * 4);
    auto morton = [](uint32_t x, uint32_t y, uint32_t w2, uint32_t h2) {
        uint32_t r = 0, bit = 0;
        for (uint32_t m = 1; m < w2 || m < h2; m <<= 1) {
            if (m < w2) r |= (x & m ? 1u : 0u) << bit++;
            if (m < h2) r |= (y & m ? 1u : 0u) << bit++;
        }
        return r;
    };
    alpha = false;
    size_t p = 0;
    for (int ty = 0; ty < h; ty += 4)
        for (int tx = 0; tx < w; tx += 4)
            for (int y = 0; y < 4; ++y)
                for (int x = 0; x < 4; ++x, p += 2) {
                    const uint16_t c = src.be16(p);
                    uint8_t r, g, b, a;
                    if (c & 0x8000) {
                        r = uint8_t(((c >> 10) & 31) * 255 / 31), g = uint8_t(((c >> 5) & 31) * 255 / 31), b = uint8_t((c & 31) * 255 / 31), a = 255;
                    } else {
                        a = uint8_t(((c >> 12) & 7) * 255 / 7), r = uint8_t(((c >> 8) & 15) * 17), g = uint8_t(((c >> 4) & 15) * 17), b = uint8_t((c & 15) * 17);
                    }
                    if (a < 255) alpha = true;
                    const uint32_t px = uint32_t(tx + x), py = uint32_t(ty + y);
                    if (px >= uint32_t(w) || py >= uint32_t(h)) continue;
                    uint8_t* o = dst.data() + size_t(morton(px, py, uint32_t(w), uint32_t(h))) * 4;
                    o[0] = b, o[1] = g, o[2] = r, o[3] = a;
                }
    return dst;
}
// A converted texture: DXT1 (colour format 0x0c) or A8R8G8B8 swizzled (0x06).
// A DXT1 texture's colours scaled by (r, g, b) (0..1), block by block: both end colours scaled, a block whose order
// flips (or that becomes one colour) kept in the same 4-colour / 3-colour mode by swapping the ends and its indices.
Bytes scale_dxt1(const Bytes& px, float r, float g, float b) {
    Bytes o = px;
    auto sc = [&](uint16_t c) {
        const int R = int(std::lround(float(c >> 11) * r)), G = int(std::lround(float((c >> 5) & 63) * g)), B = int(std::lround(float(c & 31) * b));
        return uint16_t(std::clamp(R, 0, 31) << 11 | std::clamp(G, 0, 63) << 5 | std::clamp(B, 0, 31));
    };
    for (size_t k = 0; k + 8 <= o.size(); k += 8) {
        const uint16_t c0 = uint16_t(o[k] | o[k + 1] << 8), c1 = uint16_t(o[k + 2] | o[k + 3] << 8);
        uint16_t n0 = sc(c0), n1 = sc(c1);
        uint32_t idx = uint32_t(o[k + 4] | o[k + 5] << 8 | o[k + 6] << 16 | uint32_t(o[k + 7]) << 24);
        const bool four = c0 > c1;
        if (four && n0 <= n1) {
            if (n0 == n1) {
                if (n0 < 0xffff) ++n0; else --n1;  // (a hair apart: stays 4-colour, the colours all but one)
            }
            if (n0 < n1) {
                std::swap(n0, n1);
                idx ^= 0x55555555u;  // (0<->1, 2<->3)
            }
        } else if (!four && n0 > n1) {
            std::swap(n0, n1);
            uint32_t m = 0;
            for (int j = 0; j < 16; ++j) {
                const uint32_t v = (idx >> (2 * j)) & 3;
                m |= (v == 0 ? 1u : v == 1 ? 0u : v) << (2 * j);  // (0<->1; 2 = the middle; 3 = black)
            }
            idx = m;
        }
        o[k] = uint8_t(n0), o[k + 1] = uint8_t(n0 >> 8), o[k + 2] = uint8_t(n1), o[k + 3] = uint8_t(n1 >> 8);
        for (int j = 0; j < 4; ++j) o[k + 4 + size_t(j)] = uint8_t(idx >> (8 * j));
    }
    return o;
}

struct Tex { std::string name; int w, h; Bytes px; bool alpha = false; uint32_t cfmt = 0x0c; };
// A DXT1 texture with transparent texels (a 3-colour block using index 3).
bool has_alpha(const Bytes& px) {
    for (size_t o = 0; o + 8 <= px.size(); o += 8) {
        if ((px[o] | px[o + 1] << 8) > (px[o + 2] | px[o + 3] << 8)) continue;
        for (int k = 4; k < 8; ++k)
            for (int sh = 0; sh < 8; sh += 2)
                if (((px[o + size_t(k)] >> sh) & 3) == 3) return true;
    }
    return false;
}

// The pack textures a model file's materials use (words 6 and 11 of each 88-byte material: indices into its pack).
std::set<uint32_t> material_textures(const Bytes& mdl) {
    const View v{mdl.data(), mdl.size()};
    std::set<uint32_t> r;
    const uint32_t n = v.le32(4), end = v.le32(0xc);
    if (n > 4096) throw Bad("unexpected arcade file");
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t o = v.le32(0x10 + 4 * i), e = i + 1 < n ? v.le32(0x10 + 4 * (i + 1)) : end;
        if (e < o + 0x24) continue;  // (an emptied object)
        const uint32_t m0 = v.le32(o + 0x1c), m1 = v.le32(o + 0x20);
        for (uint32_t a = o + m0; m0 <= m1 && a + 88 <= o + m1; a += 88)
            for (uint32_t w : {24u, 44u})
                if (const uint32_t t = v.le32(a + w); t < 0x10000) r.insert(t);
    }
    return r;
}

// The texture pack: the arcade pack's own textures first (objects left as they were still use them by index), then
// the converted ones (ids of their own, past the arcade's). Arcade textures only the replaced objects used (`drop`)
// keep their place but shrink to a blank 4x4: the game's texture heap (33 MB, about 2 MB of it left over in the
// arcade game) can't hold both, and a full heap overwrites the memory below it (USB controller -> crash).
Bytes write_texpack(const std::vector<Tex>& texs, const Bytes& orig, uint32_t setid, const std::set<uint32_t>& drop) {
    const View ov{orig.data(), orig.size()};
    const uint32_t on = ov.le32(4), xpr = ov.le32(8), ids = ov.le32(0x10), nms = ov.le32(0x14);
    if (ov.le32(xpr) != 0x30525058) throw Bad("unexpected arcade file");  // "XPR0"
    const uint32_t ototal = ov.le32(xpr + 4), ohdr = ov.le32(xpr + 8);
    if (ohdr > ototal || on > 4096) throw Bad("unexpected arcade file");
    const uint32_t n = on + uint32_t(texs.size());
    uint32_t hdr = 0x800;
    while (12 + 20 * n + 4 > hdr) hdr += 0x800;
    Bytes data, res;
    ov.need(xpr + 12, 20 * size_t(on));
    ov.need(xpr + ohdr, ototal - ohdr);
    std::vector<uint32_t> starts{ototal - ohdr};  // (each texture's data runs to the next one's start)
    for (uint32_t i = 0; i < on; ++i) starts.push_back(ov.le32(xpr + 12 + 20 * i + 4));
    std::sort(starts.begin(), starts.end());
    std::map<uint32_t, uint32_t> moved;
    for (uint32_t i = 0; i < on; ++i) {
        const uint32_t e = xpr + 12 + 20 * i, common = ov.le32(e), off = ov.le32(e + 4), fmt = ov.le32(e + 12);
        uint32_t w[5] = {common, off, ov.le32(e + 8), fmt, ov.le32(e + 16)};
        if (drop.count(i) && common == 0x00040001 && off < ototal - ohdr) {
            w[1] = uint32_t(data.size());  // (a blank each: the game sizes a texture by the next one's offset)
            data.resize(data.size() + 0x80, 0);
            w[3] = (fmt & 0xff) | 0x0cu << 8 | 1u << 16 | 2u << 20 | 2u << 24;  // (DXT1 4x4, one level)
            w[4] = 0;
        } else if (off < ototal - ohdr) {
            auto [it, fresh] = moved.emplace(off, uint32_t(data.size()));
            if (fresh) {
                const uint32_t to = *std::upper_bound(starts.begin(), starts.end(), off);
                data.insert(data.end(), ov.p + xpr + ohdr + off, ov.p + xpr + ohdr + to);
                align(data, 0x80);
            }
            w[1] = it->second;
        }
        for (uint32_t v : w) put32(res, v);
    }
    align(data, 0x80);
    for (const auto& t : texs) {
        const uint32_t fmt = 0x2a | t.cfmt << 8 | 1 << 16 | uint32_t(std::log2(t.w)) << 20 | uint32_t(std::log2(t.h)) << 24;
        for (uint32_t v : {0x00040001u, uint32_t(data.size()), 0u, fmt, 0u}) put32(res, v);
        data.insert(data.end(), t.px.begin(), t.px.end());
        align(data, 0x80);
    }
    Bytes out;
    for (int i = 0; i < 8; ++i) put32(out, 0);
    set32(out, 4, n);
    set32(out, 8, 0x20);
    out.insert(out.end(), {'X', 'P', 'R', '0'});
    put32(out, hdr + uint32_t(data.size()));
    put32(out, hdr);
    out.insert(out.end(), res.begin(), res.end());
    put32(out, ~0u);
    while (out.size() < 0x20 + hdr) out.push_back(0xad);
    out.insert(out.end(), data.begin(), data.end());
    const uint32_t p1 = uint32_t(out.size());
    for (uint32_t i = 0; i < n; ++i) put32(out, 20 * i);
    const uint32_t p2 = uint32_t(out.size());
    for (uint32_t i = 0; i < on; ++i) put32(out, ov.le32(ids + 4 * i));
    for (uint32_t i = 0; i < texs.size(); ++i) put32(out, 0x10000u + setid * 0x400u + i);
    const uint32_t p3 = uint32_t(out.size());
    Bytes names;
    for (uint32_t i = 0; i < n; ++i) {
        put32(out, 4 * n + uint32_t(names.size()));
        if (i < on) {
            for (size_t q = nms + ov.le32(nms + 4 * i); ov.u8(q); ++q) names.push_back(ov.u8(q));
        } else {
            for (char c : texs[i - on].name) names.push_back(uint8_t(std::toupper(uint8_t(c))));
        }
        names.push_back(0);
    }
    out.insert(out.end(), names.begin(), names.end());
    align(out, 16);
    set32(out, 0xc, p1);
    set32(out, 0x10, p2);
    set32(out, 0x14, p3);
    return out;
}

// One enemy set: Wii models gos (12 entries, the same order as `models`) + textures gts -> arcade mdl/tex.
// patches: program part list entry -> its new bones (arcade ids), for patch_program.
void convert_set(const fs::path& wii, const fs::path& media, const Xbe& xbe, const fs::path& dir, const SetSpec& spec_in,
                 std::map<uint32_t, std::vector<int>>& patches, const std::map<int, std::array<float, 3>>& ref) {
    // Models the mode leaves as in the normal Wii game (Ninja: McCoy and three of the rescued workers, byte for byte
    // the same) stay the arcade's own: converted they only lose the arcade's materials (McCoy came out shiny).
    SetSpec spec = spec_in;
    {
        const std::string g = std::string("objset_chr_") + spec_in.name + ".gos", gj = spec_in.gos ? std::string("objset_chr_") + spec_in.gos + ".gos" : g;
        const Bytes nb = fs::exists(wii / "mdl" / g) ? read_file(wii / "mdl" / g) : Bytes{}, jb = read_file(wii / "mdl" / g_mode / gj);
        const auto ne = nb.empty() ? decltype(set_entries(jb)){} : set_entries(nb), je = set_entries(jb);
        auto name_of = [](const View& e) { std::string r; for (size_t k = 0; k < 0x40 && e.u8(k); ++k) r += char(e.u8(k)); return r; };
        std::vector<std::pair<int, uint32_t>> keep;
        for (const auto& m : spec_in.models) {
            bool same = false;
            if (m.first >= 0 && size_t(m.first) < je.size()) {
                const View jv = je[size_t(m.first)].second;
                for (const auto& [unused, nv] : ne)
                    if (name_of(nv) == name_of(jv)) {  // (the same bytes; one can have a little more padding at its end)
                        const View& lo = nv.n <= jv.n ? nv : jv; const View& hi = nv.n <= jv.n ? jv : nv;
                        same = hi.n - lo.n <= 32 && !std::memcmp(lo.p, hi.p, lo.n) && std::all_of(hi.p + lo.n, hi.p + hi.n, [](uint8_t b) { return b == 0 || b == 0xFF; });
                    }
                if (same && std::getenv("GSQUAD_TRACE_NINJA"))
                    std::fprintf(stderr, "[ninja] %s %s: as in the normal game, the arcade's own kept\n", spec_in.name, name_of(jv).c_str());
            }
            if (!same) keep.push_back(m);
        }
        spec.models = std::move(keep);
    }
    if (spec.models.empty()) return;
    const std::string gos = std::string("objset_chr_") + (spec.gos ? spec.gos : spec.name) + ".gos",
                      gts = std::string("texset_chr_") + (spec.gts ? spec.gts : spec.name) + ".gts",
                      normal_gos = std::string("objset_chr_") + spec.name + ".gos",
                      mdl = std::string("mdl_chr_") + spec.name + ".bin", tex = std::string("tex_chr_") + spec.name + ".bin",
                      out_mdl = std::string("mdl_chr_") + (spec.out ? spec.out : spec.name) + ".bin",
                      out_tex = std::string("tex_chr_") + (spec.out ? spec.out : spec.name) + ".bin";
    const uint32_t setid = spec.setid;
    std::vector<Model> models;
    for (const auto& [wi, d] : spec.models) models.push_back(model_at(xbe, d, setid));
    const Bytes orig = read_file(media / mdl), origtex = read_file(media / tex);
    const View ov{orig.data(), orig.size()};
    const uint32_t n = ov.le32(4);
    if (n == 0 || n > 4096) throw Bad("unexpected arcade file");
    std::vector<uint32_t> offs(n + 1);
    for (uint32_t i = 0; i < n; ++i) offs[i] = ov.le32(0x10 + 4 * i);
    offs[n] = ov.le32(0xc);  // the name table follows the objects
    auto objv = [&](uint32_t i) { return ov.sub(offs[i], offs[i + 1] - offs[i]); };
    auto obj_name = [&](uint32_t i) {
        std::string nm;
        for (size_t sn = ov.le32(offs[n] + 4 * size_t(i)); ov.u8(sn); ++sn) nm += char(ov.u8(sn));
        return nm;
    };
    Templates t;
    {
        // Opaque: object 0's first material. See-through: the first see-through subset's material of an object
        // that has one (a face's: hair, lashes), else object 7's (as before; opaque in every set seen).
        // Unless that one is glossy (word 2 bits 0x4800: the black suits' shoes, the hostages' and the President's
        // clothes -- on skin a chrome sheen): then a hand's (bare skin, e.g. the black suits' 0x22400 / 0x22401).
        View o0 = objv(0);
        if (o0.le32(o0.le32(0x1c) + 8) & 0x4800) {
            // (a hand part first: "_te_" in its name, from the part lists and the hands; else any plain part)
            uint32_t pick = ~0u;
            for (int pass = 0; pass < 2 && pick == ~0u; ++pass)
                for (const auto& mdl : models) {
                    std::vector<Part> all_parts = mdl.parts;
                    all_parts.insert(all_parts.end(), mdl.hands.begin(), mdl.hands.end());
                    for (const auto& q : all_parts) {
                        const uint32_t i = q.obj & 0xffff;
                        if (i >= n || offs[i + 1] < offs[i] + 0x24) continue;
                        if (pass == 0 && obj_name(i).find("_te_") == std::string::npos) continue;
                        const View o = objv(i);
                        if (o.le32(o.le32(0x1c) + 8) & 0x4800) continue;
                        pick = i;
                        break;
                    }
                    if (pick != ~0u) break;
                }
            if (pick != ~0u) {
                o0 = objv(pick);
                if (std::getenv("GSQUAD_TRACE_NINJA")) std::fprintf(stderr, "[ninja] %s opaque material from object %u %s\n", spec.name, pick, obj_name(pick).c_str());
            }
        }
        for (int k = 0; k < 22; ++k) t.opaque[size_t(k)] = o0.le32(o0.le32(0x1c) + 4 * size_t(k));
        size_t tm = 0;
        View to = objv(std::min<uint32_t>(7, n - 1));
        for (uint32_t i = 0; i < n; ++i) {
            const View o = objv(i);
            if (!(o.le32(0x34) & 2)) continue;
            const int32_t tr0 = int32_t(o.le32(o.le32(0xc) + 8));  // (the first see-through subset)
            if (tr0 < 0) continue;
            const uint32_t mat = o.le32(o.le32(0x10) + 32 * uint32_t(tr0) + 4);
            to = o;
            tm = mat;
            break;
        }
        for (int k = 0; k < 22; ++k) t.transl[size_t(k)] = to.le32(to.le32(0x1c) + 88 * tm + 4 * size_t(k));
        if (std::getenv("GSQUAD_TRACE_NINJA")) {
            std::fprintf(stderr, "[ninja] %s see-through material:", spec.name);
            for (uint32_t v : t.transl) std::fprintf(stderr, " %x", v);
            std::fprintf(stderr, "\n");
        }
        const View l = o0.sub(o0.le32(0x20), 0x44);
        t.light.assign(l.p, l.p + 0x44);
    }
    const Bytes gosb = read_file(wii / "mdl" / g_mode / gos), gtsb = read_file(wii / "tex" / g_mode / gts);
    const auto wmodels = set_entries(gosb);
    for (const auto& [wi, d] : spec.models)
        if (wi < 0 || size_t(wi) >= wmodels.size()) throw Bad("unexpected Wii file");
    std::map<std::string, View> tset;
    for (const auto& [unused, v] : set_entries(gtsb)) {  // (a texture entry: u32 size, then its name)
        std::string name;
        for (size_t k = 4; k < 0x24 && v.u8(k); ++k) name += char(v.u8(k));
        tset[name] = v;
    }
    std::vector<Tex> texs;
    std::map<std::string, int> texidx;
    const uint32_t tbase = View{origtex.data(), origtex.size()}.le32(4);  // (the arcade pack's own textures come first)
    auto texture = [&](const std::string& file) -> int {
        std::string key = file;
        if (key.size() > 4 && key.compare(key.size() - 4, 4, ".gvr") == 0) key.resize(key.size() - 4);
        const auto it = tset.find(key);
        if (it == tset.end()) return -1;
        if (const auto f = texidx.find(key); f != texidx.end()) return f->second;  // (indices past the arcade's own)
        const View e = it->second;
        size_t g = 0;
        while (g + 16 <= e.n && std::memcmp(e.p + g, "GVRT", 4)) g += 4;
        if (g + 16 > e.n) throw Bad("damaged Wii texture");
        const int fmt = e.u8(g + 11), w = e.be16(g + 12), h = e.be16(g + 14);
        if ((fmt != 0xe && fmt != 5) || w < 8 || h < 8 || w > 1024 || h > 1024 || (w & (w - 1)) || (h & (h - 1)))
            throw Bad("unsupported Wii texture (format " + std::to_string(fmt) + ")");
        if (fmt == 0xe) {
            texs.push_back({key, w, h, cmpr_to_dxt1(w, h, e.sub(g + 16, size_t(w) * size_t(h) / 2))});
            texs.back().alpha = has_alpha(texs.back().px);
            if (std::getenv("GSQUAD_TRACE_NINJA")) std::fprintf(stderr, "[ninja] texture %s %dx%d fmt %d alpha %d\n", key.c_str(), w, h, fmt, int(texs.back().alpha));
        } else {
            bool a = false;
            Bytes px = rgb5a3_to_argb(w, h, e.sub(g + 16, size_t(w) * size_t(h) * 2), a);
            if (a) bleed_clear(px, w, h);
            texs.push_back({key, w, h, std::move(px), a, 0x06});
            if (std::getenv("GSQUAD_TRACE_NINJA")) std::fprintf(stderr, "[ninja] texture %s %dx%d fmt %d alpha %d\n", key.c_str(), w, h, fmt, int(a));
        }
        return texidx[key] = int(tbase + texs.size()) - 1;
    };
    std::map<uint32_t, Bytes> fresh;
    std::map<uint32_t, std::vector<int>> made_bones;  // object -> its bones (Wii matrices), once made
    for (size_t k = 0; k < models.size(); ++k) {
        const View mv = wmodels[size_t(spec.models[k].first)].second;
        const NN nn(mv.sub(0x40, mv.n - 0x40));  // (after the entry's name header)
        const auto wpar = nn.parents();
        const auto names = nn.tex_names();
        std::map<int, std::pair<int, int>> texmap;
        const auto mats = nn.materials();
        for (size_t i = 0; i < mats.size(); ++i) {
            const int d = mats[i].diffuse >= 0 && size_t(mats[i].diffuse) < names.size() ? texture(names[size_t(mats[i].diffuse)]) : -1;
            // (the colour texture itself in the specular slot -- kunoichi's head, some hair -- is no specular map:
            // left out, else the whole head shines)
            int s = mats[i].spec >= 0 && mats[i].spec != mats[i].diffuse && size_t(mats[i].spec) < names.size() ? texture(names[size_t(mats[i].spec)]) : -1;
            // The specular map as the Wii uses it: times the material's specular colour (skin: about 0.3) -- at full
            // strength the arcade's second stage makes chrome patches of the skin. Capped at 0.3: faces and hair
            // with colour 1.0 (McCoy, the women of both modes) came out shiny.
            constexpr float kMaxSpec = 0.3f;
            const float sc[3] = {std::min(mats[i].spec_col[0], kMaxSpec), std::min(mats[i].spec_col[1], kMaxSpec), std::min(mats[i].spec_col[2], kMaxSpec)};
            if (s >= int(tbase) && size_t(s - int(tbase)) < texs.size() && texs[size_t(s) - tbase].cfmt == 0x0c &&
                (sc[0] < 0.99f || sc[1] < 0.99f || sc[2] < 0.99f)) {
                char tag[48];
                std::snprintf(tag, sizeof tag, "*%.3f,%.3f,%.3f", double(sc[0]), double(sc[1]), double(sc[2]));
                const std::string key = texs[size_t(s) - tbase].name + tag;
                if (const auto f = texidx.find(key); f != texidx.end()) s = f->second;
                else {
                    Tex t = texs[size_t(s) - tbase];
                    t.px = scale_dxt1(t.px, std::clamp(sc[0], 0.0f, 1.0f), std::clamp(sc[1], 0.0f, 1.0f), std::clamp(sc[2], 0.0f, 1.0f));
                    t.name = key;
                    texs.push_back(std::move(t));
                    s = texidx[key] = int(tbase + texs.size() - 1);
                }
            }
            texmap[int(i)] = {d >= 0 ? d : int(tbase), s};
            if (std::getenv("GSQUAD_TRACE_NINJA"))
                std::fprintf(stderr, "[ninja] model %zu mat %zu diffuse %d (%s) -> %d spec %d (%s, colour %.2f %.2f %.2f) -> %d\n", k, i, mats[i].diffuse,
                             mats[i].diffuse >= 0 && size_t(mats[i].diffuse) < names.size() ? names[size_t(mats[i].diffuse)].c_str() : "-", d, mats[i].spec,
                             mats[i].spec >= 0 && size_t(mats[i].spec) < names.size() ? names[size_t(mats[i].spec)].c_str() : "-", double(sc[0]), double(sc[1]), double(sc[2]), s);
        }
        // This model's parts and its hands (each model has its own hand objects; ones already made are left).
        std::vector<Part> parts = models[k].parts;
        std::set<int> skip;
        for (const auto& h : models[k].hands) parts.push_back(h);
        if (std::getenv("GSQUAD_TRACE_NINJA") && k == 0)
            for (const auto& q : parts) {
                std::fprintf(stderr, "[ninja] part %u %s bones", q.obj & 0xffff, obj_name(q.obj & 0xffff).c_str());
                for (int bb : q.bones) std::fprintf(stderr, " %d(w%d)", bb, a2w(bb));
                std::fprintf(stderr, "\n");
            }
        // Each enemy's own hands (<its parts' prefix>_j_te_l / _r, e.g. teki_grl_02_j_te_l, picked by the game outside
        // the part lists): the same bones as the shared hands of that side.
        std::string prefix = obj_name(models[k].parts[0].obj & 0xffff);
        if (const size_t cut = prefix.find("_j_"); cut != std::string::npos) prefix.resize(cut);
        else prefix.clear();
        if (!prefix.empty())
            for (const char* side : {"_j_te_l", "_j_te_r"}) {
                const std::string want = prefix + side;
                const Part* like = nullptr;
                for (const auto& h : models[k].hands) {
                    const std::string hn = obj_name(h.obj & 0xffff);
                    if (hn.size() >= 7 && hn.compare(hn.size() - 7, 7, side) == 0) { like = &h; break; }
                }
                if (!like) continue;
                for (uint32_t i = 0; i < n; ++i)
                    if (obj_name(i) == want) {
                        bool have = false;
                        for (const auto& q : parts) have = have || (q.obj & 0xffff) == i;
                        if (!have) parts.push_back(Part{(setid << 16) | i, like->bones});
                    }
            }
        if (std::getenv("GSQUAD_TRACE_NINJA"))
            for (const auto& h : models[k].hands) std::fprintf(stderr, "[ninja] model %zu hand object %u\n", k, h.obj & 0xffff);
        std::map<int, std::vector<size_t>> self;  // (several parts can share a bone: the hand variants)
        std::map<int, std::vector<size_t>> member;
        std::vector<std::vector<int>> bones(parts.size());
        for (size_t i = 0; i < parts.size(); ++i) {
            for (int a : parts[i].bones) bones[i].push_back(a2w(a));
            self[bones[i].at(0)].push_back(i);
            for (int w : bones[i]) member[w].push_back(i);
        }
        auto parent = [&](int b) { const auto it = wpar.find(b); return it == wpar.end() ? -1 : it->second; };
        // Steps between two bones through the skeleton (via their nearest shared ancestor).
        auto bone_distance = [&](int a, int b) {
            std::map<int, int> up;
            for (int x = a, d = 0, guard = 0; x >= 0 && guard < 64; x = parent(x), ++d, ++guard) up.emplace(x, d);
            for (int x = b, d = 0, guard = 0; x >= 0 && guard < 64; x = parent(x), ++d, ++guard)
                if (const auto it = up.find(x); it != up.end()) return it->second + d;
            return 1 << 20;
        };
        if (std::getenv("GSQUAD_TRACE_NINJA_SKEL")) {
            std::fprintf(stderr, "[ninja] %s model %zu skeleton:", spec.name, k);
            for (const auto& [c, pp] : wpar) std::fprintf(stderr, " %d<%d", c, pp);
            std::fprintf(stderr, "\n");
        }
        std::vector<std::vector<OutTri>> per(parts.size());
        std::vector<Tri> all = nn.triangles();
        // Surfaces the Wii model has on both sides (the Paradise women's hair: an inner copy on the same spot, its
        // normals turned inward): drawn double-sided, the inner copy (lit from inside, dark) fought the outer one --
        // dark patches all over the hair. Left out, the hair turned see-through from behind (the far side's inner copy
        // fills the gaps of the hair texture's spikes). So the inner copy of each pair moves in a little, along its own
        // (inward) normals: the outer one in front from outside, the inner one still seen through the gaps.
        // The arcade draws its see-through pass blended without depth writes, in triangle order: the two copies were
        // not depth-sorted at all (the inner one on top wherever it came later). These materials go into the solid
        // pass instead (alpha-tested, depth written; the hair's spikes cut out as on the Wii).
        constexpr float kInnerDepth = 0.003f;  // (3 mm)
        std::set<int> twin_mats;
        {
            struct T { std::array<float, 3> c, n; };
            std::map<int, std::vector<std::pair<size_t, T>>> per_mat;
            for (size_t ti = 0; ti < all.size(); ++ti) {
                const Tri& tri = all[ti];
                T x{};
                for (int q = 0; q < 3; ++q) {
                    x.c[size_t(q)] = (tri.v[0].pos[q] + tri.v[1].pos[q] + tri.v[2].pos[q]) / 3;
                    x.n[size_t(q)] = tri.v[0].nrm[q] + tri.v[1].nrm[q] + tri.v[2].nrm[q];
                }
                const float l = std::sqrt(x.n[0] * x.n[0] + x.n[1] * x.n[1] + x.n[2] * x.n[2]);
                if (l <= 0) continue;
                for (float& v : x.n) v /= l;
                per_mat[tri.mat].push_back({ti, x});
            }
            // Triangles of the whole model a ray from c along n crosses (not counting the ones at c itself).
            auto hits = [&](const std::array<float, 3>& c, const std::array<float, 3>& n) {
                int count = 0;
                for (const Tri& tri : all) {
                    float e1[3], e2[3], s0[3], p[3], qv[3];
                    for (int q = 0; q < 3; ++q) {
                        e1[q] = tri.v[1].pos[q] - tri.v[0].pos[q];
                        e2[q] = tri.v[2].pos[q] - tri.v[0].pos[q];
                        s0[q] = c[size_t(q)] - tri.v[0].pos[q];
                    }
                    p[0] = n[1] * e2[2] - n[2] * e2[1], p[1] = n[2] * e2[0] - n[0] * e2[2], p[2] = n[0] * e2[1] - n[1] * e2[0];
                    const float det = e1[0] * p[0] + e1[1] * p[1] + e1[2] * p[2];
                    if (std::fabs(det) < 1e-12f) continue;
                    const float u = (s0[0] * p[0] + s0[1] * p[1] + s0[2] * p[2]) / det;
                    if (u < 0 || u > 1) continue;
                    qv[0] = s0[1] * e1[2] - s0[2] * e1[1], qv[1] = s0[2] * e1[0] - s0[0] * e1[2], qv[2] = s0[0] * e1[1] - s0[1] * e1[0];
                    const float w = (n[0] * qv[0] + n[1] * qv[1] + n[2] * qv[2]) / det;
                    if (w < 0 || u + w > 1) continue;
                    if ((e2[0] * qv[0] + e2[1] * qv[1] + e2[2] * qv[2]) / det > 0.01f) ++count;
                }
                return count;
            };
            std::vector<bool> drop(all.size());  // (drop: the inner copies)
            size_t dropped = 0;
            for (const auto& [mat, v] : per_mat) {
                std::array<float, 3> mid{};
                for (const auto& [ti, x] : v) for (int q = 0; q < 3; ++q) mid[size_t(q)] += x.c[size_t(q)] / float(v.size());
                for (size_t i = 0; i < v.size(); ++i)
                    for (size_t j = 0; j < v.size(); ++j) {
                        if (i == j) continue;
                        const T& a = v[i].second;
                        const T& b = v[j].second;
                        const float dx = a.c[0] - b.c[0], dy = a.c[1] - b.c[1], dz = a.c[2] - b.c[2];
                        if (dx * dx + dy * dy + dz * dz >= 0.004f * 0.004f || a.n[0] * b.n[0] + a.n[1] * b.n[1] + a.n[2] * b.n[2] > -0.5f) continue;
                        // (a twin: a goes if more of the model lies in front of it than of b -- the inner copy faces the
                        // head; on even terms, the one facing the material's centre more)
                        const int ha = hits(a.c, a.n), hb = hits(b.c, b.n);
                        float fa = 0, fb = 0;
                        for (int q = 0; q < 3; ++q) fa += a.n[size_t(q)] * (a.c[size_t(q)] - mid[size_t(q)]), fb += b.n[size_t(q)] * (b.c[size_t(q)] - mid[size_t(q)]);
                        if ((ha > hb || (ha == hb && fa < fb)) && !drop[v[j].first]) drop[v[i].first] = true, ++dropped, twin_mats.insert(mat);
                        break;
                    }
            }
            if (dropped) {
                for (size_t ti = 0; ti < all.size(); ++ti)
                    if (drop[ti])
                        for (Vtx& vx : all[ti].v) {
                            const float l = std::sqrt(vx.nrm[0] * vx.nrm[0] + vx.nrm[1] * vx.nrm[1] + vx.nrm[2] * vx.nrm[2]);
                            if (l > 0) for (int q = 0; q < 3; ++q) vx.pos[q] += vx.nrm[q] / l * kInnerDepth;
                        }
                if (std::getenv("GSQUAD_TRACE_NINJA")) std::fprintf(stderr, "[ninja] %s model %zu: %zu inner copies of two-sided surfaces moved in\n", spec.name, k, dropped);
            }
        }
        // A model on a skeleton of other proportions (the kunoichi: smaller, narrower) is fitted onto the arcade's
        // (the male models' = ref): scaled to its hip height, then each vertex moved by its bones' remaining joint
        // offsets (weighted). The arcade animates the arcade skeleton: else her joints bent at the wrong places
        // (hands off the gun, shoulders out).
        // The reference: the normal Wii model in the same slot (its skeleton = the arcade's; imported with the Ninja
        // files), else the male models' (then only a model far off it is fitted: the bosses are bigger by design).
        std::map<int, std::array<float, 3>> own_ref;
        bool exact = false;
        try {
            const Bytes nb = read_file(wii / "mdl" / normal_gos);
            const auto ne = set_entries(nb);
            const size_t wi = size_t(spec.models[k].first);
            if (wi < ne.size()) own_ref = NN(ne[wi].second.sub(0x40, ne[wi].second.n - 0x40)).joints(), exact = !own_ref.empty();
        } catch (const std::exception&) {
        }
        // (Matrices are numbered over the joints a model has: the normal Wii KUROFUKU has no chest joint, so its
        //  numbers run one past its Paradise woman's from there on. Her joints are paired with its by leaving out the
        //  one of hers that fits best; that joint follows its parent's.)
        const auto mine = nn.joints();
        std::map<int, int> jmap;  // (her joint -> the reference's)
        for (const auto& [m, pj] : mine) jmap[m] = m;
        if (exact && own_ref.size() + 1 == mine.size() && mine.count(0) && own_ref.count(0) && mine.at(0)[1] > 0.1f) {
            const float sc = own_ref.at(0)[1] / mine.at(0)[1];
            int best = -1;
            float best_d = 1e30f;
            for (const auto& [r, unused] : mine) {
                float d = 0;
                bool ok = r > 0;
                for (const auto& [m, pj] : mine) {
                    if (m == r) continue;
                    const auto it = own_ref.find(m < r ? m : m - 1);
                    if (it == own_ref.end()) { ok = false; break; }
                    for (int c = 0; c < 3; ++c) d += std::fabs(it->second[size_t(c)] - sc * pj[size_t(c)]);
                }
                if (ok && d < best_d) best_d = d, best = r;
            }
            if (best > 0) {
                for (auto& [m, to] : jmap) to = m < best ? m : m - 1;
                const int up = parent(best);
                jmap[best] = up >= 0 && up < best ? up : best - 1;
                if (std::getenv("GSQUAD_TRACE_NINJA")) std::fprintf(stderr, "[ninja] %s model %zu: own joint %d left out of the fit\n", spec.name, k, best);
            } else exact = false;
        } else if (exact && own_ref.size() != mine.size()) exact = false;
        const auto& rj = exact ? own_ref : ref;
        if (!rj.empty() && mine.count(0) && rj.count(0) && mine.at(0)[1] > 0.1f &&
            (exact || (mine.size() == rj.size() && std::fabs(rj.at(0)[1] / mine.at(0)[1] - 1.0f) > 0.05f))) {
            const auto& ref = rj;
            const float sc = ref.at(0)[1] / mine.at(0)[1];
            auto rpos = [&](int m) -> const std::array<float, 3>* {
                const auto j = jmap.find(m);
                const auto it = j == jmap.end() ? ref.end() : ref.find(j->second);
                return it == ref.end() ? nullptr : &it->second;
            };
            float worst = 0;
            for (const auto& [m, pj] : mine)
                if (const auto* q = rpos(m))
                    for (int c = 0; c < 3; ++c) worst = std::max(worst, std::fabs((*q)[size_t(c)] - pj[size_t(c)]));
            if (worst > 1e-3f) {
                if (std::getenv("GSQUAD_TRACE_NINJA")) std::fprintf(stderr, "[ninja] %s model %zu fitted (scale %.3f%s)\n", spec.name, k, sc, exact ? "" : ", male skeleton");
                for (Tri& tri : all)
                    for (Vtx& v : tri.v) {
                        float d[3] = {0, 0, 0}, tw = 0;
                        for (const auto& [m, x] : v.w) {
                            const auto* q = rpos(m);
                            const auto bj = mine.find(m);
                            if (!q || bj == mine.end()) continue;
                            for (int c = 0; c < 3; ++c) d[c] += x * ((*q)[size_t(c)] - sc * bj->second[size_t(c)]);
                            tw += x;
                        }
                        for (int c = 0; c < 3; ++c) v.pos[c] = v.pos[c] * sc + (tw > 0 ? d[c] / tw : 0.0f);
                    }
            }
        }
        std::vector<std::vector<std::pair<const Tri*, int>>> raw(parts.size());  // (triangle, its main bone)
        for (const Tri& tri : all) {
            std::vector<std::pair<int, float>> tot;
            for (const Vtx& v : tri.v)
                for (const auto& [m, x] : v.w) {
                    auto it = std::find_if(tot.begin(), tot.end(), [&](auto& e) { return e.first == m; });
                    if (it == tot.end()) tot.emplace_back(m, x); else it->second += x;
                }
            if (tot.empty()) continue;
            const int d = std::max_element(tot.begin(), tot.end(), [](auto& a, auto& b) { return a.second < b.second; })->first;
            if (skip.count(d)) continue;
            if (const char* dm = std::getenv("GSQUAD_NINJA_DROP_MAT"); dm && std::atoi(dm) == tri.mat) continue;  // (test)
            // The part that carries most of the triangle's weight among the parts using its main bone (or the
            // nearest ancestor some part uses); its own-bone twins too (the hand variants). A first-found part could
            // carry little of it (an upper-arm triangle in the forearm part: the shoulder stretched).
            std::vector<size_t> targets;
            for (int b = d, guard = 0; b >= 0 && targets.empty() && guard < 64; ++guard) {
                const auto mb = member.find(b);
                if (mb == member.end() || mb->second.empty()) { b = parent(b); continue; }
                auto cover = [&](size_t i) {
                    float c = 0;
                    for (const auto& [m, x] : tot)
                        if (std::find(bones[i].begin(), bones[i].end(), m) != bones[i].end()) c += x;
                    return c;
                };
                size_t best = mb->second[0];
                float bc = -1;
                for (size_t i : mb->second) {
                    const float c = cover(i) + (bones[i][0] == b ? 1e-3f : 0.0f);
                    if (c > bc) bc = c, best = i;
                }
                for (size_t i : mb->second)
                    if (bones[i][0] == bones[best][0] && bones[i] == bones[best]) targets.push_back(i);
            }
            (void)self;
            for (const size_t part : targets) raw[part].push_back({&tri, d});
        }
        // Each body part's bones (the program's part list, up to 4: its own first) become the ones its Wii triangles
        // lean on most: the arcade's lists don't fit the Wii's skinning (a shoulder blended over chest, collar and
        // upper arm pulled away from the body). The hand parts keep theirs (the game picks the hand objects
        // outside the lists). The program's lists are changed to match when the files are used (patch_program).
        const size_t nmain = models[k].parts.size();
        for (size_t i = 0; i < nmain; ++i) {
            const uint32_t o = parts[i].obj & 0xffff;
            if (const auto f = made_bones.find(o); f != made_bones.end()) { bones[i] = f->second; continue; }
            std::map<int, float> wsum;
            for (const auto& [tp, dd] : raw[i])
                for (const Vtx& v : tp->v)
                    for (const auto& [m, x] : v.w) wsum[m] += x;
            std::vector<std::pair<float, int>> order;
            for (const auto& [m, x] : wsum)
                if (m != bones[i][0] && x > 0.05f) order.push_back({x, m});
            std::sort(order.begin(), order.end(), std::greater<>());
            std::vector<int> nb{bones[i][0]};
            for (size_t q = 0; q < order.size() && nb.size() < 4; ++q) nb.push_back(order[q].second);
            bones[i] = nb;
            made_bones[o] = nb;
        }
        for (size_t i = 0; i < nmain; ++i)
            if (parts[i].entry) {
                std::vector<int> ab;
                for (int w : bones[i]) ab.push_back(w2a(w));
                patches[parts[i].entry] = ab;
            }
        for (size_t part = 0; part < parts.size(); ++part)
            for (const auto& [tp, d] : raw[part]) {
            const Tri& tri = *tp;
            const auto& bl = bones[part];
            // (the Wii model's second mesh group is its skinned meshes, not see-through ones: the arcade's
            // transparent pass only for textures with transparent texels)
            const auto tm = texmap.find(tri.mat);
            const bool alpha = tm != texmap.end() && tm->second.first >= int(tbase) && size_t(tm->second.first - int(tbase)) < texs.size() &&
                               texs[size_t(tm->second.first - int(tbase))].alpha;
            OutTri o{alpha && !twin_mats.count(tri.mat) ? 1 : 0, tri.mat, {}};
            for (int c = 0; c < 3; ++c) {
                const Vtx& v = tri.v[c];
                OutVtx& ov2 = o.v[c];
                std::memcpy(ov2.pos, v.pos, 12);
                std::memcpy(ov2.nrm, v.nrm, 12);
                std::memcpy(ov2.uv, v.uv, 8);
                ov2.sw.assign(bl.size(), 0.0f);
                // A bone the part can't use goes to the part's bone nearest it in the skeleton (up or down the
                // chain: a forearm vertex in a hand part follows the forearm, not the hand -- else it stretched).
                for (const auto& [m, x] : v.w) {
                    size_t best = 0;
                    int best_d = 1 << 30;
                    for (size_t q = 0; q < bl.size(); ++q) {
                        const int dd = bone_distance(m, bl[q]);
                        if (dd < best_d) best_d = dd, best = q;
                    }
                    ov2.sw[best] += x;
                    if (best_d > 0 && std::getenv("GSQUAD_TRACE_NINJA_W")) std::fprintf(stderr, "[ninja] w %s part %u bone %d -> %d dist %d weight %.2f\n", spec.name, parts[part].obj & 0xffff, m, bl[best], best_d, x);
                }
                float s = 0;
                for (float x : ov2.sw) s += x;
                if (s <= 0) s = 1;
                for (float& x : ov2.sw) x /= s;
            }
            // (the Wii's front faces wind the other way round from the arcade's: else the inside is drawn)
            std::swap(o.v[1], o.v[2]);
            if (const char* od = std::getenv("GSQUAD_NINJA_OBJ")) {  // (test: the triangles per part, bind pose)
                std::FILE* f = std::fopen((std::string(od) + "/" + (spec.out ? spec.out : spec.name) + "_" + std::to_string(k) + ".txt").c_str(), "a");
                if (f) {
                    std::fprintf(f, "%u %d", parts[part].obj & 0xffff, tri.mat);
                    for (const auto& vv : o.v) std::fprintf(f, " %g %g %g", vv.pos[0], vv.pos[1], vv.pos[2]);
                    std::fprintf(f, " %d", d);
                    for (const auto& vv : tri.v) {
                        std::fprintf(f, " |");
                        for (const auto& [m, x] : vv.w) std::fprintf(f, " %d:%.2f", m, x);
                    }
                    std::fprintf(f, " #");
                    for (const auto& vv : o.v) std::fprintf(f, " %g %g %g", vv.nrm[0], vv.nrm[1], vv.nrm[2]);
                    std::fprintf(f, "\n");
                    std::fclose(f);
                }
            }
            // The Wii draws its characters without back-face culling (open cloth: hakama, hood edges, sleeves): the
            // other side too, its normal turned round (else the inside of the cloth showed the scene through it).
            // (drawn so by the arcade's double-sided material, kind bit 0x4: write_object; a back copy doubled the
            // models and, with a stage's props, ran the game out of memory)
            if (back_copies()) {
                OutTri back = o;
                std::swap(back.v[1], back.v[2]);
                for (auto& vv : back.v)
                    for (float& c : vv.nrm) c = -c;
                per[part].push_back(back);
            }
            per[part].push_back(std::move(o));
            }
        for (size_t i = 0; i < parts.size(); ++i) {
            const uint32_t obj = parts[i].obj;
            if ((obj >> 16) != setid || (obj & 0xffff) >= n || fresh.count(obj & 0xffff)) continue;
            if (per[i].empty()) {  // nothing of the Wii model there: an empty part, not the arcade one
                OutTri none{0, 0, {}};
                for (auto& v : none.v) v = OutVtx{{0, 0, 0}, {0, 1, 0}, {0, 0}, std::vector<float>(bones[i].size(), 0.0f)};
                for (auto& v : none.v) v.sw[0] = 1.0f;
                per[i].push_back(none);
            }
            fresh[obj & 0xffff] = write_object(per[i], int(bones[i].size()), texmap, t);
        }
    }
    // Arcade objects the Ninja models already include: Havoc flying the helicopter (hav_gv_heli) -- Ninja mode's kite
    // that takes the helicopter's place has the samurai Havoc strapped on (else a small soldier rides along beside
    // him). (Paradise mode keeps a helicopter, its pilot too.)
    for (uint32_t i = 0; i < n; ++i)
        if (g_mode == "ninja" && !fresh.count(i) && std::string(spec.name) == "havoc" && obj_name(i) == "hav_gv_heli") {
            OutTri none{0, 0, {}};
            for (auto& v : none.v) v = OutVtx{{0, 0, 0}, {0, 1, 0}, {0, 0}, {}};
            fresh[i] = write_object({none}, 1, {}, t);
            if (std::getenv("GSQUAD_TRACE_NINJA")) std::fprintf(stderr, "[ninja] emptied arcade object %s %u %s\n", spec.name, i, obj_name(i).c_str());
        }
    // The set: converted objects, the others as they were, then the names.
    Bytes out;
    for (uint32_t v : {0u, n, 0x10u, 0u}) put32(out, v);
    out.resize(0x10 + 4 * size_t(n));
    for (uint32_t i = 0; i < n; ++i) {
        set32(out, 0x10 + 4 * size_t(i), uint32_t(out.size()));
        if (const auto f = fresh.find(i); f != fresh.end()) out.insert(out.end(), f->second.begin(), f->second.end());
        else {
            const View o = objv(i);
            out.insert(out.end(), o.p, o.p + o.n);
            if (std::getenv("GSQUAD_TRACE_NINJA")) std::fprintf(stderr, "[ninja] kept arcade object %s %u %s\n", spec.name, i, obj_name(i).c_str());
        }
        align(out, 4);
    }
    std::vector<uint32_t> noffs;
    for (uint32_t i = 0; i < n; ++i) {
        noffs.push_back(uint32_t(out.size()));
        size_t s = ov.le32(offs[n] + 4 * size_t(i));
        do out.push_back(ov.u8(s)); while (ov.u8(s++));
    }
    align(out, 4);
    set32(out, 0xc, uint32_t(out.size()));
    for (uint32_t v : noffs) put32(out, v);
    std::set<uint32_t> drop = material_textures(orig);
    for (uint32_t t : material_textures(out)) drop.erase(t);
    const Bytes tp = write_texpack(texs, origtex, setid, drop);
    for (const auto& [name, data] : {std::pair<const std::string*, const Bytes*>{&out_mdl, &out}, std::pair<const std::string*, const Bytes*>{&out_tex, &tp}}) {
        std::ofstream f(dir / *name, std::ios::binary);
        f.write(reinterpret_cast<const char*>(data->data()), std::streamsize(data->size()));
        if (!f) throw Bad("can't write " + *name);
    }
}

// ---- stage props and the common objects (oso / common / effect sets) ---------------------------------
// The Wii Ninja mode's props: dolls for the breakable bottles, boxes, cups and lights, a kite in place of the
// mission 1 helicopter, toads for the jet skis, painted boats... Each arcade object is one node's mesh of a Wii model
// in that node's space (the arcade's prop tables pick and move them); which one is found by comparing every arcade
// object's bounds with the NORMAL Wii model's node meshes (the same geometry). A Ninja model built on the same
// nodes gives each object its own node's mesh; one built differently (the dolls, the kite) is put whole in place of
// the intact object (and its "after" mesh in place of the arcade's), its other objects left empty.

// GameCube RGBA8 (4x4 tiles: 16 AR pairs, then 16 GB pairs, big-endian) -> A8R8G8B8 swizzled.
Bytes rgba8_to_argb(int w, int h, View src, bool& alpha) {
    Bytes dst(size_t(w) * size_t(h) * 4);
    auto morton = [](uint32_t x, uint32_t y, uint32_t w2, uint32_t h2) {
        uint32_t r = 0, bit = 0;
        for (uint32_t m = 1; m < w2 || m < h2; m <<= 1) {
            if (m < w2) r |= (x & m ? 1u : 0u) << bit++;
            if (m < h2) r |= (y & m ? 1u : 0u) << bit++;
        }
        return r;
    };
    alpha = false;
    size_t p = 0;
    for (int ty = 0; ty < h; ty += 4)
        for (int tx = 0; tx < w; tx += 4, p += 64)
            for (int i = 0; i < 16; ++i) {
                const uint8_t a = src.u8(p + 2 * size_t(i)), r = src.u8(p + 2 * size_t(i) + 1);
                const uint8_t g = src.u8(p + 32 + 2 * size_t(i)), b = src.u8(p + 32 + 2 * size_t(i) + 1);
                if (a < 255) alpha = true;
                const uint32_t px = uint32_t(tx + (i & 3)), py = uint32_t(ty + (i >> 2));
                if (px >= uint32_t(w) || py >= uint32_t(h)) continue;
                uint8_t* o = dst.data() + size_t(morton(px, py, uint32_t(w), uint32_t(h))) * 4;
                o[0] = b, o[1] = g, o[2] = r, o[3] = a;
            }
    return dst;
}

// Wii texture files, converted when first used (pack index = base + order made).
struct TexBank {
    std::deque<Bytes> files;
    std::map<std::string, View> tset;
    std::vector<Tex> texs;
    std::map<std::string, int> idx;
    int base = 0;
    void add(const fs::path& p) {
        try {
            files.push_back(read_file(p));
        } catch (const std::exception&) {
            return;  // (a fallback set the import doesn't have)
        }
        const Bytes& d = files.back();
        for (const auto& [unused, v] : set_entries(d)) {
            std::string name;
            for (size_t k = 4; k < 0x24 && v.u8(k); ++k) name += char(v.u8(k));
            tset.emplace(name, v);  // (the first set listed wins)
        }
    }
    int get(std::string key) {
        if (key.size() > 4 && key.compare(key.size() - 4, 4, ".gvr") == 0) key.resize(key.size() - 4);
        if (const auto f = idx.find(key); f != idx.end()) return f->second;
        const auto it = tset.find(key);
        if (it == tset.end()) return -1;
        const View e = it->second;
        size_t g = 0;
        while (g + 16 <= e.n && std::memcmp(e.p + g, "GVRT", 4)) g += 4;
        if (g + 16 > e.n) return idx[key] = -1;
        const int fmt = e.u8(g + 11), w = e.be16(g + 12), h = e.be16(g + 14);
        if (w < 4 || h < 4 || w > 1024 || h > 1024 || (w & (w - 1)) || (h & (h - 1))) return idx[key] = -1;
        bool a = false;
        if (fmt == 0xe && w >= 8 && h >= 8) {
            Bytes px = cmpr_to_dxt1(w, h, e.sub(g + 16, size_t(w) * size_t(h) / 2));
            a = has_alpha(px);
            texs.push_back({key, w, h, std::move(px), a});
        } else if (fmt == 5) {
            Bytes px = rgb5a3_to_argb(w, h, e.sub(g + 16, size_t(w) * size_t(h) * 2), a);
            if (a) bleed_clear(px, w, h);
            texs.push_back({key, w, h, std::move(px), a, 0x06});
        } else if (fmt == 6) {
            Bytes px = rgba8_to_argb(w, h, e.sub(g + 16, size_t(w) * size_t(h) * 4), a);
            if (a) bleed_clear(px, w, h);
            texs.push_back({key, w, h, std::move(px), a, 0x06});
        } else {
            if (std::getenv("GSQUAD_TRACE_NINJA")) std::fprintf(stderr, "[ninja] texture %s: format %d not converted\n", key.c_str(), fmt);
            return idx[key] = -1;
        }
        return idx[key] = base + int(texs.size()) - 1;
    }
    bool alpha(int i) const { return i >= base && size_t(i - base) < texs.size() && texs[size_t(i - base)].alpha; }
};

struct Box {
    float mn[3] = {1e30f, 1e30f, 1e30f}, mx[3] = {-1e30f, -1e30f, -1e30f};
    int n = 0;
    void add(const float* p) {
        for (int k = 0; k < 3; ++k) mn[k] = std::min(mn[k], p[k]), mx[k] = std::max(mx[k], p[k]);
        ++n;
    }
    bool near(const Box& o) const {
        if (!n || !o.n) return false;
        for (int k = 0; k < 3; ++k) {
            const float tol = 0.025f + 0.005f * std::max({std::fabs(mn[k]), std::fabs(mx[k])});
            if (std::fabs(mn[k] - o.mn[k]) > tol || std::fabs(mx[k] - o.mx[k]) > tol) return false;
        }
        return true;
    }
};

// p' = M p (row-major 4x4, translation in 3/7/11); normals by the 3x3 part.
void xform(const std::array<float, 16>& m, const float* p, float* o) {
    for (int r = 0; r < 3; ++r) o[r] = m[size_t(r * 4)] * p[0] + m[size_t(r * 4 + 1)] * p[1] + m[size_t(r * 4 + 2)] * p[2] + m[size_t(r * 4 + 3)];
}
void xform_n(const std::array<float, 16>& m, const float* p, float* o) {
    for (int r = 0; r < 3; ++r) o[r] = m[size_t(r * 4)] * p[0] + m[size_t(r * 4 + 1)] * p[1] + m[size_t(r * 4 + 2)] * p[2];
}

// An arcade object set file (objects + their names) as read.
struct ArcSet {
    Bytes data;
    View v;
    uint32_t n = 0;
    std::vector<uint32_t> offs;
    explicit ArcSet(Bytes d) : data(std::move(d)), v{data.data(), data.size()} {
        n = v.le32(4);
        if (n == 0 || n > 4096) throw Bad("unexpected arcade file");
        offs.resize(n + 1);
        for (uint32_t i = 0; i < n; ++i) offs[i] = v.le32(0x10 + 4 * i);
        offs[n] = v.le32(0xc);
        for (uint32_t i = 0; i < n; ++i)
            if (offs[i] > offs[i + 1]) throw Bad("unexpected arcade file");
    }
    View obj(uint32_t i) const { return v.sub(offs[i], offs[i + 1] - offs[i]); }
    std::string name(uint32_t i) const {
        std::string nm;
        for (size_t s = v.le32(offs[n] + 4 * size_t(i)); v.u8(s); ++s) nm += char(v.u8(s));
        return nm;
    }
    Box box(uint32_t i) const {
        Box b;
        const View o = obj(i);
        // (all its vertex buffers: header word 9 = their count, 0x2c-byte entries -- a boat's hull is in its second)
        const uint32_t s6 = o.le32(0x18), nvb = std::clamp<uint32_t>(o.le32(0x24), 1, 16);
        for (uint32_t e = s6; e < s6 + 0x2c * nvb; e += 0x2c) {
            const uint32_t voff = o.le32(e + 8), vbs = o.le32(e + 28), stride = o.le32(e + 36);
            if (stride < 12) continue;
            for (uint32_t q = 0; q + stride <= vbs; q += stride) {
                float p[3];
                for (int k = 0; k < 3; ++k) {
                    const uint32_t x = o.le32(voff + q + 4 * uint32_t(k));
                    std::memcpy(&p[k], &x, 4);
                }
                b.add(p);
            }
        }
        return b;
    }
    // The set again: `fresh` objects in place of theirs, the others as they were, then the names.
    Bytes rebuild(const std::map<uint32_t, Bytes>& fresh) const {
        Bytes out;
        for (uint32_t x : {0u, n, 0x10u, 0u}) put32(out, x);
        out.resize(0x10 + 4 * size_t(n));
        for (uint32_t i = 0; i < n; ++i) {
            set32(out, 0x10 + 4 * size_t(i), uint32_t(out.size()));
            if (const auto f = fresh.find(i); f != fresh.end()) out.insert(out.end(), f->second.begin(), f->second.end());
            else {
                const View o = obj(i);
                out.insert(out.end(), o.p, o.p + o.n);
            }
            align(out, 4);
        }
        std::vector<uint32_t> noffs;
        for (uint32_t i = 0; i < n; ++i) {
            noffs.push_back(uint32_t(out.size()));
            size_t s = v.le32(offs[n] + 4 * size_t(i));
            do out.push_back(v.u8(s)); while (v.u8(s++));
        }
        align(out, 4);
        set32(out, 0xc, uint32_t(out.size()));
        for (uint32_t x : noffs) put32(out, x);
        return out;
    }
};

// A decal stage (Mat::decal) as triangles of its own: the face (already in the arcade object's space, wound for
// it) with the second uv set, clipped to the decal's square (the Wii clamps it: else it repeats all over), lifted a
// hair off the face along its normal (drawn after it, no z-fighting), see-through pass, material key 1000 + mat.
void decal(const OutTri& face, const Tri& t, std::vector<OutTri>& out) {
    std::vector<OutVtx> poly(face.v, face.v + 3);
    const float* uv1[3] = {t.v[0].uv1, t.v[2].uv1, t.v[1].uv1};  // (face has v1/v2 swapped)
    for (int c = 0; c < 3; ++c) poly[size_t(c)].uv[0] = uv1[c][0], poly[size_t(c)].uv[1] = uv1[c][1];
    auto lerp = [](const OutVtx& a, const OutVtx& b, float f) {
        OutVtx r = a;
        for (int k = 0; k < 3; ++k) r.pos[k] = a.pos[k] + (b.pos[k] - a.pos[k]) * f, r.nrm[k] = a.nrm[k] + (b.nrm[k] - a.nrm[k]) * f;
        for (int k = 0; k < 2; ++k) r.uv[k] = a.uv[k] + (b.uv[k] - a.uv[k]) * f;
        for (size_t k = 0; k < r.sw.size() && k < b.sw.size(); ++k) r.sw[k] = a.sw[k] + (b.sw[k] - a.sw[k]) * f;
        return r;
    };
    for (int axis = 0; axis < 2; ++axis)
        for (float side : {0.0f, 1.0f}) {
            auto in = [&](const OutVtx& v) { return side == 0 ? v.uv[axis] >= 0 : v.uv[axis] <= 1; };
            std::vector<OutVtx> next;
            for (size_t i = 0; i < poly.size(); ++i) {
                const OutVtx& a = poly[i];
                const OutVtx& b = poly[(i + 1) % poly.size()];
                if (in(a)) next.push_back(a);
                if (in(a) != in(b)) next.push_back(lerp(a, b, (side - a.uv[axis]) / (b.uv[axis] - a.uv[axis])));
            }
            poly = std::move(next);
            if (poly.size() < 3) return;
        }
    for (OutVtx& v : poly) {
        const float n = std::sqrt(v.nrm[0] * v.nrm[0] + v.nrm[1] * v.nrm[1] + v.nrm[2] * v.nrm[2]);
        if (n > 1e-6f) for (int k = 0; k < 3; ++k) v.pos[k] += v.nrm[k] / n * 0.004f;
    }
    for (size_t i = 1; i + 1 < poly.size(); ++i) {
        OutTri d{1, 1000 + t.mat, {poly[0], poly[i], poly[i + 1]}};
        out.push_back(d);
    }
}

struct PropJob { const char* arcade; std::vector<const char*> wii; uint32_t setid; };
const std::vector<PropJob>& prop_jobs() {
    static const std::vector<PropJob> j = {
        {"oso_common", {"oso_common"}, 60},
        {"oso_stage1", {"oso_stage1"}, 61},
        {"oso_stage1d", {"oso_stage1d"}, 62},
        {"oso_stage1n", {"oso_stage1n"}, 63},
        {"oso_stage2", {"oso_stage2"}, 56},
        {"oso_stage3", {"oso_stage3_f", "oso_stage3_l"}, 57},
        {"oso_stage3d", {"oso_stage3d_f", "oso_stage3d_l"}, 58},
        {"oso_stage3e", {"oso_stage3e_f", "oso_stage3e_l"}, 59},
        {"oso_stage3n", {"oso_stage3n_f", "oso_stage3n_l"}, 55},
        {"common", {"common"}, 54},
        {"effect", {"effect"}, 53},
    };
    return j;
}

// One arcade set (mdl_<arcade>.bin + tex_<arcade>.bin) from its Wii sets; false when nothing in it changes.
bool convert_props(const fs::path& wii, const fs::path& media, const fs::path& dir, const PropJob& job) {
    const bool trace = std::getenv("GSQUAD_TRACE_NINJA") != nullptr;
    const std::string mdl = std::string("mdl_") + job.arcade + ".bin", tex = std::string("tex_") + job.arcade + ".bin";
    const ArcSet arc(read_file(media / mdl));
    const Bytes origtex = read_file(media / tex);
    TexBank bank;
    bank.base = int(View{origtex.data(), origtex.size()}.le32(4));
    for (const char* w : job.wii) bank.add(wii / "tex" / g_mode / (std::string("texset_") + w + ".gts"));
    for (const char* w : {"oso_common", "common", "effect"}) bank.add(wii / "tex" / g_mode / (std::string("texset_") + w + ".gts"));
    // Material templates: the set's first plain opaque (0x5400) and see-through (0x5401) materials.
    std::array<uint32_t, 22> opaque{}, transl{};
    bool have_o = false, have_t = false;
    for (uint32_t i = 0; i < arc.n && !(have_o && have_t); ++i) {
        const View o = arc.obj(i);
        const uint32_t m0 = o.le32(0x1c), m1 = o.le32(0x20);
        for (uint32_t m = m0; m + 88 <= m1; m += 88) {
            const uint32_t kind = o.le32(m + 4);
            auto& dst = kind == 0x5400 ? opaque : transl;
            bool& have = kind == 0x5400 ? have_o : have_t;
            if ((kind != 0x5400 && kind != 0x5401) || have) continue;
            for (int k = 0; k < 22; ++k) dst[size_t(k)] = o.le32(m + 4 * uint32_t(k));
            have = true;
        }
    }
    if (!have_o) throw Bad("unexpected arcade file");
    if (!have_t) transl = opaque;
    // An object of a material that isn't a plain one (0x54xx): effect planes drawn added on (0x12xx, 0x14xx).
    auto special = [&](uint32_t o) {
        const View ao = arc.obj(o);
        return ao.le32(0x1c) + 88 <= ao.le32(0x20) && (ao.le32(ao.le32(0x1c) + 4) & 0xff00) != 0x5400;
    };
    // A plain-kind object drawn blended (blend bit 0x1000000 in its stage 0 state): the boats' wake and splash --
    // with a plain material they made grey flickering patches on the river.
    auto blended = [&](uint32_t o) {
        const View ao = arc.obj(o);
        return ao.le32(0x1c) + 88 <= ao.le32(0x20) && (ao.le32(ao.le32(0x1c) + 8) & 0x1000000) != 0;
    };
    // The river's water (kind bit 0x100000: bump map, wave, reflection in three stages): a plain material makes it a
    // flat painted surface. It keeps the arcade object; only a stage whose texture the mode has its own of (Paradise's
    // SI_JUNG_WAVE_Y -> si_jung_wave_y_p) takes that one.
    auto bump_water = [&](uint32_t o) {
        const View ao = arc.obj(o);
        return ao.le32(0x1c) + 88 <= ao.le32(0x20) && (ao.le32(ao.le32(0x1c) + 4) & 0x100000) != 0;
    };
    std::vector<std::string> arc_tex;  // (the arcade pack's texture names, lower case)
    {
        const View tv{origtex.data(), origtex.size()};
        const uint32_t nms = tv.le32(0x14);
        for (uint32_t i = 0; i < uint32_t(bank.base); ++i) {
            std::string s;
            for (size_t q = nms + tv.le32(nms + 4 * i); tv.u8(q); ++q) s += char(std::tolower(tv.u8(q)));
            arc_tex.push_back(s);
        }
    }
    // The mode's water texture has no soft alpha (Wii CMPR); the arcade's (DXT5) see-through comes from its alpha:
    // a DXT5 of the mode's colours (Paradise: clear turquoise) and the arcade texture's alpha blocks.
    std::map<std::string, int> water_made;
    auto water_texture = [&](uint32_t ti, const std::string& wii_name) -> int {
        const int b = bank.get(wii_name);
        if (b < 0) return -1;
        if (const auto f = water_made.find(wii_name); f != water_made.end()) return f->second;
        const Tex& t = bank.texs[size_t(b - bank.base)];
        const View tv{origtex.data(), origtex.size()};
        const uint32_t xpr = tv.le32(8), ohdr = tv.le32(xpr + 8), e = xpr + 12 + 20 * ti;
        const uint32_t fmt = tv.le32(e + 12), aw = 1u << ((fmt >> 20) & 15), ah = 1u << ((fmt >> 24) & 15);
        if (((fmt >> 8) & 0xff) != 0x0f || t.cfmt != 0x0c || int(aw) != t.w || int(ah) != t.h) return water_made[wii_name] = b;
        const View src = tv.sub(xpr + ohdr + tv.le32(e + 4), size_t(aw) * ah);
        Tex nt{wii_name + "_a", t.w, t.h, Bytes(size_t(aw) * ah), true, 0x0f};
        for (size_t k = 0; k < size_t(aw) * ah / 16; ++k) {
            uint8_t* d = nt.px.data() + 16 * k;
            std::memcpy(d, src.p + 16 * k, 8);              // (the arcade's alpha block)
            std::memcpy(d + 8, t.px.data() + 8 * k, 8);     // (the mode's colour block)
            const uint16_t c0 = uint16_t(d[8] | d[9] << 8), c1 = uint16_t(d[10] | d[11] << 8);
            if (c0 <= c1) {  // (a 3-colour block: DXT5 colours are always 4: swap the ends, index 3 (black) -> the middle)
                std::swap(d[8], d[10]), std::swap(d[9], d[11]);
                for (int q = 12; q < 16; ++q) {
                    uint8_t r = 0;
                    for (int sh = 0; sh < 8; sh += 2) {
                        const int i = (d[q] >> sh) & 3;
                        r |= uint8_t((i == 0 ? 1 : i == 1 ? 0 : 2) << sh);
                    }
                    d[q] = r;
                }
            }
        }
        bank.texs.push_back(std::move(nt));
        return water_made[wii_name] = bank.base + int(bank.texs.size()) - 1;
    };
    std::vector<Box> boxes(arc.n);
    for (uint32_t i = 0; i < arc.n; ++i) boxes[i] = arc.box(i);

    struct Pair { std::string name, nname; std::unique_ptr<NN> normal, ninja; std::vector<std::array<int, 3>> objs; };  // (object, normal matrix, its vertex list or -1: the node's)
    std::vector<Pair> pairs;
    std::deque<Bytes> keep;
    for (const char* w : job.wii) {
        const std::string g = std::string("objset_") + w + ".gos";
        keep.push_back(read_file(wii / "mdl" / g));
        const auto ne = set_entries(keep.back());
        keep.push_back(read_file(wii / "mdl" / g_mode / g));
        const auto je = set_entries(keep.back());
        auto name_of = [](const View& e) { std::string s; for (size_t k = 0; k < 0x40 && e.u8(k); ++k) s += char(e.u8(k)); return s; };
        std::set<std::string> jnames;
        for (const auto& [unused, e] : je) jnames.insert(name_of(e));
        std::map<std::string, size_t> nidx;
        for (size_t i = 0; i < ne.size(); ++i) nidx[name_of(ne[i].second)] = i;
        std::map<std::string, size_t> jidx;
        for (size_t i = 0; i < je.size(); ++i) jidx[name_of(je[i].second)] = i;
        for (size_t i = 0; i < je.size(); ++i) {
            View jv = je[i].second;
            const std::string nm = name_of(jv);
            // The Wii draws the enemies' boats as its enemy variant of the model (BOAT_A__ENE_C: Ninja's has lanterns,
            // a sail and flags; the plain BOAT_A stays a metal boat there), built as the plain one: the arcade's
            // boat_a objects (the enemies') take that variant.
            if (const auto f = jidx.find(nm + "__ENE_C"); f != jidx.end() && nm.find("__") == std::string::npos) jv = je[f->second].second;
            size_t k = SIZE_MAX;
            if (const auto f = nidx.find(nm); f != nidx.end()) k = f->second;
            else if (i < ne.size() && !jnames.count(name_of(ne[i].second))) k = i;  // (renamed: matrix_dangan -> ninja_star)
            if (k == SIZE_MAX) continue;
            const View nv = ne[k].second;
            if (nv.n == jv.n && !std::memcmp(nv.p, jv.p, nv.n)) continue;  // (the same in both)
            try {
                Pair p{nm, name_of(nv), std::make_unique<NN>(nv.sub(0x40, nv.n - 0x40)), std::make_unique<NN>(jv.sub(0x40, jv.n - 0x40)), {}};
                // The normal model's node meshes (in their nodes' space) -> the arcade objects of the same bounds.
                const auto nodes = p.normal->node_list();
                std::map<int, const std::array<float, 16>*> inv;
                for (const auto& nd : nodes) if (nd.mtx >= 0) inv[nd.mtx] = &nd.inv;
                // (by node, and by single mesh: an arcade object can hold one of a node's meshes)
                std::map<int, Box> mb;
                std::map<int, std::pair<int, Box>> sb;
                for (const Tri& t : p.normal->triangles()) {
                    const int m = t.v[0].w.empty() ? -1 : t.v[0].w[0].first;
                    if (!inv.count(m)) continue;
                    for (const Vtx& vx : t.v) {
                        float q[3];
                        xform(*inv[m], vx.pos, q);
                        mb[m].add(q);
                        sb[t.mesh].first = m;
                        sb[t.mesh].second.add(q);
                    }
                }
                if (const char* tb = std::getenv("GSQUAD_TRACE_NINJA_BOX"); tb && nm == tb) {
                    for (const auto& [m, b] : mb) std::fprintf(stderr, "[ninja] box %s matrix %d: %g %g %g .. %g %g %g (%d)\n", nm.c_str(), m, b.mn[0], b.mn[1], b.mn[2], b.mx[0], b.mx[1], b.mx[2], b.n);
                    for (const auto& [id, mbx] : sb) std::fprintf(stderr, "[ninja] box %s mesh %d matrix %d: %g %g %g .. %g %g %g (%d)\n", nm.c_str(), id, mbx.first, mbx.second.mn[0], mbx.second.mn[1], mbx.second.mn[2], mbx.second.mx[0], mbx.second.mx[1], mbx.second.mx[2], mbx.second.n);
                }
                if (const char* tb = std::getenv("GSQUAD_TRACE_NINJA_BOX"); tb && nm == tb)
                    for (uint32_t o = 0; o < arc.n; ++o)
                        if (strncasecmp(arc.name(o).c_str(), nm.c_str(), nm.size()) == 0)
                            std::fprintf(stderr, "[ninja] box %s arcade %u %s: %g %g %g .. %g %g %g (%d)\n", nm.c_str(), o, arc.name(o).c_str(), boxes[o].mn[0], boxes[o].mn[1],
                                         boxes[o].mn[2], boxes[o].mx[0], boxes[o].mx[1], boxes[o].mx[2], boxes[o].n);
                for (uint32_t o = 0; o < arc.n; ++o) {
                    int hit = -1, vl = -1;
                    for (const auto& [m, b] : mb) if (hit < 0 && b.near(boxes[o])) hit = m;
                    for (const auto& [id, mbx] : sb) if (hit < 0 && mbx.second.near(boxes[o])) hit = mbx.first, vl = id;
                    if (hit >= 0) p.objs.push_back({int(o), hit, vl});
                }
                if (p.objs.empty() && trace) std::fprintf(stderr, "[ninja] %s %s: no arcade object matched by shape\n", job.arcade, nm.c_str());
                pairs.push_back(std::move(p));  // (one can still have an object of its name)
            } catch (const std::exception& e) {
                if (trace) std::fprintf(stderr, "[ninja] %s %s: %s\n", job.arcade, nm.c_str(), e.what());
            }
        }
    }
    if (pairs.empty()) return false;
    // Models matching more objects first (a whole prop before its loose parts' entries). An object goes to the model
    // it is named after (applebox_r_* <- APPLEBOX_R: shapes can be alike), then to the first other one matching it.
    std::stable_sort(pairs.begin(), pairs.end(), [](const Pair& a, const Pair& b) { return a.objs.size() > b.objs.size(); });
    auto lower = [](std::string x) { for (char& c : x) c = char(std::tolower(uint8_t(c))); return x; };
    // How well an object's name fits a model's: the whole model name as its start (applebox_r_after <- APPLEBOX_R)
    // = its length + 1000, else the shared start when 7 letters or more (jetski_dyn_body <- JETSKI_BREAK__A), else 0.
    auto fit1 = [&](uint32_t o, const std::string& prop) -> size_t {
        const std::string nm = lower(arc.name(o)), pn = lower(prop);
        if (nm == pn || nm.rfind(pn + "_", 0) == 0) return pn.size() + 1000;
        size_t k = 0;
        while (k < nm.size() && k < pn.size() && nm[k] == pn[k]) ++k;
        // (a broken model's for a broken object, an intact one's for an intact one: egg_heri_dyn_body <- EGG_HERI__A)
        const bool b1 = nm.find("break") != std::string::npos, b2 = pn.find("break") != std::string::npos;
        return k >= 7 ? 2 * k + (b1 == b2 ? 1 : 0) : 0;
    };
    auto fit = [&](uint32_t o, const Pair& p) { return std::max(fit1(o, p.name), fit1(o, p.nname)); };
    auto named_after = [&](uint32_t o, const std::string& prop) { return fit1(o, prop) >= 1000; };
    // Each object's model: the best name fit among the models whose shape matched it (else it stays the arcade's: a
    // plain quad or box matches many unrelated objects), and for a model built differently its intact objects by name.
    std::map<uint32_t, size_t> owner;
    for (size_t i = 0; i < pairs.size(); ++i)
        for (const auto& [oi, m, vl] : pairs[i].objs) {
            const uint32_t o = uint32_t(oi);
            const size_t f = fit(o, pairs[i]);
            if (f && (!owner.count(o) || f > fit(o, pairs[owner[o]]))) owner[o] = i;
        }
    std::map<uint32_t, Bytes> fresh;
    for (int pass = 0; pass < 1; ++pass)
        for (const Pair& p : pairs) try {
        const size_t pi = size_t(&p - pairs.data());
        const NN& jn = *p.ninja;
        const auto nn_nodes = p.normal->node_list(), jn_nodes = jn.node_list();
        bool same = nn_nodes.size() == jn_nodes.size();
        for (size_t i = 0; same && i < nn_nodes.size(); ++i)
            same = nn_nodes[i].mtx == jn_nodes[i].mtx && nn_nodes[i].parent == jn_nodes[i].parent;
        std::map<int, const std::array<float, 16>*> ninv, jinv;
        for (const auto& nd : nn_nodes) if (nd.mtx >= 0) ninv[nd.mtx] = &nd.inv;
        for (const auto& nd : jn_nodes) if (nd.mtx >= 0) jinv[nd.mtx] = &nd.inv;
        if (const char* tb = std::getenv("GSQUAD_TRACE_NINJA_BOX"); tb && p.name == tb) {  // (its Ninja model: triangles by matrix / mesh)
            std::map<std::pair<int, int>, int> cnt;
            for (const Tri& t : jn.triangles()) ++cnt[{t.v[0].w.empty() ? -1 : t.v[0].w[0].first, t.mesh}];
            for (const auto& [k, c] : cnt) std::fprintf(stderr, "[ninja] box %s %s: matrix %d mesh %d: %d triangles\n", tb, g_mode.c_str(), k.first, k.second, c);
            const auto tn = jn.tex_names();
            const auto tm = jn.materials();
            std::map<std::string, int> bytex;
            for (const Tri& t : jn.triangles()) {
                const int d = t.mat >= 0 && size_t(t.mat) < tm.size() ? tm[size_t(t.mat)].diffuse : -1;
                ++bytex[d >= 0 && size_t(d) < tn.size() ? tn[size_t(d)] : std::string(t.uv ? "-" : "(no uv)")];
            }
            for (const auto& [n, c] : bytex) std::fprintf(stderr, "[ninja] box %s texture %s: %d triangles\n", tb, n.c_str(), c);
            std::fprintf(stderr, "[ninja] box %s same %d nodes %zu/%zu\n", tb, int(same), nn_nodes.size(), jn_nodes.size());
        }
        auto is_after = [&](uint32_t o) { return arc.name(o).find("after") != std::string::npos; };
        // This model's objects: the ones matched, and (a differently built model) its intact ones by name
        // (<prop>_before*: a matrix 0 object, model space) even when their shape didn't match.
        std::vector<std::array<int, 3>> objs = p.objs;
        // (an object named as the model, its shape changed: mine, matrix_dangan <- ninja_star)
        for (uint32_t o = 0; o < arc.n; ++o) {
            const std::string an = lower(arc.name(o));
            if ((an == lower(p.name) || an == lower(p.nname)) && !owner.count(o) &&
                std::none_of(objs.begin(), objs.end(), [&](auto& e) { return e[0] == int(o); }))
                objs.push_back({int(o), p.objs.empty() && jinv.size() > 1 ? -2 : 0, -1}), owner[o] = pi;  // (-2: a model of parts, none matched by shape -> all of it)
        }
        if (!same)
            for (uint32_t o = 0; o < arc.n; ++o)
                if ((named_after(o, p.name) || named_after(o, p.nname)) && lower(arc.name(o)).find("_before") != std::string::npos &&
                    (!owner.count(o) || owner[o] == pi) &&
                    std::none_of(objs.begin(), objs.end(), [&](auto& e) { return e[0] == int(o); }))
                    objs.push_back({int(o), 0, -1});
        // A differently built model's "after" mesh: its last matrix node straight under the root.
        int jafter = -1;
        for (const auto& nd : jn_nodes) if (nd.parent == 0 && nd.mtx > 0) jafter = nd.mtx;
        bool any_after = false;
        for (const auto& e : objs) any_after = any_after || is_after(uint32_t(e[0]));
        if (!any_after) jafter = -1;
        // ... and where the whole of it goes: the intact object ("before"), else the body, else the biggest.
        uint32_t main = UINT32_MAX;
        auto rank = [&](uint32_t o) {
            const std::string nm = lower(arc.name(o));
            return (fit(o, p) >= 1000 ? 4 : 0) + (nm.find("before") != std::string::npos ? 2 : nm.find("body") != std::string::npos ? 1 : 0);
        };
        for (const auto& e : objs) {
            const uint32_t o = uint32_t(e[0]);
            if (!is_after(o) && rank(o) > 0 && (!owner.count(o) || owner[o] == pi) && (main == UINT32_MAX || rank(o) > rank(main) || (rank(o) == rank(main) && boxes[o].n > boxes[main].n))) main = o;
        }
        const auto names = jn.tex_names();
        const auto mats = jn.materials();
        std::map<int, std::pair<int, int>> texmap;
        for (size_t i = 0; i < mats.size(); ++i) {
            const int d = mats[i].diffuse >= 0 && size_t(mats[i].diffuse) < names.size() ? bank.get(names[size_t(mats[i].diffuse)]) : -1;
            if (d < 0 && trace)
                std::fprintf(stderr, "[ninja] %s %s: texture %s not found\n", job.arcade, p.name.c_str(),
                             mats[i].diffuse >= 0 && size_t(mats[i].diffuse) < names.size() ? names[size_t(mats[i].diffuse)].c_str() : "-");
            texmap[int(i)] = {d >= 0 ? d : 0, -1};
            if (mats[i].decal >= 0 && size_t(mats[i].decal) < names.size())  // (the decal stage: its own triangles, key 1000 + material)
                if (const int dt = bank.get(names[size_t(mats[i].decal)]); dt >= 0) {
                    texmap[1000 + int(i)] = {dt, -1};
                    if (trace) std::fprintf(stderr, "[ninja] %s %s: material %zu decal %s\n", job.arcade, p.name.c_str(), i, names[size_t(mats[i].decal)].c_str());
                }
        }
        const std::vector<Tri> tris = jn.triangles();
        static const std::array<float, 16> ident{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        // A differently built model's effect planes (the entrance door's blast sparks: Wii materials drawn added on,
        // flag 0x20000): the arcade's own effect objects (kind 0x12xx/0x14xx) stay as they were when the Wii model has
        // such planes, and those triangles stay out of the whole model (else drawn solid: a black square on the door).
        auto fx = [&](const Tri& t) { return t.mat >= 0 && size_t(t.mat) < mats.size() && (mats[size_t(t.mat)].flags & 0x20000); };
        const bool has_fx = std::any_of(tris.begin(), tris.end(), fx);  // (else the effect objects go: a doll for a lamp)
        for (const auto& [oi, m, vl] : objs) {
            const uint32_t o = uint32_t(oi);
            if (fresh.count(o) || (owner.count(o) ? owner[o] != pi : fit(o, p) < 1000)) continue;
            if (!same && special(o) && has_fx) {
                if (trace) std::fprintf(stderr, "[ninja] %s object %u %s kept (effect material)\n", job.arcade, o, arc.name(o).c_str());
                continue;
            }
            if (same && bump_water(o)) {
                const View ao = arc.obj(o);
                Bytes copy(ao.p, ao.p + ao.n);
                bool changed = false;
                for (uint32_t m = ao.le32(0x1c); m + 88 <= ao.le32(0x20); m += 88)
                    for (uint32_t w : {6u, 11u, 16u}) {
                        const uint32_t ti = ao.le32(m + 4 * w);
                        if (ti >= arc_tex.size()) continue;
                        for (const auto& tn : names) {  // (the mode's own: the arcade name + "_<suffix>")
                            std::string s = lower(tn);
                            if (s.size() > 4 && s.compare(s.size() - 4, 4, ".gvr") == 0) s.resize(s.size() - 4);
                            const std::string& a = arc_tex[ti];
                            if (s.size() <= a.size() + 1 || s.compare(0, a.size() + 1, a + "_") || s.find('_', a.size() + 1) != std::string::npos) continue;
                            if (const int b = water_texture(ti, s); b >= 0) {
                                set32(copy, m + 4 * w, uint32_t(b));
                                changed = true;
                                if (trace) std::fprintf(stderr, "[ninja] %s object %u %s: water texture %s -> %s\n", job.arcade, o, arc.name(o).c_str(), a.c_str(), s.c_str());
                            }
                            break;
                        }
                    }
                if (!changed && trace) std::fprintf(stderr, "[ninja] %s object %u %s kept (water)\n", job.arcade, o, arc.name(o).c_str());
                fresh[o] = std::move(copy);  // (as it was, or retextured; not rebuilt by another pair)
                continue;
            }
            std::vector<OutTri> out;
            auto put = [&](const Tri& t, const std::array<float, 16>& to_obj) {
                const auto tm = texmap.find(t.mat);
                OutTri a{tm != texmap.end() && bank.alpha(tm->second.first) ? 1 : 0, t.mat, {}};
                for (int c = 0; c < 3; ++c) {
                    xform(to_obj, t.v[c].pos, a.v[c].pos);
                    xform_n(to_obj, t.v[c].nrm, a.v[c].nrm);
                    std::memcpy(a.v[c].uv, t.v[c].uv, 8);
                }
                std::swap(a.v[1], a.v[2]);  // (the Wii's front faces wind the other way)
                if (t.uv1 && texmap.count(1000 + t.mat)) decal(a, t, out);
                if (back_copies()) {  // (both sides: the Wii draws them so; else the double-sided material does it)
                    OutTri back = a;
                    std::swap(back.v[1], back.v[2]);
                    for (auto& vv : back.v) for (float& c : vv.nrm) c = -c;
                    out.push_back(back);
                }
                out.push_back(a);
            };
            auto mtx_of = [](const Tri& t) { return t.v[0].w.empty() ? -1 : t.v[0].w[0].first; };
            const char* how = "empty";
            if (same && m == -2) {  // (the whole model in one arcade object, its shape changed: Paradise's mushroom mine)
                how = "whole, by name";
                for (const Tri& t : tris)
                    if (t.uv && !fx(t)) put(t, ident);
            } else if (same) {
                how = "node";
                if (jinv.count(m))
                    for (const Tri& t : tris)
                        if (t.uv && mtx_of(t) == m && (vl < 0 || t.mesh == vl)) put(t, *jinv[m]);
            } else if (is_after(o) && jafter >= 0 && jinv.count(jafter)) {
                how = "after";
                for (const Tri& t : tris)
                    if (t.uv && mtx_of(t) == jafter) put(t, *jinv[jafter]);
            } else if (o == main) {
                how = "whole";
                if (const char* tw = std::getenv("GSQUAD_TRACE_NINJA_WHOLE"); tw && p.name == tw) {  // (testing: its nodes)
                    std::map<std::pair<int, int>, Box> nb;
                    for (const Tri& t : tris)
                        if (t.uv) for (const auto& v : t.v) nb[{mtx_of(t), t.mat}].add(v.pos);
                    for (const auto& [k, b] : nb)
                        std::fprintf(stderr, "[ninja] whole %s matrix %d mat %d (%s): %g %g %g .. %g %g %g (%d)\n", tw, k.first, k.second,
                                     k.second >= 0 && size_t(k.second) < mats.size() && mats[size_t(k.second)].diffuse >= 0 &&
                                     size_t(mats[size_t(k.second)].diffuse) < names.size() ? names[size_t(mats[size_t(k.second)].diffuse)].c_str() : "-",
                                     b.mn[0], b.mn[1], b.mn[2], b.mx[0], b.mx[1], b.mx[2], b.n / 3);
                }
                for (const Tri& t : tris)
                    if (t.uv && mtx_of(t) >= 0 && mtx_of(t) != jafter && !fx(t)) put(t, ninv.count(m) ? *ninv[m] : ident);  // (model space -> the object's)
            }
            if (out.empty()) {  // nothing of the Wii model there: an empty object
                OutTri none{0, 0, {}};
                for (auto& vv : none.v) vv = OutVtx{{0, 0, 0}, {0, 1, 0}, {0, 0}, {}};
                out.push_back(none);
            }
            Templates t{opaque, transl, {}};
            const View ao = arc.obj(o);
            // A same-shaped object whose own material is no plain one (the item cube's glow planes: kind 0x1200,
            // drawn added on): it keeps that material, in the arcade object's pass (else black squares).
            if (same && (special(o) || blended(o))) {
                const uint32_t m0 = ao.le32(0x1c);
                {
                    for (int k = 0; k < 22; ++k) t.opaque[size_t(k)] = ao.le32(m0 + 4 * uint32_t(k));
                    t.transl = t.opaque;
                    const int pass = (ao.le32(ao.le32(0)) & 1) ? 0 : 1;
                    for (OutTri& tr : out) tr.pass = pass;
                }
            }
            const View l = ao.sub(ao.le32(0x20), 0x44);
            t.light.assign(l.p, l.p + 0x44);
            fresh[o] = write_object(out, 1, texmap, t);
            if (trace) std::fprintf(stderr, "[ninja] %s object %u %s <- %s matrix %d (%s, %zu triangles)\n", job.arcade, o, arc.name(o).c_str(), p.name.c_str(), m, how, out.size() / 2);
        }
        } catch (const std::exception& e) {
            if (trace) std::fprintf(stderr, "[ninja] %s %s: %s\n", job.arcade, p.name.c_str(), e.what());
        }
    // (The Wii modes' shots: hooks.cpp wii_weapon gives the crossbow's class the Wii's projectile entries -- Ninja's
    // shuriken flies matrix_dangan, converted into its ninja_star here; Paradise's water gun no object.)
    const Bytes outm = arc.rebuild(fresh);
    std::set<uint32_t> drop = material_textures(arc.data);
    for (uint32_t t : material_textures(outm)) drop.erase(t);
    if (!std::strcmp(job.arcade, "common") || !std::strcmp(job.arcade, "effect"))
        drop.clear();  // (the game's own code draws some of these: debris splinters)
    const Bytes tp = write_texpack(bank.texs, origtex, job.setid, drop);
    for (const auto& [name, data] : {std::pair<const std::string*, const Bytes*>{&mdl, &outm}, std::pair<const std::string*, const Bytes*>{&tex, &tp}}) {
        std::ofstream f(dir / *name, std::ios::binary);
        f.write(reinterpret_cast<const char*>(data->data()), std::streamsize(data->size()));
        if (!f) throw Bad("can't write " + *name);
    }
    return true;
}

// ---- the Training firing range ---------------------------------------------------------------------------
// The Wii's Shooting Match / Quick Hit room (mdl/objset_stage_training.gos entry "training_stage", its tr_* textures in
// tex/texset_stage_training.gts) appended to mission 1's stage set as one more object (mdl_stage1.bin, its textures
// to tex_stage1.bin): the game keeps its media files open from the start, so the room lives in the set all along and
// is drawn only while a range game runs (training.cpp: the scene list then holds it alone). The Wii's room has no
// normals: its lighting is baked into vertex colours (the arcade stage's vertex-lit kind, FVF 0x152), plus light pools
// drawn added on (material flag 0x20000).
uint32_t convert_range_impl(const fs::path& wii, const fs::path& media, const fs::path& dir) {
    const bool trace = std::getenv("GSQUAD_TRACE_NINJA") != nullptr;
    const ArcSet arc(read_file(media / "mdl_stage1.bin"));
    const Bytes origtex = read_file(media / "tex_stage1.bin");
    TexBank bank;
    bank.base = int(View{origtex.data(), origtex.size()}.le32(4));
    bank.add(wii / "tex" / "texset_stage_training.gts");
    const Bytes g = read_file(wii / "mdl" / "objset_stage_training.gos");
    const auto es = set_entries(g);
    const View* room = nullptr;
    for (const auto& [unused, e] : es) {
        std::string nm;
        for (size_t k = 0; k < 0x40 && e.u8(k); ++k) nm += char(e.u8(k));
        if (nm == "training_stage") room = &e;
    }
    if (!room) throw Bad("no training_stage in the Wii import");
    const NN nn(room->sub(0x40, room->n - 0x40));
    // Material templates: the stage set's first plain opaque (0x5400), see-through (0x5401) and added-on (0x1410 /
    // 0x5410 / 0x14xx) ones.
    std::array<uint32_t, 22> opaque{}, transl{}, added{};
    bool have_o = false, have_t = false, have_a = false;
    for (uint32_t i = 0; i < arc.n; ++i) {
        const View o = arc.obj(i);
        for (uint32_t m = o.le32(0x1c); m + 88 <= o.le32(0x20); m += 88) {
            const uint32_t kind = o.le32(m + 4);
            std::array<uint32_t, 22>* dst = kind == 0x5400 && !have_o ? &opaque : kind == 0x5401 && !have_t ? &transl : nullptr;
            if (!dst) continue;
            for (int k = 0; k < 22; ++k) (*dst)[size_t(k)] = o.le32(m + 4 * uint32_t(k));
            (kind == 0x5400 ? have_o : have_t) = true;
        }
    }
    if (!have_o) throw Bad("unexpected arcade file");
    if (!have_t) transl = opaque;
    // (the added-on kind: none in the stage set; mdl_common's effects 0x1410 with the blended bit 0x1000000 in word 2
    // = source alpha + destination (the Wii's material: blend SRCALPHA, DSTALPHA on an alpha-less frame buffer). Lit
    // like the room: its vertex colour and alpha count. (0x5410: an ordinary alpha blend.))
    {
        const ArcSet common(read_file(media / "mdl_common.bin"));
        constexpr uint32_t want_k = 0x1410, want_w = 0x01822400;
        for (uint32_t i = 0; i < common.n && !have_a; ++i) {
            const View o = common.obj(i);
            for (uint32_t m = o.le32(0x1c); m + 88 <= o.le32(0x20) && !have_a; m += 88)
                if (o.le32(m + 4) == want_k && o.le32(m + 8) == want_w) {
                    for (int k = 0; k < 22; ++k) added[size_t(k)] = o.le32(m + 4 * uint32_t(k));
                    have_a = true;
                }
        }
    }
    if (!have_a) throw Bad("unexpected arcade file");
    const auto names = nn.tex_names();
    const auto mats = nn.materials();
    std::map<int, std::pair<int, int>> texmap;
    for (size_t i = 0; i < mats.size(); ++i) {
        const int d = mats[i].diffuse >= 0 && size_t(mats[i].diffuse) < names.size() ? bank.get(names[size_t(mats[i].diffuse)]) : -1;
        if (d < 0 && trace) std::fprintf(stderr, "[range] material %zu: no texture\n", i);
        texmap[int(i)] = {d >= 0 ? d : 0, -1};
    }
    std::vector<OutTri> out;
    size_t skipped = 0;
    for (const Tri& t : nn.triangles()) {
        const auto tm = texmap.find(t.mat);
        const bool tex = t.uv && t.mat >= 0 && size_t(t.mat) < mats.size() && mats[size_t(t.mat)].diffuse >= 0;
        if (!tex) { ++skipped; continue; }  // (the untextured material: nothing to draw it with)
        // (passes: opaque; see-through (alpha-tested meshes, alpha textures); added on (word 0 bit 0x20000: tr_lightmap,
        // the lamps' light cones on the side walls)
        const bool add = mats[size_t(t.mat)].flags & 0x20000;
        // (and the lamps' glow fans just under the ceiling, flat at y 2.89: on the Wii no more than small specks; here
        // their overlapping layers add up to solid white discs -> left out)
        if (add && std::fabs(t.v[0].pos[1] - t.v[1].pos[1]) < 0.01f && std::fabs(t.v[0].pos[1] - t.v[2].pos[1]) < 0.01f &&
            t.v[0].pos[1] > 2.5f) continue;
        OutTri a{add ? 2 : t.sub == 0x101 && !(tm != texmap.end() && bank.alpha(tm->second.first)) ? 0 : 1, t.mat, {}};
        // (no normals: the face's, for the packed normal the format wants)
        float e1[3], e2[3], n[3];
        for (int k = 0; k < 3; ++k) e1[k] = t.v[1].pos[k] - t.v[0].pos[k], e2[k] = t.v[2].pos[k] - t.v[0].pos[k];
        n[0] = e1[1] * e2[2] - e1[2] * e2[1], n[1] = e1[2] * e2[0] - e1[0] * e2[2], n[2] = e1[0] * e2[1] - e1[1] * e2[0];
        for (int c = 0; c < 3; ++c) {
            std::memcpy(a.v[c].pos, t.v[c].pos, 12);
            std::memcpy(a.v[c].nrm, n, 12);
            std::memcpy(a.v[c].uv, t.v[c].uv, 8);
            const uint32_t rgba = t.v[c].col;  // (RGBA8 -> D3DCOLOR ARGB)
            a.v[c].col = (rgba & 0xFF) << 24 | rgba >> 8;
        }
        std::swap(a.v[1], a.v[2]);  // (the Wii's front faces wind the other way)
        out.push_back(a);
    }
    if (trace) {  // (per material: the mean baked vertex colour)
        std::map<int, std::array<double, 4>> m;
        for (const OutTri& o : out)
            for (const OutVtx& v : o.v) {
                auto& x = m[o.mat];
                x[0] += (v.col >> 16) & 0xFF, x[1] += (v.col >> 8) & 0xFF, x[2] += v.col & 0xFF, x[3] += 1;
            }
        for (const auto& [k, x] : m)
            std::fprintf(stderr, "[range] material %d (%s, pass %d): mean colour %.0f %.0f %.0f, %0.f vertices\n", k,
                         mats[size_t(k)].diffuse >= 0 ? names[size_t(mats[size_t(k)].diffuse)].c_str() : "-",
                         mats[size_t(k)].flags & 0x20000 ? 2 : 0, x[0] / x[3], x[1] / x[3], x[2] / x[3], x[3]);
    }
    if (out.empty()) throw Bad("empty training_stage");
    Templates tp{opaque, transl, added, {}};
    const View l0 = arc.obj(0).sub(arc.obj(0).le32(0x20), 0x44);
    tp.light.assign(l0.p, l0.p + 0x44);
    const Bytes obj = write_object(out, 1, texmap, tp, true);
    // The set with the room appended (object n), then the names (its own: "training_stage").
    Bytes outm;
    const uint32_t n = arc.n + 1;
    for (uint32_t x : {0u, n, 0x10u, 0u}) put32(outm, x);
    outm.resize(0x10 + 4 * size_t(n));
    for (uint32_t i = 0; i < n; ++i) {
        set32(outm, 0x10 + 4 * size_t(i), uint32_t(outm.size()));
        if (i < arc.n) {
            const View o = arc.obj(i);
            outm.insert(outm.end(), o.p, o.p + o.n);
        } else {
            outm.insert(outm.end(), obj.begin(), obj.end());
        }
        align(outm, 4);
    }
    std::vector<uint32_t> noffs;
    for (uint32_t i = 0; i < n; ++i) {
        noffs.push_back(uint32_t(outm.size()));
        if (i < arc.n) {
            size_t q = arc.v.le32(arc.offs[arc.n] + 4 * size_t(i));
            do outm.push_back(arc.v.u8(q)); while (arc.v.u8(q++));
        } else {
            for (char c : std::string("training_stage")) outm.push_back(uint8_t(c));
            outm.push_back(0);
        }
    }
    align(outm, 4);
    set32(outm, 0xc, uint32_t(outm.size()));
    for (uint32_t x : noffs) put32(outm, x);
    const Bytes tpk = write_texpack(bank.texs, origtex, 52, {});
    for (const auto& [name, data] : {std::pair<const char*, const Bytes*>{"mdl_stage1.bin", &outm}, std::pair<const char*, const Bytes*>{"tex_stage1.bin", &tpk}}) {
        std::ofstream f(dir / name, std::ios::binary);
        f.write(reinterpret_cast<const char*>(data->data()), std::streamsize(data->size()));
        if (!f) throw Bad(std::string("can't write ") + name);
    }
    std::fprintf(stderr, "[range] training_stage: %zu triangles (%zu untextured left out), %zu textures, object %u\n", out.size(), skipped,
                 bank.texs.size(), arc.n);
    return arc.n;
}

// ---- faces ---------------------------------------------------------------------------------------------
// The talking characters' faces (media/ecd_<name>.bin, "FACE": 13 groups of control-point records) move the arcade
// face mesh's vertices by their numbers; on a converted head those numbers are other vertices (the face torn into
// shards while Havoc talks). The converted ones get a copy with every group empty: their faces stay still.
void still_face(const fs::path& media, const fs::path& dir, const std::string& set) {
    static const std::map<std::string, std::vector<const char*>> faces = {
        {"havoc", {"havoc"}}, {"zimon", {"zimon"}}, {"president", {"president"}}, {"stage3", {"maccoy"}}};
    const auto f = faces.find(set);
    if (f == faces.end()) return;
    for (const char* who : f->second) {
        const std::string name = std::string("ecd_") + who + ".bin";
        Bytes d = read_file(media / name);
        if (d.size() < 0xe8 || View{d.data(), d.size()}.le32(0) != 0x45434146) throw Bad("unexpected arcade file");  // "FACE"
        for (size_t k = 0; k < 13; ++k) set32(d, 0x80 + 4 * k, 0);  // (the groups' record counts)
        std::ofstream o(dir / name, std::ios::binary);
        o.write(reinterpret_cast<const char*>(d.data()), std::streamsize(d.size()));
        if (!o) throw Bad("can't write " + name);
    }
}

// ---- voices ---------------------------------------------------------------------------------------
// The Ninja voice bank (snd/ninja/VO_GENQ.csb, CRI @UTF tables) has a few lines of its own (VO_GENQ_nin/NC_<name>):
// Nintendo DSP ADPCM -> 16-bit PCM -> 44.1 kHz -> CRI ADX (the arcade's media/voice/<name>.adx, whose header and
// loudness it takes).

// A CRI @UTF table: rows of column -> value (numbers, strings, or data = file offset + length).
struct UtfVal { int64_t i = 0; std::string s; size_t off = 0, len = 0; bool data = false; };
std::vector<std::map<std::string, UtfVal>> utf_table(View d, size_t at) {
    if (d.be32(at) != 0x40555446) throw Bad("unexpected Wii sound file");  // "@UTF"
    const View t = d.sub(at + 8, d.be32(at + 4));
    const uint32_t rows = t.be16(2), strs = t.be32(4), datas = t.be32(8), ncol = t.be16(16), rowlen = t.be16(18), nrows = t.be32(20);
    auto str = [&](uint32_t o) { std::string s; for (size_t q = size_t(strs) + o; t.u8(q); ++q) s += char(t.u8(q)); return s; };
    struct Col { std::string name; int type, store; size_t cpos; };
    std::vector<Col> cols;
    size_t p = 24;
    auto width = [](int type) { return type <= 1 ? 1 : type <= 3 ? 2 : type <= 5 || type == 8 || type == 0xa ? 4 : 8; };
    for (uint32_t c = 0; c < ncol && c < 256; ++c) {
        const uint8_t f = t.u8(p);
        Col col{str(t.be32(p + 1)), f & 0xf, f & 0xf0, 0};
        p += 5;
        if (col.store == 0x30) col.cpos = p, p += size_t(width(col.type));
        cols.push_back(col);
    }
    std::vector<std::map<std::string, UtfVal>> out;
    for (uint32_t r = 0; r < nrows && r < 65536; ++r) {
        size_t q = size_t(rows) + size_t(r) * rowlen;
        std::map<std::string, UtfVal> row;
        for (const Col& c : cols) {
            size_t at2;
            if (c.store == 0x50) at2 = q, q += size_t(width(c.type));
            else if (c.store == 0x30) at2 = c.cpos;
            else continue;
            UtfVal v;
            if (c.type == 0xa) v.s = str(t.be32(at2));
            else if (c.type == 0xb) v.data = true, v.off = at + 8 + datas + t.be32(at2), v.len = t.be32(at2 + 4);
            else if (width(c.type) == 1) v.i = t.u8(at2);
            else if (width(c.type) == 2) v.i = t.be16(at2);
            else if (width(c.type) == 4) v.i = t.be32(at2);
            else v.i = int64_t(uint64_t(t.be32(at2)) << 32 | t.be32(at2 + 4));
            row[c.name] = v;
        }
        out.push_back(std::move(row));
    }
    return out;
}

// Nintendo DSP ADPCM (96-byte header: samples, nibbles, rate, ..., 16 coefficients at 0x1c; 8-byte frames of 14).
std::vector<int16_t> dsp_decode(View hdr, View data) {
    const uint32_t n = hdr.be32(0);
    int16_t coef[16];
    for (int k = 0; k < 16; ++k) coef[k] = int16_t(hdr.be16(0x1c + 2 * size_t(k)));
    int h1 = int16_t(hdr.be16(0x40)), h2 = int16_t(hdr.be16(0x42));
    std::vector<int16_t> out;
    for (size_t f = 0; out.size() < n && f + 8 <= data.n; f += 8) {
        const uint8_t ps = data.u8(f);
        const int scale = 1 << (ps & 0xf), ci = (ps >> 4) & 7;
        for (int k = 0; k < 14 && out.size() < n; ++k) {
            const uint8_t byte = data.u8(f + 1 + size_t(k / 2));
            int nib = k % 2 ? byte & 0xf : byte >> 4;
            if (nib >= 8) nib -= 16;
            int s = ((nib * scale) << 11) + 1024 + coef[ci * 2] * h1 + coef[ci * 2 + 1] * h2;
            s = std::clamp(s >> 11, -32768, 32767);
            out.push_back(int16_t(s));
            h2 = h1, h1 = s;
        }
    }
    return out;
}

// CRI ADX (4-bit, 18-byte frames of 32, prediction from the 500 Hz cutoff): the coefficients.
std::pair<int, int> adx_coefs(int rate, int cutoff) {
    const double a = std::sqrt(2.0) - std::cos(2.0 * M_PI * cutoff / rate), b = std::sqrt(2.0) - 1.0;
    const double c = (a - std::sqrt((a + b) * (a - b))) / b;
    return {int(std::floor(c * 8192)), int(std::floor(c * c * -4096))};
}
std::vector<int16_t> adx_decode(View f) {
    if (f.be16(0) != 0x8000 || f.u8(5) != 0x12 || f.u8(7) != 1) throw Bad("unexpected arcade sound");
    const uint32_t off = f.be16(2) + 4u, n = f.be32(0xc);
    const auto [c1, c2] = adx_coefs(int(f.be32(8)), f.be16(0x10));
    int h1 = 0, h2 = 0;
    std::vector<int16_t> out;
    for (size_t p = off; out.size() < n && p + 18 <= f.n; p += 18) {
        const int scale = f.be16(p);
        if (scale & 0x8000) break;
        for (int k = 0; k < 32 && out.size() < n; ++k) {
            int nib = (f.u8(p + 2 + size_t(k / 2)) >> (k % 2 ? 0 : 4)) & 0xf;
            if (nib >= 8) nib -= 16;
            const int s = std::clamp(nib * scale + ((c1 * h1 + c2 * h2) >> 12), -32768, 32767);
            out.push_back(int16_t(s));
            h2 = h1, h1 = s;
        }
    }
    return out;
}
// PCM -> ADX with the arcade file's header (its rate, cutoff and layout; sample count and history set).
Bytes adx_encode(const std::vector<int16_t>& pcm, View orig) {
    const uint32_t off = orig.be16(2) + 4u;
    Bytes out(orig.p, orig.p + off);
    const uint32_t n = uint32_t(pcm.size());
    out[0xc] = uint8_t(n >> 24), out[0xd] = uint8_t(n >> 16), out[0xe] = uint8_t(n >> 8), out[0xf] = uint8_t(n);
    if (orig.u8(0x12) == 4 && off >= 0x20) std::fill(out.begin() + 0x18, out.begin() + 0x20, 0);  // (start history)
    const auto [c1, c2] = adx_coefs(int(orig.be32(8)), orig.be16(0x10));
    int h1 = 0, h2 = 0;
    for (size_t at = 0; at < pcm.size(); at += 32) {
        // the scale: the largest prediction error this frame (from the real history), over 7
        int t1 = h1, t2 = h2, peak = 0;
        for (size_t k = 0; k < 32; ++k) {
            const int s = at + k < pcm.size() ? pcm[at + k] : 0;
            peak = std::max(peak, std::abs(s - ((c1 * t1 + c2 * t2) >> 12)));
            t2 = t1, t1 = s;
        }
        const int scale = std::clamp((peak + 6) / 7, 1, 0x7fff);
        out.push_back(uint8_t(scale >> 8));
        out.push_back(uint8_t(scale));
        uint8_t byte = 0;
        for (size_t k = 0; k < 32; ++k) {
            const int s = at + k < pcm.size() ? pcm[at + k] : 0;
            const int pred = (c1 * h1 + c2 * h2) >> 12;
            const int nib = std::clamp(int(std::lround(double(s - pred) / scale)), -8, 7);
            const int rec = std::clamp(nib * scale + pred, -32768, 32767);
            h2 = h1, h1 = rec;
            if (k % 2 == 0) byte = uint8_t((nib & 0xf) << 4);
            else out.push_back(uint8_t(byte | (nib & 0xf)));
        }
    }
    const uint8_t end[18] = {0x80, 0x01, 0x00, 0x0e};
    out.insert(out.end(), end, end + 18);
    return out;
}

// The Ninja lines: media/voice/<name>.adx made from the Ninja bank; how many.
int convert_voices(const fs::path& wii, const fs::path& media, const fs::path& dir) {
    const Bytes csb = read_file(wii / "snd" / g_mode / "VO_GENQ.csb");
    const View d{csb.data(), csb.size()};
    int made = 0;
    for (const auto& table : utf_table(d, 0)) {
        const auto nm = table.find("name"), ut = table.find("utf");
        if (nm == table.end() || ut == table.end() || nm->second.s != "SOUND_ELEMENT" || !ut->second.data) continue;
        for (const auto& el : utf_table(d, ut->second.off)) {
            const auto en = el.find("name"), ed = el.find("data");
            if (en == el.end() || ed == el.end() || !ed->second.data) continue;
            const std::string& path = en->second.s;  // Synth/se_gen/VO_GENQ_nin/NC_X000_008Q.wav
            const size_t slash = path.rfind('/');
            if (path.find(voice_tag()) == std::string::npos || slash == std::string::npos) continue;
            std::string base = path.substr(slash + 1);
            if (base.rfind("NC_", 0) == 0) base = base.substr(3);
            if (base.size() > 4 && base.compare(base.size() - 4, 4, ".wav") == 0) base.resize(base.size() - 4);
            const fs::path arc = media / "voice" / (base + ".adx");
            std::error_code ec;
            if (!fs::is_regular_file(arc, ec)) continue;
            const auto w = utf_table(d, ed->second.off);
            if (w.empty() || !w[0].count("data") || !w[0].count("header") || !w[0].at("data").data || !w[0].at("header").data) continue;
            std::vector<int16_t> pcm = dsp_decode(d.sub(w[0].at("header").off, w[0].at("header").len), d.sub(w[0].at("data").off, w[0].at("data").len));
            if (pcm.empty()) continue;
            const Bytes ob = read_file(arc);
            const View ov{ob.data(), ob.size()};
            const int from = w[0].count("sfreq") ? int(w[0].at("sfreq").i) : 22050, to = int(ov.be32(8));
            if (from <= 0 || to <= 0) continue;
            // resampled (linear) to the arcade file's rate, then to its loudness (peak)
            std::vector<int16_t> rs;
            const size_t outn = size_t(double(pcm.size()) * to / from);
            int peak_in = 1;
            std::vector<float> tmp(outn);
            for (size_t i = 0; i < outn; ++i) {
                const double x = double(i) * from / to;
                const size_t a = size_t(x);
                const double fr = x - double(a);
                tmp[i] = float(pcm[std::min(a, pcm.size() - 1)] * (1 - fr) + pcm[std::min(a + 1, pcm.size() - 1)] * fr);
                peak_in = std::max(peak_in, int(std::fabs(tmp[i])));
            }
            int peak_arc = 0;
            for (int16_t s : adx_decode(ov)) peak_arc = std::max(peak_arc, std::abs(int(s)));
            const float g = peak_arc > 0 ? float(peak_arc) / float(peak_in) : 1.0f;
            for (float x : tmp) rs.push_back(int16_t(std::clamp(int(std::lround(x * g)), -32768, 32767)));
            const Bytes adx = adx_encode(rs, ov);
            fs::create_directories(dir / "voice", ec);
            std::ofstream f(dir / "voice" / (base + ".adx"), std::ios::binary);
            f.write(reinterpret_cast<const char*>(adx.data()), std::streamsize(adx.size()));
            if (!f) throw Bad("can't write " + base + ".adx");
            if (std::getenv("GSQUAD_TRACE_NINJA")) std::fprintf(stderr, "[ninja] voice %s: %zu samples, gain %.2f\n", base.c_str(), rs.size(), g);
            ++made;
        }
    }
    return made;
}

fs::path game_dir() {
    const char* root = std::getenv("GSQUAD_GAME_DIR");
    return root && *root ? fs::path(root) : fs::path("work/fs");
}
}  // namespace

uint32_t convert_range(const fs::path& wii, const fs::path& media, const fs::path& dir) { return convert_range_impl(wii, media, dir); }

// A Shooting Match target board (mdl/objset_oso_training.gos: entry 0 the square board, 40 the tall one, "_b"): its
// triangles in the board's own space (metres, centre (0, 1.5) at the Wii's (0, 1.5, -6) in place), each vertex by its
// node's bind matrix (rigid pieces), with texture names -- drawn flat by Training over the game's picture.
std::vector<TargetTri> range_target(const fs::path& wii, const std::string& name) {
    const Bytes g = read_file(wii / "mdl" / "objset_oso_training.gos");
    const auto es = set_entries(g);
    for (size_t i = 0; i < es.size(); ++i)
        if (es[i].first == name || es[i].first == name + ".gno") return range_target(wii, int(i));
    throw Bad("no target " + name + " in the Wii import");
}
std::vector<TargetTri> range_target(const fs::path& wii, int entry) {
    const Bytes g = read_file(wii / "mdl" / "objset_oso_training.gos");
    const auto es = set_entries(g);
    if (entry < 0 || size_t(entry) >= es.size()) throw Bad("no such target in the Wii import");
    if (std::getenv("GSQUAD_TRACE_TARGETS"))
        for (size_t i = 0; i < es.size(); ++i) std::fprintf(stderr, "[ninja] oso_training entry %zu: %s\n", i, es[i].first.c_str());
    const View& e = es[size_t(entry)].second;
    const NN nn(e.sub(0x40, e.n - 0x40));
    const auto names = nn.tex_names();
    const auto mats = nn.materials();
    std::vector<TargetTri> out;
    for (const Tri& t : nn.triangles()) {
        if (t.mat < 0 || size_t(t.mat) >= mats.size() || mats[size_t(t.mat)].diffuse < 0 || size_t(mats[size_t(t.mat)].diffuse) >= names.size())
            continue;
        TargetTri o;
        o.tex = names[size_t(mats[size_t(t.mat)].diffuse)];
        if (const auto dot = o.tex.rfind('.'); dot != std::string::npos) o.tex.resize(dot);
        for (int c = 0; c < 3; ++c) {
            const Vtx& v = t.v[c];
            // (the vertices are in the model's space: the nodes' world matrices (root scale 0.75) times their
            //  inverse bind matrices (1.333) cancel out in the bind pose)
            const float* p = v.pos;
            o.x[c] = p[0], o.y[c] = p[1], o.z[c] = p[2], o.u[c] = v.uv[0], o.v[c] = v.uv[1];
            o.col[c] = v.col;
        }
        out.push_back(o);
    }
    if (out.empty()) throw Bad("empty target");
    return out;
}

// The mode's sounds in the arcade's general bank -> snd_gen.bin in the mode's folder: the enemies' death cries (the
// mode's VO_GENQ.csb, convert_sounds) and Paradise mode's water gun sounds, as on the Wii (its cues
// GENERAL_SE_WATERPISTOL / RELOAD_WATER, snd/general_se.csb elements .../general_se_par/bowgun.wav and reload_water.wav),
// in place of the arcade's crossbow shot and reload (every player has the water gun). The arcade's bank (media/snd_gen.bin, loaded
// whole; sound id = cue << 16 | bank << 8 | 0xa9, the general bank 1):
//   tones at 0xa44 + t * 0x40 (+2 u16 0x100 + sample, +9 transpose: -2 for 44.1 kHz samples, -14 for 22.05 kHz),
//   samples at 0x75b4 + s * 0x14 {offset, loop start, sample count, flags (2 = Xbox ADPCM), stereo, u16 rate, bytes}.
//   Crossbow cue 0x51 (script at 0x84d: two layers played together, tone 0x88 panned to one side and 0x89, a hair
//   lower, to the other: a mono sample made stereo) -> sample 0x98; reload cue 0x0d: tone 0x44 -> sample 0x25.
// Each sample is rewritten in its own place (the Wii's are shorter: 22.05 kHz mono) and the tones' transpose set for
// 22.05 kHz (both crossbow layers: with one, the water pistol was heard on one side only). Checked byte for byte first.
int16_t adpcm_step(int i) {
    static const int16_t k[89] = {
        7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66,
        73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371, 408,
        449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
        2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630,
        9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
    return k[i];
}
// Xbox ADPCM (mono): 36-byte blocks, a header (first sample, step index) and 64 nibbles; the runtime's apu.cpp decoder.
int adpcm_nibble(int& pred, int& idx, int nib) {
    static const int8_t kIndex[8] = {-1, -1, -1, -1, 2, 4, 6, 8};
    const int step = adpcm_step(idx);
    int delta = step >> 3;
    if (nib & 1) delta += step >> 2;
    if (nib & 2) delta += step >> 1;
    if (nib & 4) delta += step;
    if (nib & 8) delta = -delta;
    pred = std::clamp(pred + delta, -32768, 32767);
    idx = std::clamp(idx + kIndex[nib & 7], 0, 88);
    return pred;
}
std::vector<int16_t> adpcm_decode_mono(View d, size_t blocks) {
    std::vector<int16_t> out;
    for (size_t b = 0; b < blocks; ++b) {
        const size_t o = b * 36;
        int pred = int16_t(d.u8(o) | d.u8(o + 1) << 8), idx = std::clamp<int>(d.u8(o + 2), 0, 88);
        out.push_back(int16_t(pred));
        for (int i = 0; i < 64; ++i) {
            const int nib = (d.u8(o + 4 + size_t(i / 2)) >> (4 * (i & 1))) & 0xf;
            if (i < 63) out.push_back(int16_t(adpcm_nibble(pred, idx, nib)));
        }
    }
    return out;
}
Bytes adpcm_encode_mono(const std::vector<int16_t>& pcm, size_t blocks) {
    Bytes out(blocks * 36, 0);
    int idx = 0;
    for (size_t b = 0; b < blocks; ++b) {
        auto at = [&](size_t i) { return i < pcm.size() ? int(pcm[i]) : 0; };
        uint8_t* o = out.data() + b * 36;
        int pred = at(b * 64);
        o[0] = uint8_t(pred), o[1] = uint8_t(pred >> 8), o[2] = uint8_t(idx), o[3] = 0;
        for (int i = 0; i < 64; ++i) {
            const int diff = at(b * 64 + 1 + size_t(i)) - pred;
            const int step = adpcm_step(idx);
            int nib = 0, m = std::abs(diff);
            if (m >= step) nib |= 4, m -= step;
            if (m >= step / 2) nib |= 2, m -= step / 2;
            if (m >= step / 4) nib |= 1;
            if (diff < 0) nib |= 8;
            adpcm_nibble(pred, idx, nib);
            o[4 + i / 2] |= uint8_t(nib << (4 * (i & 1)));
        }
    }
    return out;
}
// A Wii sound bank's (.csb) elements whose path has `tag`: file name -> PCM at 22.05 kHz (linear resampling).
std::map<std::string, std::vector<int16_t>> csb_sounds(const fs::path& file, const std::string& tag) {
    const Bytes csb = read_file(file);
    const View d{csb.data(), csb.size()};
    std::map<std::string, std::vector<int16_t>> out;
    for (const auto& table : utf_table(d, 0)) {
        const auto nm = table.find("name"), ut = table.find("utf");
        if (nm == table.end() || ut == table.end() || nm->second.s != "SOUND_ELEMENT" || !ut->second.data) continue;
        for (const auto& el : utf_table(d, ut->second.off)) {
            const auto en = el.find("name"), ed = el.find("data");
            if (en == el.end() || ed == el.end() || !ed->second.data) continue;
            const std::string& path = en->second.s;
            if (path.find(tag) == std::string::npos) continue;
            const auto w = utf_table(d, ed->second.off);
            if (w.empty() || !w[0].count("data") || !w[0].count("header") || !w[0].at("data").data || !w[0].at("header").data) continue;
            std::vector<int16_t> pcm =
                dsp_decode(d.sub(w[0].at("header").off, w[0].at("header").len), d.sub(w[0].at("data").off, w[0].at("data").len));
            const int from = w[0].count("sfreq") ? int(w[0].at("sfreq").i) : 22050;
            if (pcm.empty() || from <= 0) continue;
            if (from != 22050) {
                std::vector<int16_t> rs(size_t(double(pcm.size()) * 22050 / from));
                for (size_t i = 0; i < rs.size(); ++i) {
                    const double x = double(i) * from / 22050;
                    const size_t a = std::min(size_t(x), pcm.size() - 1), b = std::min(a + 1, pcm.size() - 1);
                    const double fr = x - double(size_t(x));
                    rs[i] = int16_t(std::lround(pcm[a] * (1 - fr) + pcm[b] * fr));
                }
                pcm.swap(rs);
            }
            out[path.substr(path.rfind('/') + 1)] = std::move(pcm);
        }
    }
    return out;
}

// One arcade sample (snd_gen.bin, played by `tone`) rewritten in its own place with a Wii sound at 22.05 kHz, at the
// arcade sample's loudness (peak); the tone's transpose set for 22.05 kHz. `offset` / `bytes` checked when not 0.
// A sound's level: the RMS of its loudest 50 ms (rate in Hz).
double loud50(const std::vector<int16_t>& x, int rate) {
    const size_t w = size_t(rate / 20);
    double best = 0;
    for (size_t s = 0; s < x.size(); s += std::max<size_t>(1, w / 4)) {
        const size_t e = std::min(x.size(), s + w);
        double sum = 0;
        for (size_t i = s; i < e; ++i) sum += double(x[i]) * x[i];
        if (e > s) best = std::max(best, std::sqrt(sum / double(e - s)));
        if (e == x.size()) break;
    }
    return best;
}
// ref: the normal Wii game's recording of the arcade sound replaced (empty: none). With it the new sound is set to the
// level the Wii gives it beside that one (the arcade's recordings are mastered ~1.3x louder than the Wii's: taken as
// they come, the water gun was ~2 dB quieter than on the Wii, its reload ~5 dB), its peaks softly limited; without,
// to the arcade sample's peak.
void put_sample(Bytes& a, uint32_t sample, uint32_t tone, uint32_t offset, uint32_t bytes, std::vector<int16_t> pcm,
                const std::string& what, const std::vector<int16_t>& ref = {}) {
    const View av{a.data(), a.size()};
    const size_t rec = 0x75b4 + size_t(sample) * 0x14, tn = 0xa44 + size_t(tone) * 0x40;
    av.need(rec, 0x14);
    av.need(tn, 0x40);
    if ((offset && av.le32(rec) != offset) || (bytes && av.le32(rec + 16) != bytes) || av.u8(rec + 12) != 2 ||
        av.le32(tn) >> 16 != 0x100 + sample || av.u8(tn + 9) != 0xfe)
        throw Bad("unexpected snd_gen.bin sample for " + what);
    offset = av.le32(rec), bytes = av.le32(rec + 16);
    av.need(offset, bytes);
    if (pcm.empty()) throw Bad("Wii sound " + what + " empty");
    const bool stereo = av.u8(rec + 13) != 0;
    if (!ref.empty()) {
        // the arcade sample (a stereo one: its left channel; blocks of 4-byte groups, left first)
        const View d = av.sub(offset, bytes);
        Bytes left;
        const size_t bs = stereo ? 72 : 36;
        for (size_t b = 0; b + bs <= bytes; b += bs) {
            left.insert(left.end(), d.p + b, d.p + b + 4);
            for (size_t g = 0; g < 8; ++g) left.insert(left.end(), d.p + b + (stereo ? 8 : 4) + g * (stereo ? 8 : 4), d.p + b + (stereo ? 8 : 4) + g * (stereo ? 8 : 4) + 4);
        }
        const double arc = loud50(adpcm_decode_mono(View{left.data(), left.size()}, left.size() / 36), int(av.le32(rec + 14) & 0xffff));
        const double r = loud50(ref, 22050), n = loud50(pcm, 22050);
        if (arc <= 0 || r <= 0 || n <= 0) throw Bad("Wii sound " + what + " silent");
        const double g = arc / r;  // (the new sound's level beside the arcade's = as beside the Wii's own)
        constexpr double kKnee = 0.7 * 32767;
        for (int16_t& v : pcm) {
            const double x = v * g, ax = std::fabs(x);
            const double y = ax <= kKnee ? ax : kKnee + (32767 - kKnee) * std::tanh((ax - kKnee) / (32767 - kKnee));
            v = int16_t(std::lround(std::copysign(std::min(y, 32767.0), x)));
        }
        if (std::getenv("GSQUAD_TRACE_NINJA")) std::fprintf(stderr, "[ninja] %s: gain %.2f (arcade %.0f, Wii's own %.0f, new %.0f)\n", what.c_str(), g, arc, r, n);
    } else {
    int peak_arc = 1, peak_in = 1;
    if (!stereo)
        for (int16_t s : adpcm_decode_mono(av.sub(offset, bytes), bytes / 36)) peak_arc = std::max(peak_arc, std::abs(int(s)));
    else
        peak_arc = 32767 * 3 / 4;
    for (int16_t s : pcm) peak_in = std::max(peak_in, std::abs(int(s)));
    const float g = float(peak_arc) / float(peak_in);
    for (int16_t& s : pcm) s = int16_t(std::clamp(int(std::lround(s * g)), -32768, 32767));
    }
    const size_t blocks = std::min<size_t>((pcm.size() + 63) / 64, bytes / 36);
    const Bytes enc = adpcm_encode_mono(pcm, blocks);
    std::memcpy(a.data() + offset, enc.data(), enc.size());
    const uint32_t count = uint32_t(blocks * 64), size = uint32_t(enc.size());
    std::memcpy(a.data() + rec + 4, "\0\0\0\0", 4);
    std::memcpy(a.data() + rec + 8, &count, 4);
    a[rec + 12] = 2, a[rec + 13] = 0;
    const uint16_t rate = 22050;
    std::memcpy(a.data() + rec + 14, &rate, 2);
    std::memcpy(a.data() + rec + 16, &size, 4);
    a[tn + 9] = 0xf2;
}

void convert_sounds(const fs::path& wii, const fs::path& media, const fs::path& dir) {
    Bytes a = read_file(media / "snd_gen.bin");
    const View av{a.data(), a.size()};
    int done = 0;
    // The enemies' death cries: bank 7 (its cue table at 0x298 + 0x6f0) cues 1-4 -> tones 0xa1-0xa4 -> samples
    // 0x5b-0x5e, the lines the Wii keeps in snd/VO_GENQ.csb as NC_X000_006Q .. 009Q (the arcade's media/voice/
    // X000_006Q-009Q.adx are the same recordings, unused). The Wii mode's own bank replaces some with women's cries:
    // Paradise all four, Ninja 008 / 009 (the kunoichi's). Cue 1's script checked (tone 0xa1 first).
    {
        static const uint8_t kCry[5] = {0xc0, 0xdf, 0x21, 0x6e, 0x81};
        av.need(0x298 + 0x6f0, 8);
        const size_t cue1 = 0x298 + size_t(av.le32(0x298 + 0x6f0 + 8));
        av.need(cue1, sizeof kCry);
        if (av.le32(0x298 + 0x6f0) < 5 || std::memcmp(a.data() + cue1, kCry, sizeof kCry) != 0)
            throw Bad("unexpected snd_gen.bin cry cues");
        for (const auto& [name, pcm] : csb_sounds(wii / "snd" / g_mode / "VO_GENQ.csb", voice_tag())) {
            unsigned n = 0;
            if (std::sscanf(name.c_str(), "NC_X000_%3uQ.wav", &n) != 1 || n < 6 || n > 9) continue;
            put_sample(a, 0x5b + (n - 6), 0xa1 + (n - 6), 0, 0, pcm, name);
            ++done;
        }
    }
    // Paradise mode's water gun sounds (skipped on their own when they fail: an import from before general_se.csb was copied).
    if (g_mode == "paradise") {
        const Bytes before = a;
        try {
            auto wav = csb_sounds(wii / "snd" / "general_se.csb", "/general_se_par/");
            auto own = csb_sounds(wii / "snd" / "general_se.csb", "/general_se/");  // (the normal game's crossbow, reload)
            static const uint8_t kCue[11] = {0xc0, 0xdf, 0x08, 0x5a, 0x01, 0x0a, 0xdf, 0x09, 0x50, 0x81, 0xff};
            av.need(0x84d, sizeof kCue);
            if (std::memcmp(a.data() + 0x84d, kCue, sizeof kCue) != 0) throw Bad("unexpected snd_gen.bin");
            struct Job { const char* wav; const char* ref; uint32_t sample, tone, offset, bytes; };
            for (const Job& j : {Job{"bowgun.wav", "bowgun.wav", 0x98, 0x88, 0x3ea244, 0x11dc},
                                 Job{"reload_water.wav", "reload.wav", 0x25, 0x44, 0x105668, 0x6d68}}) {
                const auto it = wav.find(j.wav), rt = own.find(j.ref);
                if (it == wav.end() || it->second.empty()) throw Bad(std::string("Wii sound ") + j.wav + " missing");
                if (rt == own.end() || rt->second.empty()) throw Bad(std::string("Wii sound ") + j.ref + " missing");
                put_sample(a, j.sample, j.tone, j.offset, j.bytes, it->second, j.wav, rt->second);
                ++done;
            }
            // the crossbow cue's other layer (tone 0x89, the same sample on the other side): 22.05 kHz too
            const size_t t2 = 0xa44 + size_t(0x89) * 0x40;
            av.need(t2, 0x40);
            if (av.le32(t2) >> 16 != 0x100 + 0x98 || av.u8(t2 + 9) != 0xfd) throw Bad("unexpected snd_gen.bin crossbow layer");
            a[t2 + 9] = 0xf1;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[ninja] water gun sounds: not converted (%s)\n", e.what());
            a = before;
        }
    }
    if (!done) return;
    std::ofstream f(dir / "snd_gen.bin", std::ios::binary);
    f.write(reinterpret_cast<const char*>(a.data()), std::streamsize(a.size()));
    if (!f) throw Bad("can't write snd_gen.bin");
}

// The mode's weapon on the HUD, as on the Wii: its name and icon sprites (Wii set 0x114, spr/ANIME_GAME.gvx: Ninja
// WEA_KUNAI_T / _I = sprites 0x00 / 0x16, Paradise WEA_DOLPHIN_T / _I = 0x17 / 0x18) added to the arcade's game
// screen sprites (set 0x113, media/spr_anime_game.xts) -> spr_anime_game.xts in the mode's folder.
//   .xts: +4 XPR0 offset, +8 textures, +0xC a u32 per texture, +0x10 sprites, +0x14 sprite records (0x20 each:
//   texture, 0, u0 v0 u1 v1 = pixel / size, u16 x0 y0 x1 y1; stored rows bottom-up: record y = size - 1 - row).
//   .gvx (big-endian): +0 textures, +4 offset table (texture i at table + 4 * count + offset[i]: "GCIX", then
//   "GVRT" at +16: +11 GX format, +12 u16 w, h, texels at +16), +8 sprites, +0xC records (as the arcade's, rows top-down).
// The sprites go into texture 10 (1024x1024 DXT5; record rows 524-1023 are empty) as DXT5 blocks: the texture heap
// doesn't grow. The two records go after the last; everything after them moves by 0x40. Their ids go to hud.txt
// ("text icon", hex) for hooks.cpp. The Wii's text sprites have no usable alpha (drawn added): alpha = brightness.
struct Rgba { int w = 0, h = 0; std::vector<uint8_t> px; };  // r g b a, rows top-down
Rgba gx_sprite(const View& g, int fmt, int w, int h, int x0, int y0, int x1, int y1) {
    Rgba full{w, h, std::vector<uint8_t>(size_t(w) * size_t(h) * 4)};
    auto rgb565 = [](uint16_t c, uint8_t* o) {
        o[0] = uint8_t(((c >> 11) & 31) * 255 / 31), o[1] = uint8_t(((c >> 5) & 63) * 255 / 63), o[2] = uint8_t((c & 31) * 255 / 31), o[3] = 255;
    };
    size_t p = 0;
    if (fmt == 5) {  // RGB5A3, 4x4 tiles
        for (int ty = 0; ty < h; ty += 4)
            for (int tx = 0; tx < w; tx += 4)
                for (int k = 0; k < 16; ++k, p += 2) {
                    const uint16_t c = g.be16(p);
                    uint8_t* o = full.px.data() + (size_t(ty + k / 4) * size_t(w) + size_t(tx + k % 4)) * 4;
                    if (c & 0x8000) o[0] = uint8_t(((c >> 10) & 31) * 255 / 31), o[1] = uint8_t(((c >> 5) & 31) * 255 / 31), o[2] = uint8_t((c & 31) * 255 / 31), o[3] = 255;
                    else o[0] = uint8_t(((c >> 8) & 15) * 17), o[1] = uint8_t(((c >> 4) & 15) * 17), o[2] = uint8_t((c & 15) * 17), o[3] = uint8_t(((c >> 12) & 7) * 255 / 7);
                }
    } else if (fmt == 0xe) {  // CMPR, 8x8 tiles of four 4x4 blocks
        for (int ty = 0; ty < h; ty += 8)
            for (int tx = 0; tx < w; tx += 8)
                for (int sb = 0; sb < 4; ++sb, p += 8) {
                    const int bx = tx + (sb & 1) * 4, by = ty + (sb >> 1) * 4;
                    const uint16_t c0 = g.be16(p), c1 = g.be16(p + 2);
                    const uint32_t idx = g.be32(p + 4);
                    uint8_t pal[4][4];
                    rgb565(c0, pal[0]), rgb565(c1, pal[1]);
                    for (int c = 0; c < 3; ++c) {
                        if (c0 > c1) pal[2][c] = uint8_t((2 * pal[0][c] + pal[1][c]) / 3), pal[3][c] = uint8_t((pal[0][c] + 2 * pal[1][c]) / 3);
                        else pal[2][c] = uint8_t((pal[0][c] + pal[1][c]) / 2), pal[3][c] = 0;
                    }
                    pal[2][3] = 255, pal[3][3] = c0 > c1 ? 255 : 0;
                    for (int k = 0; k < 16; ++k) {
                        const int x = bx + k % 4, y = by + k / 4;
                        if (x < w && y < h) std::memcpy(full.px.data() + (size_t(y) * size_t(w) + size_t(x)) * 4, pal[(idx >> (30 - 2 * k)) & 3], 4);
                    }
                }
    } else {
        throw Bad("unexpected Wii sprite texture format");
    }
    if (x0 < 0 || y0 < 0 || x1 > w || y1 > h || x1 <= x0 || y1 <= y0) throw Bad("damaged Wii sprite record");
    Rgba r{x1 - x0, y1 - y0, {}};
    for (int y = y0; y < y1; ++y)
        r.px.insert(r.px.end(), full.px.begin() + (ptrdiff_t(y) * w + x0) * 4, full.px.begin() + (ptrdiff_t(y) * w + x1) * 4);
    return r;
}
// One DXT5 block from 16 r g b a texels: alpha endpoints max / min (8 steps), colour endpoints the bounding box's ends
// of the visible texels (4 colours).
void dxt5_block(const uint8_t (*t)[4], uint8_t* o) {
    int amin = 255, amax = 0, lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
    for (int k = 0; k < 16; ++k) {
        amin = std::min(amin, int(t[k][3])), amax = std::max(amax, int(t[k][3]));
        if (t[k][3] < 8) continue;
        for (int c = 0; c < 3; ++c) lo[c] = std::min(lo[c], int(t[k][c])), hi[c] = std::max(hi[c], int(t[k][c]));
    }
    if (hi[0] < lo[0]) lo[0] = lo[1] = lo[2] = hi[0] = hi[1] = hi[2] = 0;
    o[0] = uint8_t(amax), o[1] = uint8_t(amin);
    int av[8] = {amax, amin};
    for (int i = 1; i < 7; ++i) av[i + 1] = ((7 - i) * amax + i * amin) / 7;
    uint64_t abits = 0;
    for (int k = 0; k < 16; ++k) {
        int best = 0;
        for (int i = 1; i < 8; ++i) if (std::abs(av[i] - t[k][3]) < std::abs(av[best] - t[k][3])) best = i;
        if (amax == amin) best = 0;
        abits |= uint64_t(best) << (3 * k);
    }
    for (int i = 0; i < 6; ++i) o[2 + i] = uint8_t(abits >> (8 * i));
    auto pack = [](const int* c) { return uint16_t((c[0] * 31 + 127) / 255 << 11 | (c[1] * 63 + 127) / 255 << 5 | (c[2] * 31 + 127) / 255); };
    uint16_t c0 = pack(hi), c1 = pack(lo);
    if (c0 < c1) std::swap(c0, c1);
    auto unpack = [](uint16_t c, int* v) { v[0] = ((c >> 11) & 31) * 255 / 31, v[1] = ((c >> 5) & 63) * 255 / 63, v[2] = (c & 31) * 255 / 31; };
    int pal[4][3];
    unpack(c0, pal[0]), unpack(c1, pal[1]);
    for (int c = 0; c < 3; ++c) pal[2][c] = (2 * pal[0][c] + pal[1][c]) / 3, pal[3][c] = (pal[0][c] + 2 * pal[1][c]) / 3;
    uint32_t cbits = 0;
    for (int k = 0; k < 16; ++k) {
        int best = 0, bd = 1 << 30;
        for (int i = 0; i < 4; ++i) {
            const int d = (pal[i][0] - t[k][0]) * (pal[i][0] - t[k][0]) + (pal[i][1] - t[k][1]) * (pal[i][1] - t[k][1]) + (pal[i][2] - t[k][2]) * (pal[i][2] - t[k][2]);
            if (d < bd) bd = d, best = i;
        }
        cbits |= uint32_t(best) << (2 * k);
    }
    o[8] = uint8_t(c0), o[9] = uint8_t(c0 >> 8), o[10] = uint8_t(c1), o[11] = uint8_t(c1 >> 8);
    for (int i = 0; i < 4; ++i) o[12 + i] = uint8_t(cbits >> (8 * i));
}
void convert_hud(const fs::path& wii, const fs::path& media, const fs::path& dir) {
    const Bytes gb = read_file(wii / "spr" / "ANIME_GAME.gvx");
    const View g{gb.data(), gb.size()};
    const bool ninja = g_mode == "ninja";
    // The magazine's round icons: the Wii's HUD rows (0x803e8ab0 + weapon id * 0x18, the arcade's 0x2453B0: +0 / +4 / +8
    // size and spacing, +0x0C bar style, +0x10 ?, +0x14 the round's sprite, set 0x114 = ANIME_GAME). The arcade has
    // rows for ids 0-36 only (the Wii's ids read past them: garbage, a blue box).
    const Bytes db = read_file(wii.parent_path() / "sys" / "main.dol");
    const View dv{db.data(), db.size()};
    auto doff = [&](uint32_t a) -> size_t {
        for (int i = 0; i < 18; ++i) {
            const uint32_t o = dv.be32(4 * i), at = dv.be32(0x48 + 4 * i), n = dv.be32(0x90 + 4 * i);
            if (n && a >= at && a - at < n) return o + (a - at);
        }
        throw Bad("main.dol: address not in the program");
    };
    constexpr uint32_t kRows = 0x803e8ab0u;
    const uint32_t wid = ninja ? 43 : 39;
    if (dv.be32(doff(kRows + 25 * 0x18)) != 0x41000000u || dv.be32(doff(kRows + 25 * 0x18 + 0x0C)) != 1 ||
        (dv.be32(doff(kRows + wid * 0x18 + 0x14)) >> 16) != 0x114)
        throw Bad("main.dol: no HUD rows at their place");
    uint32_t row[6];
    for (uint32_t k = 0; k < 6; ++k) row[k] = dv.be32(doff(kRows + wid * 0x18 + 4 * k));
    const uint32_t ntex = g.be32(0), toff = g.be32(4), nspr = g.be32(8), soff = g.be32(12);
    std::vector<Rgba> spr;
    for (uint32_t idx : {ninja ? 0x00u : 0x17u, ninja ? 0x16u : 0x18u, row[5] & 0xFFFFu}) {
        if (idx >= nspr) throw Bad("Wii sprite missing");
        const size_t r = size_t(soff) + idx * 0x20u;
        const uint32_t t = g.be32(r);
        if (t >= ntex) throw Bad("damaged Wii sprite record");
        const size_t at = size_t(toff) + 4u * ntex + g.be32(toff + 4u * t) + 16u;
        if (g.be32(at) != 0x47565254) throw Bad("unexpected Wii sprite texture");  // "GVRT"
        Rgba s = gx_sprite(g.sub(at + 16, g.n - at - 16), g.u8(at + 11), g.be16(at + 12), g.be16(at + 14), g.be16(r + 24),
                           g.be16(r + 26), g.be16(r + 28), g.be16(r + 30));
        if (spr.empty())  // the name: alpha from brightness
            for (size_t k = 0; k < s.px.size(); k += 4) s.px[k + 3] = std::max({s.px[k], s.px[k + 1], s.px[k + 2]});
        if (spr.size() == 2 && s.w > 3 * s.h) {
            // A whole gauge (the water tank, 130 x 20) where the arcade draws one icon a round: a slice of it a round,
            // side by side (spacing = its width), the full tank for a full magazine
            const uint32_t mag = dv.be32(doff(0x803e7350u + wid * 0x64u + 4));
            const int sw = std::max(2, int((uint32_t(s.w) + std::max(mag, 1u) - 1) / std::max(mag, 1u)));
            // Each slice 2 texels wider on both sides (the tank is the same all along): neighbouring rounds overlap, no
            // dark seams between them where filtering or the reload's moving rounds open a gap (user).
            constexpr int kPad = 2;
            const int cw = std::min(sw + 2 * kPad, int(s.w));
            Rgba cut{cw, s.h, {}};
            const int sx0 = (s.w - cw) / 2;
            for (int y = 0; y < s.h; ++y)
                cut.px.insert(cut.px.end(), s.px.begin() + (ptrdiff_t(y) * s.w + sx0) * 4, s.px.begin() + (ptrdiff_t(y) * s.w + sx0 + cw) * 4);
            const float adv = float(sw), off = -float(sw) / 2 - float(cw - sw) / 2;  // (the Wii's +4: minus half its 16-unit round)
            std::memcpy(&row[0], &adv, 4);
            std::memcpy(&row[1], &off, 4);
            s = std::move(cut);
        }
        // (A round icon -- the shuriken's 32 x 32 star -- stays as it is: drawn at the row's 16-unit spacing the stars
        // overlap and fill the bar's height, as in the user's Wii picture; hooks.cpp wii_hud_rounds caps the count.
        // Its row's y offset (+8, the arcade's rows: -5 .. 4, + = down) moves it down to the bar's middle as there.)
        else if (spr.size() == 2 && s.w == s.h && s.w > 24) {
            const float dy = 2.0f;
            std::memcpy(&row[2], &dy, 4);
        }
        spr.push_back(std::move(s));
    }
    Bytes a = read_file(media / "spr_anime_game.xts");
    const View av{a.data(), a.size()};
    const uint32_t xpr = av.le32(4), atex = av.le32(8), lst = av.le32(12), aspr = av.le32(16), arec = av.le32(20);
    if (av.le32(xpr) != 0x30525058 || atex != 11 || arec + aspr * 0x20 != lst) throw Bad("unexpected spr_anime_game.xts");
    constexpr int kTex = 10, kSize = 1024;
    const size_t th = xpr + 12 + 20 * kTex;
    if (av.le32(th + 12) != 0x0aa10f2a) throw Bad("unexpected spr_anime_game.xts texture");
    const size_t data = xpr + av.le32(xpr + 8) + av.le32(th + 4);
    av.need(data, size_t(kSize) * kSize);
    // placed at record rows 600+ (empty), x 0, 96, ... (on the 4-texel block grid, apart)
    Bytes recs;
    int x = 0;
    const int y0 = 600;
    for (const Rgba& s : spr) {
        // stored row of sprite row r: kSize - 1 - (y0 + r); blocks over that span
        const int top = kSize - y0 - s.h, bot = kSize - 1 - y0;  // stored rows
        for (int by = top / 4 * 4; by <= bot; by += 4)
            for (int bx = x; bx < x + s.w; bx += 4) {
                uint8_t t[16][4] = {};
                for (int k = 0; k < 16; ++k) {
                    const int sx = bx + k % 4 - x, sr = by + k / 4, sy = kSize - 1 - sr - y0;
                    if (sx >= 0 && sx < s.w && sy >= 0 && sy < s.h) std::memcpy(t[k], s.px.data() + (size_t(sy) * size_t(s.w) + size_t(sx)) * 4, 4);
                }
                dxt5_block(t, a.data() + data + (size_t(by / 4) * (kSize / 4) + size_t(bx / 4)) * 16);
            }
        put32(recs, kTex);
        put32(recs, 0);
        for (float f : {float(x) / kSize, float(y0) / kSize, float(x + s.w) / kSize, float(y0 + s.h) / kSize}) {
            uint32_t u;
            std::memcpy(&u, &f, 4);
            put32(recs, u);
        }
        for (int v : {x, y0, x + s.w, y0 + s.h}) recs.push_back(uint8_t(v)), recs.push_back(uint8_t(v >> 8));
        x += (s.w + 3) / 4 * 4 + 32;
    }
    a.insert(a.begin() + ptrdiff_t(lst), recs.begin(), recs.end());
    const uint32_t grow = uint32_t(recs.size());
    for (auto [o, v] : {std::pair<size_t, uint32_t>{4, xpr + grow}, {12, lst + grow}, {16, aspr + uint32_t(spr.size())}})
        std::memcpy(a.data() + o, &v, 4);
    std::ofstream f(dir / "spr_anime_game.xts", std::ios::binary);
    f.write(reinterpret_cast<const char*>(a.data()), std::streamsize(a.size()));
    std::ofstream h(dir / "hud.txt");
    h << std::hex << (0x1130000u | aspr) << ' ' << (0x1130000u | (aspr + 1)) << '\n';
    h << "row";  // (its round sprite the one added here)
    for (int k = 0; k < 5; ++k) h << ' ' << row[k];
    h << ' ' << (0x1130000u | (aspr + 2)) << '\n';
    if (!f || !h) throw Bad("can't write spr_anime_game.xts");
}

// The mode's weapon, as the Wii gives it to every player at a mission's start: Ninja mode's SHURIKEN (weapon 43),
// Paradise mode's WATERGUN (weapon 39), from the Wii program's weapon tables (USA main.dol, the import checks its
// SHA-1): parameters 0x803e7350 + id * 0x64 (the arcade's layout, 0x244000), types 0x803e8480 + id * 0x24 (+0 the
// name, checked). Written to weapon.txt as "id word0 .. word24" (hex) in the arcade's terms: the timing word +0x18
// doubled (the Wii halves it: arcade 0x14 = Wii 0xa for the crossbow), the class (+0x60) the crossbow's, 6 (the Wii's
// classes 7-10 are its new weapons; the arcade's motions go by class). hooks.cpp serves it to the game.
void convert_weapon(const fs::path& wii, const fs::path& dir) {
    const Bytes d = read_file(wii.parent_path() / "sys" / "main.dol");
    const View v{d.data(), d.size()};
    auto off = [&](uint32_t a) -> size_t {
        for (int i = 0; i < 18; ++i) {
            const uint32_t o = v.be32(4 * i), at = v.be32(0x48 + 4 * i), n = v.be32(0x90 + 4 * i);
            if (n && a >= at && a - at < n) return o + (a - at);
        }
        throw Bad("main.dol: address not in the program");
    };
    const bool ninja = g_mode == "ninja";
    const uint32_t id = ninja ? 43 : 39;
    const char* want = ninja ? "SHURIKEN" : "WATERGUN";
    const size_t name = off(v.be32(off(0x803e8480u + id * 0x24u)));
    if (std::strncmp(reinterpret_cast<const char*>(d.data()) + name, want, std::strlen(want) + 1) != 0)
        throw Bad(std::string("main.dol: no ") + want + " at its place");
    std::ofstream f(dir / "weapon.txt");
    f << std::hex << id;
    const size_t prm = off(0x803e7350u + id * 0x64u);
    for (uint32_t k = 0; k < 25; ++k) {
        uint32_t w = v.be32(prm + 4 * k);
        if (k == 0x18 / 4) w *= 2;
        if (k == 0x60 / 4) w = 6;
        f << ' ' << w;
    }
    f << '\n';
    // Its shot, by the weapon's class (+0x60): the projectile look (0x40 each: +0x0C trail kind, +0x10 / +0x28 / +0x2C /
    // +0x30 trail, +0x38 flying object, -1 none) and motion (0x3C each; words 11-14 are code addresses: the shuriken's spin is Wii code) tables, the
    // arcade's 0x20C730 / 0x20C280 with the Wii's classes 7-10 put in (crossbow class 6 alike: its arrow object checks the
    // place). Paradise's water guns: no object, a light blue trail; Ninja's shuriken: the matrix_dangan (its star).
    const uint32_t cls = v.be32(prm + 0x60);
    if (v.be32(off(0x803ae528u + 6 * 0x40 + 0x38)) != 0x100a4 || cls < 7 || cls > 10)
        throw Bad("main.dol: no projectile table at its place");
    f << "shot";
    for (uint32_t k = 0; k < 16; ++k) f << ' ' << v.be32(off(0x803ae528u + cls * 0x40 + 4 * k));
    for (uint32_t k = 0; k < 11; ++k) f << ' ' << v.be32(off(0x803adf88u + cls * 0x3c + 4 * k));
    f << '\n';
    // Paradise's sniper sections: the Wii hands out its weapon 41 there (0x800e7d6c: mode 1 -> 0x29, else 0x1b, the
    // CAC80) -- the CAC80 with a water shot (class 9 = the arcade's sniper class 8 with the water trail) and the water
    // gun's name, sprites and sounds. Its shot, for the arcade's class 8.
    if (!ninja) {
        const size_t p41 = off(0x803e7350u + 41u * 0x64u);
        const uint32_t c41 = v.be32(p41 + 0x60);
        const size_t n41 = off(v.be32(off(0x803e8480u + 41u * 0x24u)));
        if (c41 == 9 && std::strncmp(reinterpret_cast<const char*>(d.data()) + n41, "WATERGUN", 9) == 0) {
            f << "snipe";
            for (uint32_t k = 0; k < 16; ++k) f << ' ' << v.be32(off(0x803ae528u + c41 * 0x40 + 4 * k));
            for (uint32_t k = 0; k < 11; ++k) f << ' ' << v.be32(off(0x803adf88u + c41 * 0x3c + 4 * k));
            f << '\n';
        }
    }
    if (!f) throw Bad("can't write weapon.txt");
}

bool convert(const fs::path& wii, const fs::path& media, const fs::path& xbe, const fs::path& out, const std::string& mode,
             std::string* error) {
    g_mode = mode;
    std::error_code ec;
    const fs::path tmp = out.string() + ".new";
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    try {
        const Xbe x(xbe);
        // A set that fails is left out (its enemies stay the arcade's); the others go on.
        int made = 0;
        std::map<uint32_t, std::vector<int>> patches, tono_patches;
        // The arcade skeleton's proportions: the Wii guerrilla set's first model (the same joints as the arcade's).
        std::map<int, std::array<float, 3>> ref;
        try {
            const Bytes g = read_file(wii / "mdl" / "ninja" / "objset_chr_guerrilla.gos");  // (the male ninja, either mode)
            const auto ge = set_entries(g);
            if (!ge.empty()) ref = NN(ge[0].second.sub(0x40, ge[0].second.n - 0x40)).joints();
        } catch (const std::exception&) {
        }
        for (const SetSpec& spec : set_specs()) {
            if (spec.gos && !fs::exists(wii / "mdl" / g_mode / (std::string("objset_chr_") + spec.gos + ".gos"), ec)) continue;  // (not this mode's)
            try {
                std::map<uint32_t, std::vector<int>> p;
                convert_set(wii, media, x, tmp, spec, p, ref);
                (spec.out ? tono_patches : patches).insert(p.begin(), p.end());
                if (spec.out) continue;
                ++made;
                still_face(media, tmp, spec.name);
            } catch (const std::exception& e) {
                std::fprintf(stderr, "[ninja] %s: not converted (%s)\n", spec.out ? spec.out : spec.name, e.what());
                for (const char* pre : {"mdl_chr_", "tex_chr_"}) fs::remove(tmp / (std::string(pre) + (spec.out ? spec.out : spec.name) + ".bin"), ec);
            }
        }
        if (!made) throw Bad("no enemy set converted");
        // The stage props and common objects (a set that fails stays the arcade's).
        for (const PropJob& job : prop_jobs()) {
            try {
                convert_props(wii, media, tmp, job);
            } catch (const std::exception& e) {
                std::fprintf(stderr, "[ninja] %s: not converted (%s)\n", job.arcade, e.what());
                for (const char* pre : {"mdl_", "tex_"}) fs::remove(tmp / (std::string(pre) + job.arcade + ".bin"), ec);
            }
        }
        try {
            convert_voices(wii, media, tmp);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[ninja] voices: not converted (%s)\n", e.what());
            fs::remove_all(tmp / "voice", ec);
        }
        try {
            convert_sounds(wii, media, tmp);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[ninja] sounds (cries, water gun): not converted (%s)\n", e.what());
            fs::remove(tmp / "snd_gen.bin", ec);
        }
        try {
            convert_hud(wii, media, tmp);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[ninja] weapon HUD: not converted (%s)\n", e.what());
            fs::remove(tmp / "spr_anime_game.xts", ec);
            fs::remove(tmp / "hud.txt", ec);
        }
        try {
            convert_weapon(wii, tmp);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[ninja] weapon: not converted (%s)\n", e.what());
        }
        for (const auto& [file, pm] : {std::pair<const char*, const std::map<uint32_t, std::vector<int>>*>{"bones.txt", &patches},
                                       {"bones_swat_tono.txt", &tono_patches}}) {
            std::ofstream f(tmp / file);  // (entry address, the bones: patch_program / media_name)
            for (const auto& [e, b] : *pm) {
                f << e;
                for (int a : b) f << ' ' << a;
                f << '\n';
            }
            if (!f) throw Bad(std::string("can't write ") + file);
        }
        std::ofstream(tmp / "version.txt") << kVersion << '\n';
    } catch (const std::exception& e) {
        fs::remove_all(tmp, ec);
        if (error) *error = e.what();
        return false;
    }
    fs::remove_all(out, ec);
    fs::rename(tmp, out, ec);
    if (ec && error) *error = ec.message();
    return !ec;
}

bool hud_texture(std::vector<uint8_t>& now, std::vector<uint8_t>& orig) {
    const fs::path dir = overlay_dir();
    std::error_code ec;
    if (dir.empty() || !fs::exists(dir / "spr_anime_game.xts", ec)) return false;
    auto tex10 = [](const fs::path& p, std::vector<uint8_t>& out) {
        const Bytes a = read_file(p);
        const View v{a.data(), a.size()};
        const uint32_t xpr = v.le32(4);
        const size_t at = xpr + size_t(v.le32(xpr + 8)) + v.le32(xpr + 12 + 20 * 10 + 4);
        v.need(at, 1024 * 1024);
        out.assign(a.begin() + ptrdiff_t(at), a.begin() + ptrdiff_t(at + 1024 * 1024));
    };
    try {
        tex10(dir / "spr_anime_game.xts", now);
        tex10(game_dir() / "media" / "spr_anime_game.xts", orig);
    } catch (const std::exception&) {
        return false;
    }
    return true;
}

namespace {
using BoneLists = std::map<uint32_t, std::vector<uint32_t>>;  // part list entry -> its bones
BoneLists read_bones(const fs::path& file) {
    BoneLists r;
    std::ifstream f(file);
    std::string line;
    while (std::getline(f, line)) {
        std::istringstream ss(line);
        uint32_t e = 0;
        std::vector<uint32_t> b;
        ss >> e;
        for (int a; ss >> a;) b.push_back(uint32_t(a));
        if (b.empty() || b.size() > 4 || e < 0x10000 || e >= 0x800000) continue;
        r[e] = std::move(b);
    }
    return r;
}
void set_bones(const BoneLists& l) {
    // (a part list entry: +8 object, +12 bone count, +16 the bones; in the program's data, RAM)
    for (const auto& [e, b] : l) {
        const uint32_t cnt = uint32_t(b.size());
        std::memcpy(g_mem + e + 12, &cnt, 4);
        std::memcpy(g_mem + e + 16, b.data(), 4 * b.size());
    }
}
std::mutex g_bones_m;
BoneLists g_bones, g_tono_bones, g_tono_undo;  // (undo: the entries the lord's set changes, as the normal set has them)
std::atomic<bool> g_tono{false};
}  // namespace

void patch_program() {
    static std::once_flag once;
    std::call_once(once, [] {
        const fs::path dir = overlay_dir();
        if (dir.empty()) return;
        std::lock_guard<std::mutex> lk(g_bones_m);
        g_bones = read_bones(dir / "bones.txt");
        g_tono_bones = read_bones(dir / "bones_swat_tono.txt");
        for (const auto& [e, b] : g_tono_bones) {
            auto& u = g_tono_undo[e];
            if (const auto it = g_bones.find(e); it != g_bones.end()) u = it->second;
            else {  // (as in the program)
                uint32_t cnt = 0;
                std::memcpy(&cnt, g_mem + e + 12, 4);
                u.resize(std::min<uint32_t>(cnt, 4));
                std::memcpy(u.data(), g_mem + e + 16, 4 * u.size());
            }
        }
        set_bones(g_bones);
        std::fprintf(stderr, "[ninja] %zu part bone lists set\n", g_bones.size());
    });
}

// Ninja's mission 2 (stage id 1, game work +0x2C = 0x45848C, set when the mission's files load): the swat set with
// the lord in place of the kunoichi, as the Wii loads it; its part bone lists swapped in with it (and back after).
std::string media_name(const std::string& name) {
    if (name != "mdl_chr_swat.bin" && name != "tex_chr_swat.bin") return name;
    const fs::path dir = overlay_dir();
    std::error_code ec;
    const std::string alt = name.substr(0, 12) + "_tono.bin";
    if (dir.empty() || !fs::is_regular_file(dir / alt, ec)) return name;
    patch_program();
    uint32_t stage = 0;
    std::memcpy(&stage, g_mem + 0x45848C, 4);
    const bool tono = stage == 1;
    std::lock_guard<std::mutex> lk(g_bones_m);
    if (name[0] == 'm' && tono != g_tono.load()) {  // (the bones go with the models)
        set_bones(tono ? g_tono_bones : g_tono_undo);
        g_tono = tono;
        std::fprintf(stderr, "[ninja] swat set: %s\n", tono ? "the lord (mission 2)" : "the kunoichi");
    }
    return tono ? alt : name;
}
bool swat_tono() { return g_tono.load(); }

fs::path overlay_dir() {
    static std::once_flag once;
    static fs::path dir;
    std::call_once(once, [] {
#ifndef GSQUAD_WII
        return;  // (left out of this build: CMake option GSQUAD_WII)
#endif
        const char* m = std::getenv("GSQUAD_GAME_MODE");
        const std::string mode = m ? m : "";
        if (mode != "ninja" && mode != "paradise") return;
        const char* what = mode == "ninja" ? "Ninja" : "Paradise";
        std::error_code ec;
        const fs::path out = fs::path("work/wiidata") / mode;
        if (!fs::exists("work/wiidata/import.txt", ec)) {
            std::fprintf(stderr, "[ninja] %s mode is on but the Wii content isn't imported (Game files page): arcade enemies\n", what);
            return;
        }
        int have = 0;
        std::ifstream(out / "version.txt") >> have;
        if (have != kVersion) {
            std::string err;
            const fs::path game = game_dir();
            if (!convert("work/wiidata/files", game / "media", game / "vsg.xbe", out, mode, &err)) {
                std::fprintf(stderr, "[ninja] can't convert the Wii %s enemies (%s): arcade enemies\n", what, err.c_str());
                return;
            }
            std::fprintf(stderr, "[ninja] converted the Wii %s enemies\n", what);
        }
        dir = out;
    });
    return dir;
}
}  // namespace gsq::ninja
