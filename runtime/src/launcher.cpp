#include "gpu/crosshair_image.h"
#include "platform.h"
#include "launcher.h"
#include "i18n.h"
#include "log.h"
#include "netplay.h"
#include "privacy.h"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_internal.h>  // (NavMoveRequestTryWrapping)
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <mutex>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <cctype>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "install.h"
#include "updater.h"
#include "io/cards.h"
#include "io/input.h"
#include "settings.h"
#include "subtitles.h"
#include "theme.h"

namespace gsq::launcher {
namespace {

// A message netplay.cpp makes (in English) in the menu language: a whole message, or one with a name / address /
// number in it.
std::string tr_msg(const std::string& m) {
    struct Pattern { const char* pre; const char* post; const char* fmt; };
    static const Pattern kPatterns[] = {
        {"Waiting for the other player on port ", "", TRN("Waiting for the other player on port %s")},
        {"Connecting to ", "...", TRN("Connecting to %s...")},
        {"", " tried to join with a different version", TRN("%s tried to join with a different version")},
        {"", " joined", TRN("%s joined")},
        {"Couldn't find the address ", "", TRN("Couldn't find the address %s")},
    };
    if (m.empty() || !std::strcmp(i18n::language(), "english")) return m;
    if (const char* t = TR(m.c_str()); std::strcmp(t, m.c_str()) != 0) return t;
    for (const Pattern& p : kPatterns) {
        const size_t a = std::strlen(p.pre), b = std::strlen(p.post);
        if (m.size() > a + b && !m.compare(0, a, p.pre) && !m.compare(m.size() - b, b, p.post)) {
            char buf[512];
            std::snprintf(buf, sizeof buf, TR(p.fmt), m.substr(a, m.size() - a - b).c_str());
            return buf;
        }
    }
    return m;
}
// (The whole messages netplay.cpp makes, listed for tools/i18n_gen.py.)
[[maybe_unused]] const char* const kMessages[] = {
    TRN("The other player left"), TRN("The host closed the lobby"), TRN("Timed out: nothing heard from the other player"),
    TRN("Connection lost"), TRN("The host is running a different version of the game: use the same release"),
    TRN("No answer from the host. Check the address and the port; the host's firewall must allow UDP on that port "
        "(and over the internet, the host's router must forward it)."),
    TRN("Windows networking didn't start"), TRN("Couldn't open a network socket"),
    TRN("The port after ':' isn't a number from 1 to 65535"), TRN("Enter the host's IP address"),
    TRN("The host already has a player"), TRN("The other player went back to the lobby"),
};

// Vulkan is offered only when the build includes it.
bool vulkan_built() {
#ifdef GSQUAD_HAVE_VULKAN
    return true;
#else
    return false;
#endif
}

// Tooltips wrap at a readable width (ImGui's own run on in one line across the screen).
void tooltip(const char* fmt, ...) {
    char buf[2048];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
    ImGui::TextUnformatted(buf);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

void style(float scale) {
    ImGuiStyle& s = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    s.WindowRounding = 0;
    s.FrameRounding = 6;
    s.GrabRounding = 6;
    s.FramePadding = ImVec2(12, 8);
    s.ItemSpacing = ImVec2(12, 10);
    s.WindowPadding = ImVec2(28, 24);
    theme::colors(s);
    s.ScaleAllSizes(scale);
}

// ---------------------------------------------------------------- game art
// The background and the title logo come from the installed game itself (work/fs/media/*.xts, sprite
// files: an XPR0 texture bundle after a small sprite table), read at run time -- nothing of the game is in
// this program (see load_art). The textures are stored upside down. Without an
// install (or with other data) the launcher keeps its plain look.
struct Art {
    SDL_Texture* bg = nullptr;
    SDL_Texture* logo = nullptr;
    int logo_w = 0, logo_h = 0;
    bool tried = false;
    bool stale = false;  // the install folder changed: read again
} g_art;

// DXT1 / DXT5 (block-linear, not swizzled) to RGBA, rows flipped (the textures are stored upside down).
std::vector<uint8_t> decode_dxt(const uint8_t* p, uint32_t w, uint32_t h, bool dxt5) {
    std::vector<uint8_t> out(size_t(w) * h * 4);
    auto c565 = [](uint32_t v, uint8_t* c) {
        c[0] = uint8_t(((v >> 11) & 31) * 255 / 31), c[1] = uint8_t(((v >> 5) & 63) * 255 / 63), c[2] = uint8_t((v & 31) * 255 / 31);
    };
    for (uint32_t by = 0; by < h; by += 4)
        for (uint32_t bx = 0; bx < w; bx += 4) {
            uint8_t alpha[16];
            std::fill(alpha, alpha + 16, uint8_t(255));
            if (dxt5) {
                const uint32_t a0 = p[0], a1 = p[1];
                uint64_t bits = 0;
                for (int i = 0; i < 6; ++i) bits |= uint64_t(p[2 + i]) << (8 * i);
                uint8_t al[8] = {uint8_t(a0), uint8_t(a1)};
                for (int i = 0; i < 6; ++i)
                    al[2 + i] = a0 > a1 ? uint8_t(((6 - i) * a0 + (i + 1) * a1) / 7)
                              : i < 4   ? uint8_t(((4 - i) * a0 + (i + 1) * a1) / 5)
                                        : uint8_t(i == 4 ? 0 : 255);
                for (int k = 0; k < 16; ++k) alpha[k] = al[(bits >> (3 * k)) & 7];
                p += 8;
            }
            const uint32_t c0 = p[0] | (p[1] << 8), c1 = p[2] | (p[3] << 8);
            const uint32_t idx = p[4] | (p[5] << 8) | (p[6] << 16) | (uint32_t(p[7]) << 24);
            uint8_t col[4][3];
            c565(c0, col[0]), c565(c1, col[1]);
            const bool four = c0 > c1 || dxt5;
            for (int c = 0; c < 3; ++c) {
                col[2][c] = four ? uint8_t((2 * col[0][c] + col[1][c]) / 3) : uint8_t((col[0][c] + col[1][c]) / 2);
                col[3][c] = four ? uint8_t((col[0][c] + 2 * col[1][c]) / 3) : 0;
            }
            for (int k = 0; k < 16; ++k) {
                const uint32_t x = bx + uint32_t(k % 4), y = by + uint32_t(k / 4), i = (idx >> (2 * k)) & 3;
                uint8_t* o = out.data() + (size_t(h - 1 - y) * w + x) * 4;
                o[0] = col[i][0], o[1] = col[i][1], o[2] = col[i][2];
                o[3] = !four && i == 3 ? 0 : alpha[k];
            }
            p += 8;
        }
    return out;
}

// One texture of an XPR0 bundle (a game .xts file): DXT1 (0x0C) / DXT5 (0x0F), 2^n x 2^n. Decoded to RGBA (rows
// flipped), or empty if the file, the texture or its format isn't as expected.
std::vector<uint8_t> xpr_texture(const char* path, int want, uint32_t want_cf, uint32_t& w, uint32_t& h) {
    std::vector<uint8_t> d;
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return {};
    uint8_t buf[65536];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) d.insert(d.end(), buf, buf + n);
    std::fclose(f);
    auto rd = [&](size_t o) -> uint32_t {
        if (o + 4 > d.size()) return 0;
        uint32_t v;
        std::memcpy(&v, d.data() + o, 4);
        return v;
    };
    size_t base = 0;
    while (base + 12 <= d.size() && std::memcmp(d.data() + base, "XPR0", 4) != 0) base += 4;
    if (base + 12 > d.size()) return {};
    const size_t hdr = rd(base + 8);
    int index = 0;
    for (size_t off = base + 12; off + 20 <= base + hdr && off + 20 <= d.size(); off += 20, ++index) {
        const uint32_t common = rd(off);
        if (common == 0xffffffffu || (common & 0x00070000u) != 0x00040000u) break;  // not a texture: end
        if (index != want) continue;
        const uint32_t fmt = rd(off + 12), cf = (fmt >> 8) & 0xff;
        w = 1u << ((fmt >> 20) & 15), h = 1u << ((fmt >> 24) & 15);
        const size_t px = base + hdr + rd(off + 4), size = cf == 0x0F ? size_t(w) * h : size_t(w) * h / 2;
        if (cf != want_cf || w > 1024 || h > 1024 || px + size > d.size()) return {};
        return decode_dxt(d.data() + px, w, h, cf == 0x0F);
    }
    return {};
}

void load_art(SDL_Renderer* ren) {
    g_art.tried = true;
    uint32_t w = 0, h = 0;
    // The background: one of the three mission briefings (a map on a desk with a pistol and photos; spr_game_mission*.xts),
    // picked at random each start.
    {
        static const struct { const char* file; int tex; } kBriefings[] = {
            {"work/fs/media/spr_game_mission1.xts", 2}, {"work/fs/media/spr_game_mission2.xts", 0},
            {"work/fs/media/spr_game_mission3.xts", 0}};
        const auto& b = kBriefings[SDL_GetTicksNS() % std::size(kBriefings)];
        std::vector<uint8_t> bg = xpr_texture(b.file, b.tex, 0x0C, w, h);
        if (!bg.empty() && w == 512 && h == 512)
            if (SDL_Texture* t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, int(w), int(h))) {
                SDL_UpdateTexture(t, nullptr, bg.data(), int(w) * 4);
                SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
                SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
                g_art.bg = t;
            }
    }
    // The logo: the green "GHOST SQUAD" in the lower part of the title's logo sheet (a red blurred copy sits above it).
    std::vector<uint8_t> lg = xpr_texture("work/fs/media/spr_title.xts", 6, 0x0F, w, h);
    if (!lg.empty() && w == 512 && h == 512) {
        int x0 = int(w), y0 = int(h), x1 = -1, y1 = -1;
        for (int y = int(h) * 2 / 5; y < int(h); ++y)
            for (int x = 0; x < int(w); ++x)
                if (lg[(size_t(y) * w + size_t(x)) * 4 + 3] > 100)
                    x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
        if (x1 >= x0 && y1 >= y0) {
            x0 = std::max(0, x0 - 4), y0 = std::max(0, y0 - 4), x1 = std::min(int(w) - 1, x1 + 4), y1 = std::min(int(h) - 1, y1 + 4);
            const int tw = x1 - x0 + 1, th = y1 - y0 + 1;
            if (SDL_Texture* t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, tw, th)) {
                SDL_UpdateTexture(t, nullptr, lg.data() + (size_t(y0) * w + size_t(x0)) * 4, int(w) * 4);
                SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
                SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
                g_art.logo = t, g_art.logo_w = tw, g_art.logo_h = th;
            }
        }
    }
    std::fprintf(stderr, "[launcher] game art: background %s, logo %s\n", g_art.bg ? "yes" : "no",
                 g_art.logo ? "yes" : "no");
}

// The background fills the window (cropped, not stretched), darkened so the settings stay readable.
void draw_background(SDL_Renderer* ren) {
    if (!g_art.bg) return;
    int ow = 0, oh = 0;
    SDL_GetCurrentRenderOutputSize(ren, &ow, &oh);
    if (ow <= 0 || oh <= 0) return;
    SDL_SetRenderScale(ren, 1.0f, 1.0f);
    const float side = float(std::max(ow, oh));
    const SDL_FRect dst{(float(ow) - side) / 2, (float(oh) - side) / 2, side, side};
    SDL_RenderTexture(ren, g_art.bg, nullptr, &dst);
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, 4, 8, 5, 175);  // (dark enough for the settings over the bright map)
    SDL_RenderFillRect(ren, nullptr);
    // The bottom strip (PLAY / Quit and the settings line) darker, fading in, so its small text stays readable.
    const float y0 = float(oh) * 0.80f, y1 = float(oh) * 0.90f;
    const SDL_FColor clear{0.01f, 0.03f, 0.02f, 0.0f}, dark{0.01f, 0.03f, 0.02f, 0.82f};
    const SDL_Vertex v[8] = {{{0, y0}, clear, {}}, {{float(ow), y0}, clear, {}}, {{0, y1}, dark, {}}, {{float(ow), y1}, dark, {}},
                             {{0, float(oh)}, dark, {}}, {{float(ow), float(oh)}, dark, {}}};
    const int idx[12] = {0, 1, 2, 1, 3, 2, 2, 3, 4, 3, 5, 4};
    SDL_RenderGeometry(ren, nullptr, v, 6, idx, 12);
}

// ---------------------------------------------------------------- controls page
// "Set" / "+": the next key, mouse button or gamepad button pressed becomes the binding.
struct Capture {
    int player = -1, action = -1;
    bool append = false;
    Uint64 since = 0;  // ignore the click that started it
} g_cap;
// Any key can be bound, Esc too (it used to cancel: issue #35), and so can mouse buttons -- so nothing pressed
// cancels: the capture ends by itself after a few seconds, counted down in the prompt.
constexpr Uint64 kCaptureMs = 5000;
std::string capture_prompt() {
    const Uint64 left = kCaptureMs - std::min(kCaptureMs, SDL_GetTicks() - g_cap.since);
    char b[160];
    std::snprintf(b, sizeof b, TR("Press a key, mouse or gamepad button (cancels in %d s)"), int((left + 999) / 1000));
    return b;
}
std::vector<SDL_Gamepad*> g_pads;

std::string pretty(const std::string& tok) {
    const size_t c = tok.find(':');
    if (c == std::string::npos) return tok;
    const std::string k = tok.substr(0, c), n = tok.substr(c + 1);
    if (k == "key") return n;
    if (k == "mouse") {  // (a Nunchuk's, on a Wiimote)
        if (n == "c" || n == "z") return TR("Nunchuk ") + std::string(1, char(std::toupper(n[0])));
        static const char* const kStick[][2] = {{"nup", TRN("up")}, {"ndown", TRN("down")}, {"nleft", TRN("left")}, {"nright", TRN("right")}};
        for (const auto& st : kStick)
            if (n == st[0]) return std::string(TR("Nunchuk stick ")) + TR(st[1]);
        return TR("Mouse ") + n;
    }
    if (k == "pad") return TR("Pad ") + n;
    return tok;
}
std::string pretty_list(const std::string& s) {
    std::string out;
    size_t i = 0;
    while (i < s.size()) {
        size_t j = s.find(',', i);
        if (j == std::string::npos) j = s.size();
        if (!out.empty()) out += ", ";
        out += pretty(s.substr(i, j - i));
        i = j + 1;
    }
    return out.empty() ? std::string(TR("(none)")) : out;
}
// An aim device's label (io::input::aim_devices, English) in the menu language: a whole label, or a device's own name
// with its English " (kind)" tail.
std::string device_label(const std::string& en) {
    if (const char* t = TR(en.c_str()); t != en.c_str()) return t;
    const size_t k = en.rfind(" (");
    return k == std::string::npos ? en : en.substr(0, k) + TR(en.substr(k));
}
std::string key_of(int p, const char* what) { return "p" + std::to_string(p + 1) + "_" + what; }

// An input event while capturing -> the binding text (empty: not a bindable input).
std::string captured(const SDL_Event& e) {
    switch (e.type) {
        case SDL_EVENT_KEY_DOWN: return std::string("key:") + SDL_GetKeyName(e.key.key);
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            switch (e.button.button) {
                case SDL_BUTTON_LEFT: return "mouse:left";
                case SDL_BUTTON_RIGHT: return "mouse:right";
                case SDL_BUTTON_MIDDLE: return "mouse:middle";
                case SDL_BUTTON_X1: return "mouse:x1";
                case SDL_BUTTON_X2: return "mouse:x2";
                default: return "";
            }
        case SDL_EVENT_JOYSTICK_BUTTON_DOWN:  // a joystick aim device (not a gamepad): its buttons are the device's
            if (SDL_IsGamepad(e.jbutton.which)) return "";
            if (const char* n = io::input::device_button_name(e.jbutton.button)) return std::string("mouse:") + n;
            return "";
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            return std::string("pad:") + SDL_GetGamepadStringForButton(SDL_GamepadButton(e.gbutton.button));
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            if (e.gaxis.value > 20000 && e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) return "pad:lefttrigger";
            if (e.gaxis.value > 20000 && e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) return "pad:righttrigger";
            return "";
        default: return "";
    }
}

// Capture targets with player 2: the cabinet buttons (Controls page) and 3, the fast-forward key (Cheats).
// (4: Exit, quits the game at once.)
const char* cabinet_key(int c) {
    return c == 0 ? "test" : c == 1 ? "service" : c == 2 ? "pause" : c == 3 ? "fast_forward" : "exit";
}

void controls_page(float label_w) {
    // Controller API (Windows), gamepad aim speed, ...
    for (const auto& o : settings::options()) {
        if (std::strcmp(o.section, "Controls") || o.choices.empty() || !*o.label) continue;
        if (!std::strncmp(o.key, "p1_", 3) || !std::strncmp(o.key, "p2_", 3)) continue;  // (in the player blocks)
        if ((!std::strcmp(o.key, "recoil_ms") || !std::strcmp(o.key, "damage_ms")) && (settings::get("outputs") == "0" || settings::get("outputs") == "reaper")) continue;
        ImGui::PushID(o.key);
        const std::string cur = settings::get(o.key);
        const char* lab = cur.c_str();
        for (const auto& c : o.choices)
            if (cur == c.value) lab = TR(c.label);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR(o.label));
        ImGui::SameLine(label_w);
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##opt", lab)) {
            for (const auto& c : o.choices)
                if (ImGui::Selectable(TR(c.label), cur == c.value)) settings::set(o.key, c.value);
            ImGui::EndCombo();
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) tooltip("%s", TR(o.help));
        ImGui::PopID();
        if (!std::strcmp(o.key, "calibration")) {
            // The calibrations the game-start calibration screen saved (hooks.cpp aim_calibrated): a line
            // "p<player> x y" each; a player's reset button takes theirs out (the file goes with the last one).
            static const std::string cal = [] {
                const char* e = std::getenv("GSQUAD_HDD_DIR");
                return std::string(e && *e ? e : "work/hdd") + "/aim_calibration.txt";
            }();
            std::string lines[2];
            if (std::FILE* f = std::fopen(cal.c_str(), "r")) {
                char buf[64];
                while (std::fgets(buf, sizeof buf, f))
                    if (buf[0] == 'p' && (buf[1] == '0' || buf[1] == '1')) lines[buf[1] - '0'] = buf;
                std::fclose(f);
            }
            ImGui::Dummy(ImVec2(label_w - ImGui::GetStyle().ItemSpacing.x, 0));
            ImGui::SameLine(label_w);
            for (int p = 0; p < 2; ++p) {
                const bool saved = !lines[p].empty();
                ImGui::PushID(p);
                ImGui::BeginDisabled(!saved);
                if (ImGui::Button(p ? TR("Reset P2 aim") : TR("Reset P1 aim"))) {
                    lines[p].clear();
                    std::error_code ec;
                    if (lines[0].empty() && lines[1].empty()) std::filesystem::remove(cal, ec);
                    else if (std::FILE* f = std::fopen(cal.c_str(), "w")) {
                        std::fputs((lines[0] + lines[1]).c_str(), f);
                        std::fclose(f);
                    }
                }
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_AllowWhenDisabled))
                    tooltip(TR("Player %d: %s"), p + 1,
                            saved ? TR("forgets the calibration saved from the calibration screen: aiming goes back to "
                                    "default (the test menu's GUN ADJUSTMENT).")
                                  : TR("no calibration saved: aiming is default (the test menu's GUN ADJUSTMENT)."));
                ImGui::SameLine();
                ImGui::TextDisabled("%s", saved ? TR("calibrated") : TR("not calibrated"));  // (the button greyed: nothing to reset)
                ImGui::PopID();
                if (p == 0) {  // (player 2's on the same line if it fits: longer texts in other languages)
                    const ImGuiStyle& st = ImGui::GetStyle();
                    const float need = 2.0f * st.ItemSpacing.x + ImGui::CalcTextSize(TR("Reset P2 aim")).x + st.FramePadding.x * 2 +
                                       st.ItemSpacing.x + std::max(ImGui::CalcTextSize(TR("calibrated")).x, ImGui::CalcTextSize(TR("not calibrated")).x);
                    ImGui::SameLine(0.0f, 2.0f * st.ItemSpacing.x);
                    if (ImGui::GetContentRegionAvail().x < need - 2.0f * st.ItemSpacing.x) {
                        ImGui::NewLine();
                        ImGui::Dummy(ImVec2(label_w - st.ItemSpacing.x, 0));
                        ImGui::SameLine(label_w);
                    }
                }
            }
        }
    }
    static std::vector<io::input::Device> devices;
    static bool raw_ok = true;
    static std::vector<std::string> denied;
    static Uint64 scanned = 0;
    if (!scanned || SDL_GetTicks() - scanned > 3000) {  // devices come and go
        devices = io::input::aim_devices();
        io::input::raw_device_names(&raw_ok);
        denied = io::input::unopenable_devices();
        scanned = SDL_GetTicks();
    }
    // In a netplay lobby each PC has one player, played with the Player 1 controls (whichever side they took).
    const bool one_player = netplay::status().state == netplay::State::Connected;
    for (int p = 0; p < (one_player ? 1 : 2); ++p) {
        ImGui::Spacing();
        ImGui::SeparatorText(one_player ? TR("Your controls (netplay)") : p == 0 ? TR("Player 1") : TR("Player 2"));
        ImGui::PushID(p);
        // Aim device
        const std::string aim = settings::get(key_of(p, "aim").c_str());
        std::string aim_label = aim;
        for (const auto& d : devices)
            if (d.id == aim) aim_label = device_label(d.label);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR("Aiming device"));
        ImGui::SameLine(label_w);
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##aim", aim_label.c_str())) {
            for (const auto& d : devices)
                if (ImGui::Selectable(device_label(d.label).c_str(), d.id == aim)) settings::set(key_of(p, "aim").c_str(), d.id);
            ImGui::EndCombo();
        }
        if (aim == "none") {  // (the player is off: no gamepad, settings or buttons to show)
            ImGui::SetCursorPosX(label_w);
            ImGui::TextColored(ImVec4(0.62f, 0.66f, 0.74f, 1.0f), "%s", TR("This player is off: no aiming and no buttons."));
            ImGui::PopID();
            continue;
        }
        // Gamepad slot
        const std::string pad = settings::get(key_of(p, "pad").c_str());
        auto pad_label = [](int slot) {
            if (slot == 0) return std::string(TR("None"));
            std::string l = TR("Gamepad ") + std::to_string(slot);
            if (slot >= 1 && slot <= int(g_pads.size())) l += std::string(" - ") + SDL_GetGamepadName(g_pads[size_t(slot - 1)]);
            else l += TR(" (not connected)");
            return l;
        };
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR("Gamepad"));
        ImGui::SameLine(label_w);
        ImGui::SetNextItemWidth(-1);
        if (ImGui::BeginCombo("##pad", pad_label(std::atoi(pad.c_str())).c_str())) {
            for (int n = 1; n <= 5; ++n) {  // (None, 0, last: no gamepad for this player)
                const int s = n % 5;
                if (ImGui::Selectable(pad_label(s).c_str(), std::atoi(pad.c_str()) == s))
                    settings::set(key_of(p, "pad").c_str(), std::to_string(s));
            }
            ImGui::EndCombo();
        }
        const bool shared_pad = !one_player && settings::players_share_pad();
        if (shared_pad) {  // (both players on one gamepad: player 1's rumble / trigger settings for it)
            ImGui::SetCursorPosX(label_w);
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s",
                               p == 0 ? TR("This gamepad is also selected for player 2.")
                                      : TR("This gamepad is also selected for player 1: player 1's rumble and adaptive trigger settings are used for it."));
            ImGui::PopTextWrapPos();
        }
        // Stick settings: only while this player aims with a gamepad stick (the aim speed also for keys); the mouse
        // sensitivity only while they aim with a mouse (the system one or a separate one, not a light gun / Wiimote).
        const bool stick = aim == "pad" || aim == "pad_left";
        const bool mouse = aim == "mouse" || (aim.rfind("raw:", 0) == 0 && aim_label.size() >= 5 &&
                                              aim_label.compare(aim_label.size() - 5, 5, "(raw)") == 0);
        // (Absolute stick mode: the stick's position is the aim -- no speed, dead zone or response.)
        const bool absolute = stick && settings::get(key_of(p, "pad_mode").c_str()).rfind("absolute", 0) == 0;
        const bool gyro_on = settings::get(key_of(p, "gyro").c_str()) == "1";
        // (No gyro rows for a connected gamepad without a gyro, e.g. an Xbox pad; not connected: shown.)
        const bool no_gyro = [&] {
            const int slot = std::atoi(pad.c_str());
            return slot >= 1 && slot <= int(g_pads.size()) && !SDL_GamepadHasSensor(g_pads[size_t(slot - 1)], SDL_SENSOR_GYRO);
        }();
        // (Adaptive triggers: not for a connected gamepad other than a DualSense; not connected: shown.)
        const bool no_dualsense = [&] {
            const int slot = std::atoi(pad.c_str());
            return slot >= 1 && slot <= int(g_pads.size()) && SDL_GetGamepadType(g_pads[size_t(slot - 1)]) != SDL_GAMEPAD_TYPE_PS5;
        }();
        for (const char* what : {"mouse_sensitivity", "pad_mode", "pad_sensitivity", "pad_deadzone", "pad_curve", "gyro", "gyro_sensitivity",
                                 "rumble", "adaptive_triggers"}) {
            const bool feel = !std::strcmp(what, "rumble") || !std::strcmp(what, "adaptive_triggers");  // (the gamepad: always)
            if (!std::strcmp(what, "adaptive_triggers") && no_dualsense) continue;
            if (feel && std::atoi(pad.c_str()) == 0) continue;  // (no gamepad)
            if (feel && p == 1 && shared_pad) continue;  // (player 1's settings)
            if (feel) {
            } else if (!std::strcmp(what, "gyro_sensitivity") && !gyro_on) continue;  // (only while gyro aiming is on)
            else if (!std::strncmp(what, "gyro", 4) && (!stick || no_gyro)) continue;
            if (feel) {
            } else if (!std::strcmp(what, "mouse_sensitivity")) {
                if (!mouse) continue;
            } else if (!stick && !(aim == "keys" && !std::strcmp(what, "pad_sensitivity"))) continue;
            else if (absolute && std::strcmp(what, "pad_mode")) continue;
            const std::string k = key_of(p, what);
            const settings::Option* o = nullptr;
            for (const auto& opt : settings::options())
                if (k == opt.key) o = &opt;
            if (!o) continue;
            ImGui::PushID(what);
            const std::string cur = settings::get(o->key);
            const char* lab = cur.c_str();
            for (const auto& c : o->choices)
                if (cur == c.value) lab = TR(c.label);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(TR(o->label));
            ImGui::SameLine(label_w);
            ImGui::SetNextItemWidth(-1);
            if (ImGui::BeginCombo("##opt", lab)) {
                for (const auto& c : o->choices)
                    if (ImGui::Selectable(TR(c.label), cur == c.value)) settings::set(o->key, c.value);
                ImGui::EndCombo();
            }
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) tooltip("%s", TR(o->help));
            ImGui::PopID();
        }
        // Buttons. Recenter (the last action) first, right under the gyro settings, and only while gyro aiming is on.
        for (int n = 0; n < io::input::kActionCount; ++n) {
            const int a = (n + io::input::kActionCount - 1) % io::input::kActionCount;
            if (!std::strcmp(io::input::kActions[a], "recenter") && !(stick && gyro_on && !no_gyro)) continue;
            if (!std::strcmp(io::input::kActions[a], "rapid")) continue;  // (Turbo fire's button: on the Game page, with the cheat)
            ImGui::PushID(a);
            const std::string k = key_of(p, io::input::kActions[a]);
            const bool cap = g_cap.player == p && g_cap.action == a;
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(TR(io::input::kActionLabels[a]));
            ImGui::SameLine(label_w);
            const float bw = ImGui::CalcTextSize(TR("Clear")).x + ImGui::GetStyle().FramePadding.x * 2;
            const float tw = ImGui::GetContentRegionAvail().x - 3 * (bw + ImGui::GetStyle().ItemSpacing.x);
            ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
            ImGui::Button(cap ? capture_prompt().c_str() : pretty_list(settings::get(k.c_str())).c_str(),
                          ImVec2(tw, 0));
            ImGui::PopStyleVar();
            if (!cap && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) tooltip("%s", pretty_list(settings::get(k.c_str())).c_str());
            ImGui::SameLine();
            if (ImGui::Button(TR("Set"), ImVec2(bw, 0))) g_cap = {p, a, false, SDL_GetTicks()};
            ImGui::SameLine();
            if (ImGui::Button("+", ImVec2(bw, 0))) g_cap = {p, a, true, SDL_GetTicks()};
            ImGui::SameLine();
            if (ImGui::Button(TR("Clear"), ImVec2(bw, 0))) settings::set(k.c_str(), "");
            ImGui::PopID();
        }
        if (ImGui::Button(TR("Reset to defaults"))) {
            for (int a = 0; a < io::input::kActionCount; ++a)
                settings::set(key_of(p, io::input::kActions[a]).c_str(), io::input::default_binding(p, io::input::kActions[a]));
            settings::set(key_of(p, "aim").c_str(), p == 0 ? "mouse" : "pad");
            settings::set(key_of(p, "pad").c_str(), p == 0 ? "1" : "2");
        }
        ImGui::PopID();
    }
    // Cabinet buttons
    ImGui::Spacing();
    ImGui::SeparatorText(TR("Cabinet"));
    for (const int c : {0, 1, 2, 4}) {
        const char* k = cabinet_key(c);
        ImGui::PushID(k);
        const bool cap = g_cap.player == 2 && g_cap.action == c;
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(c == 0 ? TR("Test (operator menu)") : c == 1 ? TR("Service") : c == 2 ? TR("Pause menu") : TR("Exit game"));
        ImGui::SameLine(label_w);
        const float bw = ImGui::CalcTextSize(TR("Default")).x + ImGui::GetStyle().FramePadding.x * 2;
        const float tw = ImGui::GetContentRegionAvail().x - 3 * (bw + ImGui::GetStyle().ItemSpacing.x);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
        const std::string bound = settings::get(k);
        ImGui::Button(cap ? capture_prompt().c_str() : bound.empty() ? TR("(none)") : pretty_list(bound).c_str(),
                      ImVec2(tw, 0));
        if (c == 4 && !cap && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
            tooltip("%s", TR("Closes the game at once, without a menu (handy with frontends). A key or gamepad button; "
                    "none by default."));
        ImGui::PopStyleVar();
        ImGui::SameLine();
        if (ImGui::Button(TR("Set"), ImVec2(bw, 0))) g_cap = {2, c, false, SDL_GetTicks()};
        ImGui::SameLine();
        if (ImGui::Button("+", ImVec2(bw, 0))) g_cap = {2, c, true, SDL_GetTicks()};
        ImGui::SameLine();
        if (c != 2) {
            if (ImGui::Button(TR("Clear"), ImVec2(bw, 0))) settings::set(k, "");
        } else if (ImGui::Button(TR("Default"), ImVec2(bw, 0))) {
            for (const auto& o : settings::options())
                if (!std::strcmp(o.key, "pause")) settings::set(k, o.def);
        }
        ImGui::PopID();
    }
    ImGui::Spacing();
    ImGui::TextWrapped("%s", TR("Mouse buttons are the buttons of the player's aim device (the system mouse, or the chosen "
                       "mouse / lightgun / Wiimote: Set, then press the Wiimote's or its Nunchuk's button). Pad buttons are the player's gamepad. F2 / F3: test / service. Pause menu: "
                       "Esc or the gamepad's guide button by default (any gamepad). Exit game: closes the game at once (none by default)."));
#ifdef _WIN32
    ImGui::TextWrapped("%s", TR("Separate mice, lightguns and Wiimotes: Windows moves its cursor with every mouse, so give each "
                       "player their own device instead of pairing one with \"System mouse\". Wiimote support on Windows "
                       "is experimental: pair them with Windows over Bluetooth first."));
#endif
    if (!denied.empty()) {  // devices seen but not allowed to be opened
        std::string names;
        for (const std::string& n : denied) names += (names.empty() ? "" : ", ") + n;
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                           TR("Can't open: %s. Add yourself to the 'input' group (sudo usermod -aG input $USER), then log "
                           "out and back in."), names.c_str());
        ImGui::PopTextWrapPos();
    } else if (!raw_ok)
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                           "%s", TR("Individual mice and lightguns can't be read: add yourself to the 'input' group\n"
                           "(sudo usermod -aG input $USER), then log out and back in."));
}

// ---------------------------------------------------------------- game files page
std::mutex g_pick_m;
std::string g_picked[6];  // set by the file dialog callbacks (any thread): zip, chd, install folder, crosshair P1/P2, Wii folder

void SDLCALL on_pick(void* which, const char* const* list, int);

// The crosshair image rows of the Display section (a file per player; empty: the built-in crosshair).
// Under IC cards: each player's card (io/cards.h), None, the cards in the cards folder, or New card.
void card_rows(float label_w) {
    const auto cards = io::cards::list();
    for (int p = 0; p < 2; ++p) {
        const char* key = p == 0 ? "card_p1" : "card_p2";
        const std::string cur = settings::get(key);
        ImGui::PushID(2000 + p);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(p == 0 ? TR("Card (player 1)") : TR("Card (player 2)"));
        ImGui::SameLine(label_w);
        // A card file chosen: a Delete button after the list (asks first).
        const bool is_file = !cur.empty() && cur != "new";
        const float del_w = ImGui::CalcTextSize(TR("Delete")).x + ImGui::GetStyle().FramePadding.x * 2.0f;
        ImGui::SetNextItemWidth(is_file ? -(del_w + ImGui::GetStyle().ItemSpacing.x) : -1.0f);
        ImGui::BeginDisabled(settings::overridden(key));
        if (ImGui::BeginCombo("##card", io::cards::label(cur).c_str())) {
            auto item = [&](const std::string& value, const std::string& text) {
                const bool sel = cur == value;
                if (ImGui::Selectable(text.c_str(), sel)) settings::set(key, value);
                if (sel) ImGui::SetItemDefaultFocus();
            };
            item("", io::cards::label(""));
            for (const auto& c : cards) {
                // (a card in the other player's reader can't be in this one too)
                if (c.file == settings::get(p == 0 ? "card_p2" : "card_p1")) continue;
                item(c.file, c.label);
            }
            item("new", io::cards::label("new"));
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort))
            tooltip("%s", TR("The card in this player's reader. New card: a blank card, made when the game first looks for it "
                    "(the game then asks for the player's name); after that it's in this list. The cards are files in "
                    "the data folder's work/cards folder."));
        if (is_file) {
            ImGui::SameLine();
            ImGui::BeginDisabled(settings::overridden(key));
            if (ImGui::Button(TR("Delete"))) ImGui::OpenPopup(TR("Delete card?"));
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort))
                tooltip("%s", TR("Deletes this card for good: its name, rank, progress and records."));
            if (ImGui::BeginPopupModal(TR("Delete card?"), nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
                ImGui::Text(TR("Delete the card \"%s\" for good?"), io::cards::label(cur).c_str());
                ImGui::TextUnformatted(TR("Its name, rank, progress and records are lost."));
                ImGui::Spacing();
                if (ImGui::Button(TR("Delete card"))) {
                    if (io::cards::remove(cur)) settings::set(key, "");
                    ImGui::CloseCurrentPopup();
                }
                ImGui::SameLine();
                if (ImGui::Button(TR("Cancel")) || ImGui::IsKeyPressed(ImGuiKey_Escape)) ImGui::CloseCurrentPopup();
                ImGui::EndPopup();
            }
        }
        ImGui::PopID();
    }
}

void crosshair_image_rows(SDL_Window* win, float label_w) {
    static const SDL_DialogFileFilter kImages[] = {{"Images", "png;bmp;tga;jpg;jpeg;gif"}, {"All files", "*"}};  // (static: SDL reads it later)
    for (int p = 0; p < 2; ++p) {
        const char* key = p == 0 ? "crosshair_image_p1" : "crosshair_image_p2";
        {
            std::lock_guard lk(g_pick_m);
            if (!g_picked[3 + p].empty()) {
                settings::set(key, g_picked[3 + p]);
                g_picked[3 + p].clear();
            }
        }
        const std::string cur = settings::get(key);
        const bool locked = settings::overridden(key);
        ImGui::PushID(p);
        ImGui::AlignTextToFramePadding();
        ImGui::Text(TR("Crosshair image P%d"), p + 1);
        const char* help = TR("An image (PNG, BMP, TGA, JPG or GIF) drawn as this player's crosshair, centred on the aim. "
                           "One larger than the crosshair size is scaled down to fit (Crosshair size sets how big); a "
                           "smaller one is drawn pixel for pixel. Transparent parts stay see-through. None: the standard "
                           "crosshair (in this player's crosshair colour).");
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) tooltip("%s", help);
        ImGui::SameLine(label_w);
        const float bw = ImGui::CalcTextSize(TR("Browse...")).x + ImGui::GetStyle().FramePadding.x * 2;
        std::string shown = TR("(none: the standard crosshair)");
        if (!cur.empty()) {
            shown = std::filesystem::path(cur).filename().string();
            int w = 0, h = 0;
            shown += gsq::gpu::crosshair::probe(cur.c_str(), w, h) ? " (" + std::to_string(w) + "x" + std::to_string(h) + ")"
                                                         : std::string(TR(" (can't be read: the standard crosshair is used)"));
        }
        ImGui::BeginDisabled(locked);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - bw - ImGui::GetStyle().ItemSpacing.x);
        char buf[512];
        std::snprintf(buf, sizeof buf, "%s", shown.c_str());
        ImGui::InputText("##img", buf, sizeof buf, ImGuiInputTextFlags_ReadOnly);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) tooltip("%s", cur.empty() ? help : cur.c_str());
        ImGui::SameLine();
        if (ImGui::Button(TR("Browse..."), ImVec2(bw, 0)))
            SDL_ShowOpenFileDialog(on_pick, reinterpret_cast<void*>(intptr_t(3 + p)), win, kImages, 2, nullptr, false);
        ImGui::EndDisabled();
        ImGui::PopID();
    }
}
// The Resolution choices with the size the 3D scene is rendered at, for the current Aspect ratio setting (as the
// renderer works it out, gl_backend.cpp configure: height 480 x the multiple, width = height x the aspect ratio,
// rounded to even; Match display picks the multiple nearest the screen's height). E.g. "3x (2560x1440)".
std::string resolution_label(const char* value, const char* plain) {
    const SDL_DisplayMode* m = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
    const int dw = m ? m->w : 0, dh = m ? m->h : 0;
    const std::string ws = settings::get("widescreen");
    double a = 4.0 / 3.0;
    if (ws == "auto") a = dh > 0 ? std::max(4.0 / 3.0, double(dw) / double(dh)) : 4.0 / 3.0;
    else if (const auto c = ws.find(':'); c != std::string::npos) a = std::atof(ws.c_str()) / std::max(0.1, std::atof(ws.c_str() + c + 1));
    a = std::max(a, 4.0 / 3.0);
    const bool automatic = !std::strcmp(value, "auto");
    const int n = automatic ? (dh > 0 ? std::clamp(int(std::lround(double(dh) / 480.0)), 1, 8) : 1) : std::atoi(value);
    if (n < 1) return plain;
    const int h = 480 * n;
    const int w = a > 4.0 / 3.0 + 1e-6 ? int(std::lround(240.0 * n * a)) * 2 : 640 * n;
    char b[96];
    if (automatic) std::snprintf(b, sizeof b, "%s (%dx, %dx%d)", plain, n, w, h);
    else std::snprintf(b, sizeof b, "%s (%dx%d)", plain, w, h);
    return b;
}
install::Files g_files;
bool g_press_main = false;  // (testing: GSQUAD_LAUNCHER_AUTOINSTALL presses the main button)
// An install finished in this session: show the Settings tab once and say the game is ready, so
// players can set things up before the first start (the install doesn't start the game).
bool g_just_installed = false, g_show_settings = false;
bool g_files_init = false;
// Keyboard / gamepad focus on a tab (last frame / this one): the page shows from its top, so Down from the tabs
// (also after going round from the bottom) lands on its first row.
bool g_tab_focused = false, g_tab_focus_now = false, g_tab_arrived = false;  // (arrived: this frame, scroll once)
int g_tab_cur = 0, g_tab_want = -1;  // the open tab; one to open (LB / RB)
bool g_focus_play = false;          // Start: focus on the PLAY button
bool g_location_failed = false;  // the chosen install folder couldn't be written

// Make `dir` the data folder ("" = default): settings.ini, the game folder and the log go there.
void apply_location(const std::string& dir) {
    std::error_code ec;
    const std::filesystem::path from = std::filesystem::current_path(ec);  // (the data folder until now)
    g_location_failed = !settings::relocate(dir);
    install::use_location(install::location());
    g_art.stale = true;
    if (g_location_failed) return;
    // The players' cards, the game's saves (rankings, settings) and an imported Wii disc's content come along:
    // copied, nothing overwritten (the old folder keeps its copy).
    const std::filesystem::path to = std::filesystem::current_path(ec);
    if (!ec && !from.empty() && !std::filesystem::equivalent(from, to, ec))
        for (const char* sub : {"work/cards", "work/hdd", "work/wiidata"})
            if (std::filesystem::exists(from / sub, ec)) {
                std::filesystem::create_directories(to / sub, ec);
                std::filesystem::copy(from / sub, to / sub,
                                      std::filesystem::copy_options::recursive | std::filesystem::copy_options::skip_existing, ec);
                if (ec) std::fprintf(stderr, "[launcher] copying %s to the new folder: %s\n", sub, ec.message().c_str());
            }
    log::move_to(install::location());
    settings::tidy_default_folder();
}

void SDLCALL on_pick(void* which, const char* const* list, int) {
    if (!list || !list[0]) return;
    std::lock_guard lk(g_pick_m);
    g_picked[reinterpret_cast<intptr_t>(which)] = list[0];
}

// Optional: the Wii version's extra content (install.h, wii::), from a folder the player extracted their disc to.
// A language's own name, for the language pack lines.
const char* language_name(const std::string& code) {
    static const char* const kNames[][2] = {{"de", "Deutsch"}, {"fr", "Fran\xC3\xA7" "ais"}, {"es", "Espa\xC3\xB1ol"},
                                            {"it", "Italiano"}, {"ko", "\xED\x95\x9C\xEA\xB5\xAD\xEC\x96\xB4"},
                                            {"ru", "\xD0\xA0\xD1\x83\xD1\x81\xD1\x81\xD0\xBA\xD0\xB8\xD0\xB9"},
                                            {"zh", "\xE7\xAE\x80\xE4\xBD\x93\xE4\xB8\xAD\xE6\x96\x87"}};
    for (const auto& n : kNames)
        if (code == n[0]) return n[1];
    return code.c_str();
}
// The Language setting (only here: the game's texts follow it) and its language pack: Download / Update / Remove.
void pack_section(float label_w) {
    ImGui::Spacing();
    const settings::Option* opt = nullptr;
    for (const auto& o : settings::options())
        if (!std::strcmp(o.key, "language")) opt = &o;
    if (opt) {
        const std::string cur = settings::get("language");
        std::string shown = cur;
        for (const auto& ch : opt->choices)
            if (cur == ch.value) shown = TR(ch.label);
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR("Language"));
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {  // (the setting's help, and where the packs come from)
            char about[512];
            std::snprintf(about, sizeof about,
                          TR("Language packs translate the game's subtitles and on-screen words. Without one, the game runs in English; Japanese "
                             "uses the original Japanese version of the game. The translations were made for this program "
                             "(%s, licensed CC BY-NC 4.0)."),
                          "github.com/KG2G/ghostsquad-recomp-translations");
            tooltip("%s\n\n%s", TR(opt->help), about);
        }
        ImGui::SameLine(label_w);
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x * 0.5f);
        if (ImGui::BeginCombo("##lang", shown.c_str())) {
            for (const auto& ch : opt->choices) {
                const bool sel = cur == ch.value;
                if (ImGui::Selectable(TR(ch.label), sel) && !sel) {
                    settings::set("language", ch.value);
                    settings::save();
                }
                if (sel) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
    }
    const std::string c = subtitles::game_text_code();
    if (!subtitles::pack_exists(c)) return;
    const int st = subtitles::pack_state();
    const char* name = language_name(c);
    if (st == 1) {
        ImGui::TextUnformatted(TR("Downloading the language pack..."));
        return;
    }
    if (subtitles::pack_installed(c)) {
        ImGui::AlignTextToFramePadding();
        if (subtitles::pack_check_state(c) == 3) {  // (found by the check when the launcher opened)
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), TR("%s language pack: update available"), name);
            ImGui::SameLine();
            if (ImGui::Button((std::string(TR("Update")) + "##pack_update").c_str())) subtitles::apply_pack_update(c);
        } else {
            ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), TR("%s language pack: installed"), name);
        }
        ImGui::SameLine();
        if (ImGui::Button((std::string(TR("Remove")) + "##pack_remove").c_str())) subtitles::remove_pack(c);
    } else {
        ImGui::AlignTextToFramePadding();  // (status, then its button, as when installed)
        ImGui::Text(TR("%s language pack: not installed"), name);
        ImGui::SameLine();
        if (ImGui::Button((std::string(TR("Download")) + "##pack_download").c_str())) subtitles::start_pack_download(c);
        ImGui::TextDisabled("%s", TR("The game runs in English without it."));
    }
    if (st == 3)
        ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s",
                           TR("The language pack could not be downloaded. Please check your internet connection and try again."));
}

[[maybe_unused]] void wii_rows(SDL_Window* win, float label_w) {
    static std::string folder;
    {
        std::lock_guard lk(g_pick_m);
        if (!g_picked[5].empty()) folder = std::move(g_picked[5]), g_picked[5].clear();
    }
    install::Progress& wp = install::wii::progress();
    // GSQUAD_LAUNCHER_AUTOWII=folder (testing): import from that folder once.
    if (static bool once = false; !once) {
        once = true;
        if (const char* e = std::getenv("GSQUAD_LAUNCHER_AUTOWII"); e && *e) folder = e, install::wii::start(folder);
    }
    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();
    std::string what;
    const bool have = wp.state != 1 && install::wii::installed(&what);
    ImGui::TextUnformatted(TR("Ghost Squad for Wii (optional)"));
    ImGui::SameLine();
    if (have) {
        const size_t sp = what.find(' ');
        const std::string region = what.substr(0, sp), id = sp == std::string::npos ? std::string() : what.substr(sp + 1);
        ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), TR("%s version (%s) imported."), region == "USA" ? TR("USA") : region.c_str(), id.c_str());
    }
    else ImGui::TextDisabled("%s", TR("Not imported."));
    ImGui::TextWrapped("%s", TR("The Wii version's extra content from your own copy, for its Training, Ninja and Paradise modes (Game "
                       "page > Game mode). Extract the disc with Dolphin (right-click "
                       "the game > Properties > Filesystem > Extract Entire Disc) and pick that folder. Disc images "
                       "can't be read directly: they are encrypted."));
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(TR("Extracted Wii disc"));
    ImGui::SameLine(label_w);
    const float bw = ImGui::CalcTextSize(TR("Browse...")).x + ImGui::GetStyle().FramePadding.x * 2;
    const float iw = ImGui::CalcTextSize(TR("Import")).x + ImGui::GetStyle().FramePadding.x * 2;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - bw - iw - 2 * ImGui::GetStyle().ItemSpacing.x);
    char buf[1024];
    std::snprintf(buf, sizeof buf, "%s", folder.c_str());
    if (ImGui::InputText("##wii", buf, sizeof buf)) folder = buf;
    ImGui::SameLine();
    if (ImGui::Button(TR("Browse...##wii"), ImVec2(bw, 0)) && wp.state != 1)
        SDL_ShowOpenFolderDialog(on_pick, reinterpret_cast<void*>(intptr_t(5)), win, install::program_dir().c_str(), false);
    ImGui::SameLine();
    ImGui::BeginDisabled(folder.empty() || wp.state == 1);
    if (ImGui::Button(TR("Import"), ImVec2(iw, 0))) install::wii::start(folder);
    ImGui::EndDisabled();
    if (wp.state != 0) {
        std::string msg;
        {
            std::lock_guard lk(wp.m);
            msg = wp.message;
        }
        ImGui::ProgressBar(wp.fraction, ImVec2(-1, 0), wp.state == 1 ? nullptr : (wp.state == 2 ? TR("Done") : TR("Failed")));
        ImGui::PushStyleColor(ImGuiCol_Text, wp.state == 3 ? ImVec4(1.0f, 0.4f, 0.4f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
        ImGui::TextWrapped("%s", msg.c_str());
        ImGui::PopStyleColor();
    }
    // The import's progress bar sits at the page's end: scroll there when it starts and when it ends (a few frames:
    // the page's height settles).
    static int last_state = 0, to_end = 0;
    const int st = wp.state;
    if (st != last_state && st != 0) to_end = 3;
    last_state = st;
    if (to_end > 0) --to_end, ImGui::SetScrollHereY(1.0f);
}

void game_files_page(SDL_Window* win, float label_w) {
    if (!g_files_init) {
        g_files = install::find();
        g_files_init = true;
    }
    {
        std::lock_guard lk(g_pick_m);
        if (!g_picked[0].empty()) g_files.pic = std::move(g_picked[0]), g_picked[0].clear();
        if (!g_picked[1].empty()) g_files.chd = std::move(g_picked[1]), g_picked[1].clear();
        if (!g_picked[2].empty()) {
            apply_location(g_picked[2]);  // everything goes there (portable)
            g_picked[2].clear();
        }
    }
    install::Progress& pr = install::progress();
    std::string why;
    const bool ok = pr.state != 1 && install::installed(&why);
    ImGui::Spacing();
    if (ok) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), "%s", TR("Game files installed and verified."));
    else ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s.", why.empty() ? TR("Installing") : why.c_str());
    ImGui::Spacing();
    ImGui::TextWrapped("%s", TR("Ghost Squad needs a dump of the game you legally own: the ghostsqu zip with the "
                       "security chip data (317-0398-com.pic) and the GD-ROM image gdx-0012a.chd. They are "
                       "checked by SHA-1, then the game is built and unpacked (about 500 MB)."));
    ImGui::Spacing();
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(TR("Pick them below:"));
    ImGui::SameLine();
    if (ImGui::Button((std::string(TR("Refresh")) + "##files_refresh").c_str())) {  // (files next to the program are filled in)
        const install::Files f = install::find();
        if (!f.pic.empty()) g_files.pic = f.pic;
        if (!f.chd.empty()) g_files.chd = f.chd;
    }
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
        tooltip("%s", TR("Fill in the files if they are in the program's folder."));
    ImGui::Spacing();
    static const SDL_DialogFileFilter kZip[] = {{"ghostsqu zip or PIC data", "zip;pic"}, {"All files", "*"}};
    static const SDL_DialogFileFilter kChd[] = {{"GD-ROM image (CHD)", "chd"}, {"All files", "*"}};
    for (int i = 0; i < 2; ++i) {
        ImGui::PushID(i);
        std::string& path = i == 0 ? g_files.pic : g_files.chd;
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(i == 0 ? "ghostsqu.zip" : "gdx-0012a.chd");
        ImGui::SameLine(label_w);
        const float bw = ImGui::CalcTextSize(TR("Browse...")).x + ImGui::GetStyle().FramePadding.x * 2;
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - bw - ImGui::GetStyle().ItemSpacing.x);
        char buf[1024];
        std::snprintf(buf, sizeof buf, "%s", path.c_str());
        if (ImGui::InputText("##path", buf, sizeof buf)) path = buf;
        ImGui::SameLine();
        if (ImGui::Button(TR("Browse..."), ImVec2(bw, 0)))
            SDL_ShowOpenFileDialog(on_pick, reinterpret_cast<void*>(intptr_t(i)), win, i == 0 ? kZip : kChd, 2,
                                   install::program_dir().c_str(), false);
        ImGui::PopID();
    }
    // Install location (RecompLauncher: its own data folder for the game, nothing to choose)
    if (!platform::recomplauncher_data().empty()) {
        ImGui::TextDisabled("%s", TR("RecompLauncher keeps this game's files in its own folder."));
    } else {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR("Install to"));
        ImGui::SameLine(label_w);
        const float bw = ImGui::CalcTextSize(TR("Browse...")).x + ImGui::GetStyle().FramePadding.x * 2;
        const float dw = ImGui::CalcTextSize(TR("Default")).x + ImGui::GetStyle().FramePadding.x * 2;
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - bw - dw - 2 * ImGui::GetStyle().ItemSpacing.x);
        // A typed folder applies when the field is left (Enter, Tab or a click elsewhere); while it
        // is being edited it isn't refreshed from the setting (it used to snap back unless Enter was
        // pressed).
        static char buf[1024];
        static bool editing = false;
        if (!editing) std::snprintf(buf, sizeof buf, "%s", install::location().c_str());
        ImGui::BeginDisabled(pr.state == 1);
        ImGui::InputText("##loc", buf, sizeof buf);
        ImGui::EndDisabled();
        editing = ImGui::IsItemActive();
        if (ImGui::IsItemDeactivatedAfterEdit() && std::string(buf) != install::location()) {
            apply_location(buf);  // everything goes there (portable)
        }
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
            tooltip("%s", TR("Where everything goes: the game files (about 500 MB, with saves and shader caches),\n"
                              "settings.ini and ghostsquad.log. A folder of your own keeps it all together (portable);\n"
                              "Default is the per-user data folder. After changing it, press INSTALL (or move the\n"
                              "work folder over)."));
        ImGui::SameLine();
        if (ImGui::Button(TR("Browse...##loc"), ImVec2(bw, 0)) && pr.state != 1)
            SDL_ShowOpenFolderDialog(on_pick, reinterpret_cast<void*>(intptr_t(2)), win, install::location().c_str(), false);
        ImGui::SameLine();
        if (ImGui::Button(TR("Default"), ImVec2(dw, 0)) && pr.state != 1) {
            apply_location("");
        }
        if (g_location_failed)
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s", TR("Can't write to that folder: pick one you can write to."));
    }
    ImGui::Spacing();
    // Installing starts from the INSTALL button below; here only a reinstall.
    const bool busy = pr.state == 1;
    if (ok) {
        ImGui::BeginDisabled(busy || g_files.pic.empty() || g_files.chd.empty());
        if (ImGui::Button(TR("Reinstall"), ImVec2(ImGui::CalcTextSize(TR("Reinstall")).x * 2, 0))) {
            settings::save();  // keep the chosen install folder even if the launcher is closed afterwards
            install::start(g_files);
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort))
            tooltip("%s", TR("Install the game files again from the zip and CHD above."));
    } else if (!busy && pr.state != 3) {
        ImGui::TextDisabled("%s", g_files.pic.empty() || g_files.chd.empty() ? TR("Pick both files, then press INSTALL.")
                                                                       : TR("Press INSTALL below."));
    }
    if (pr.state != 0) {
        std::string msg;
        {
            std::lock_guard lk(pr.m);
            msg = pr.message;
        }
        if (ok) ImGui::SameLine();
        ImGui::ProgressBar(pr.fraction, ImVec2(-1, 0), pr.state == 1 ? nullptr : (pr.state == 2 ? TR("Done") : TR("Failed")));
        if (pr.state == 3) ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s", msg.c_str());
        else ImGui::TextDisabled("%s", msg.c_str());
    }
    pack_section(label_w);
#ifdef GSQUAD_WII
    wii_rows(win, label_w);
#endif
}

}  // namespace

// ---------------------------------------------------------------- updates
// A newer version on GitHub (updater.h): its changes, then the choice to update. Only the program
// file is replaced; the installed game, settings and saves stay.
// ---- Netplay: host or join; once two players are connected, the lobby (the host's settings for both games).
const ImVec4 kNpMuted(0.62f, 0.66f, 0.74f, 1.0f), kNpGood(0.45f, 0.85f, 0.45f, 1.0f), kNpBad(1.0f, 0.45f, 0.4f, 1.0f);

// A row with a combo of a settings option's choices, for a lobby value (kMenu = "menu").
bool np_option_row(const char* key, uint8_t& v, float label_w, bool enabled) {
    const settings::Option* opt = nullptr;
    for (const auto& o : settings::options())
        if (!std::strcmp(o.key, key)) opt = &o;
    if (!opt) return false;
    const std::string cur = v == netplay::kMenu ? "menu" : std::to_string(v);
    std::string cur_label = cur;
    for (const auto& c : opt->choices)
        if (cur == c.value) cur_label = TR(c.label);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(TR(opt->label));
    ImGui::SameLine(label_w);
    ImGui::SetNextItemWidth(-1.0f);
    bool changed = false;
    ImGui::BeginDisabled(!enabled);
    if (ImGui::BeginCombo((std::string("##np_") + key).c_str(), cur_label.c_str())) {
        for (const auto& c : opt->choices) {
            const bool sel = cur == c.value;
            if (ImGui::Selectable(TR(c.label), sel)) {
                v = !std::strcmp(c.value, "menu") ? netplay::kMenu : uint8_t(std::atoi(c.value));
                changed = true;
            }
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if (*opt->help && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort)) tooltip("%s", TR(opt->help));
    return changed;
}
// The same for a setting whose values are words: the lobby keeps the index into `values`; only those choices offered.
bool np_word_row(const char* key, uint8_t& v, std::initializer_list<const char*> values, float label_w, bool enabled, const char* help) {
    const settings::Option* opt = nullptr;
    for (const auto& o : settings::options())
        if (!std::strcmp(o.key, key)) opt = &o;
    if (!opt) return false;
    auto label = [&](const char* value) -> const char* {
        for (const auto& c : opt->choices)
            if (!std::strcmp(c.value, value)) return TR(c.label);
        return value;
    };
    const std::vector<const char*> vals(values);
    if (v >= vals.size()) v = 0;
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(TR(opt->label));
    ImGui::SameLine(label_w);
    ImGui::SetNextItemWidth(-1.0f);
    bool changed = false;
    ImGui::BeginDisabled(!enabled);
    if (ImGui::BeginCombo((std::string("##np_") + key).c_str(), label(vals[v]))) {
        for (size_t i = 0; i < vals.size(); ++i) {
            const bool sel = v == i;
            if (ImGui::Selectable(label(vals[i]), sel) && !sel) v = uint8_t(i), changed = true;
            if (sel) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort)) tooltip("%s", help ? help : TR(opt->help));
    return changed;
}


Uint64 g_np_save_at = 0;  // (ms ticks) the Netplay page's typed values go to settings.ini then (0: nothing waiting)
std::string g_np_note;    // why the last netplay session ended (GSQUAD_NETPLAY_MESSAGE), on the Netplay page
bool g_np_focus_ready = false;  // the lobby just opened: the cursor to Ready
std::string g_np_resume;  // back from a netplay game: "host:port" / "join:address" to do again (Leave / Cancel: no more)

void np_lobby(float label_w) {
    namespace np = netplay;
    const np::Status st = np::status();
    np::Lobby l = st.lobby;
    const bool host = st.is_host;
    ImGui::TextColored(kNpGood, "%s %s", host ? TR("Hosting for") : TR("Connected to"), st.peer_name.c_str());
    ImGui::SameLine();
    if (st.ping_ms >= 0) ImGui::TextColored(kNpMuted, TR("  round trip %d ms"), st.ping_ms);
    else ImGui::TextColored(kNpMuted, "%s", TR("  measuring the connection..."));
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kNpMuted, "%s", host ? TR("You choose the settings for both games. When you're both ready, press Start.")
                                      : TR("The host chooses the settings for both games. Press Ready when you are."));
    ImGui::PopTextWrapPos();
    bool changed = false;
    const bool can = host && !l.starting;
    ImGui::SeparatorText(TR("Players"));
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR("Player 1 (left)"));
        ImGui::SameLine(label_w);
        const char* names[2] = {host ? "You" : st.peer_name.c_str(), host ? st.peer_name.c_str() : "You"};
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::BeginDisabled(!can);
        const int p1 = l.host_slot;  // 0: the host is Player 1
        if (ImGui::BeginCombo("##np_slot", names[p1])) {
            for (int i = 0; i < 2; ++i)
                if (ImGui::Selectable(names[i], p1 == i)) l.host_slot = uint8_t(i), changed = true;
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
    }
    {  // Fair Input Delay / Host Input Authority (hotd3-recomp's two modes)
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR("Input mode"));
        ImGui::SameLine(label_w);
        const char* names[2] = {TR("Fair Input Delay"), TR("Host Input Authority")};
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::BeginDisabled(!can);
        if (ImGui::BeginCombo("##np_mode", names[l.host_authority & 1])) {
            for (int i = 0; i < 2; ++i)
                if (ImGui::Selectable(names[i], l.host_authority == i)) l.host_authority = uint8_t(i), changed = true;
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort))
            tooltip("%s", TR("Fair Input Delay: both players' shots take effect a few frames later, the same for both.\n"
                    "Host Input Authority: the host plays with no delay; the other player's shots take effect after the whole "
                    "round trip. For when one player should have no delay, or the input delay feels too long."));
    }
    if (!l.host_authority) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR("Input delay"));
        ImGui::SameLine(label_w);
        std::string cur = l.delay_auto ? "Automatic (now " + std::to_string(np::input_delay_frames(st)) + " frames)"
                                       : std::to_string(l.delay_frames) + (l.delay_frames == 1 ? " frame" : " frames");
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::BeginDisabled(!can);
        if (ImGui::BeginCombo("##np_delay", cur.c_str())) {
            if (ImGui::Selectable(TR("Automatic (from the connection)"), l.delay_auto)) l.delay_auto = 1, changed = true;
            for (int f = 1; f <= 10; ++f) {
                const std::string t = std::to_string(f) + (f == 1 ? " frame" : " frames");
                if (ImGui::Selectable(t.c_str(), !l.delay_auto && l.delay_frames == f)) l.delay_auto = 0, l.delay_frames = uint8_t(f), changed = true;
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort))
            tooltip("%s", TR("Your shots and moves take effect this many frames later, on both screens alike (one frame is 1/60 s).\n"
                    "Automatic follows the connection: more for a slower one."));
    }
    {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR("Synced pause"));
        ImGui::SameLine(label_w);
        const char* names[2] = {TR("Off"), TR("On")};
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::BeginDisabled(!can);
        if (ImGui::BeginCombo("##np_pause", names[l.synced_pause & 1])) {
            for (int i = 1; i >= 0; --i)
                if (ImGui::Selectable(names[i], l.synced_pause == i)) l.synced_pause = uint8_t(i), changed = true;
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort))
            tooltip("%s", TR("On: either player's pause menu freezes both games until both resume.\n"
                    "Off: the pause menu opens over the game, which goes on for both players."));
    }
    ImGui::SeparatorText(TR("Game"));
    bool lobby_custom = false;
    {  // Difficulty preset: whichever preset the two rows below match (else Custom); choosing one sets them.
        const settings::Option* opt = nullptr;
        for (const auto& o : settings::options())
            if (!std::strcmp(o.key, "difficulty_preset")) opt = &o;
        uint8_t* vals[2] = {&l.difficulty, &l.life};  // (settings.cpp kPresetKeys)
        auto as_text = [](uint8_t v) { return v == netplay::kMenu ? std::string("menu") : std::to_string(v); };
        static bool np_custom = false;  // (Custom chosen here: its rows show though they match a preset)
        const char* cur = "custom";
        const char* cur_label = TR("Custom");
        for (const auto& c : opt->choices)
            if (const char* const* pv = settings::preset_values(c.value)) {
                bool match = true;
                for (int i = 0; i < 2; ++i) match &= as_text(*vals[i]) == pv[i];
                if (match && !(np_custom && can)) cur = c.value, cur_label = TR(c.label);
            }
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(TR(opt->label));
        ImGui::SameLine(label_w);
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::BeginDisabled(!can);
        if (ImGui::BeginCombo("##np_difficulty_preset", cur_label)) {
            for (const auto& c : opt->choices) {
                const bool sel = !std::strcmp(cur, c.value);
                if (ImGui::Selectable(TR(c.label), sel) && !sel) {
                    np_custom = !settings::preset_values(c.value);
                    if (const char* const* pv = settings::preset_values(c.value)) {
                        for (int i = 0; i < 2; ++i) *vals[i] = uint8_t(std::atoi(pv[i]));
                        changed = true;
                    }
                }
                if (sel) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort)) tooltip("%s", TR(opt->help));
        lobby_custom = !std::strcmp(cur, "custom");
    }
    if (lobby_custom) {  // (the difficulty's two: only for Custom)
        changed |= np_option_row("difficulty", l.difficulty, label_w, can);
        changed |= np_option_row("life", l.life, label_w, can);
    }
    changed |= np_word_row("game_mode", l.mode, {"arcade", "ninja", "paradise"}, label_w, can && l.wii_both,
                           l.wii_both ? TR("Ninja and Paradise: the Wii version's modes (see the Game page). Training can't be played online.")
                                      : TR("Ninja and Paradise need the Wii files imported on both PCs (Game files page). Training can't be played online."));
    changed |= np_word_row("show_gun", l.show_gun, {"0", "both", "p1", "p2"}, label_w, can, nullptr);
    ImGui::SeparatorText(TR("Cheats"));
    struct Bit { const char* key; uint8_t bit; };
    for (const Bit& b : {Bit{"cheat_ammo", np::kCheatAmmo}, Bit{"cheat_lives", np::kCheatLives}, Bit{"cheat_levels", np::kCheatLevels},
                         Bit{"cheat_weapons", np::kCheatWeapons}, Bit{"cheat_costumes", np::kCheatCostumes}}) {
        uint8_t v = (l.cheats & b.bit) ? 1 : 0;
        if (np_option_row(b.key, v, label_w, can)) l.cheats = uint8_t(v == 1 ? (l.cheats | b.bit) : (l.cheats & ~b.bit)), changed = true;
    }
    {  // Turbo fire: off / the trigger held / its own button
        uint8_t v = !(l.cheats & np::kCheatTurbo) ? 0 : (l.cheats & np::kCheatTurboButton) ? 2 : 1;
        if (np_option_row("cheat_turbo", v, label_w, can)) {
            l.cheats = uint8_t(l.cheats & ~(np::kCheatTurbo | np::kCheatTurboButton));
            if (v) l.cheats = uint8_t(l.cheats | np::kCheatTurbo | (v == 2 ? np::kCheatTurboButton : 0));
            changed = true;
        }
    }
    if (changed) np::change_settings(l);
    ImGui::Dummy(ImVec2(0, 6));
    ImGui::Separator();
    const bool my_ready = host ? l.host_ready : l.guest_ready, their_ready = host ? l.guest_ready : l.host_ready;
    if (l.starting) {
        ImGui::TextColored(kNpGood, "%s", TR("Starting..."));
    } else {
        if (g_np_focus_ready) g_np_focus_ready = false, ImGui::SetKeyboardFocusHere(), ImGui::SetNavCursorVisible(true);
        if (ImGui::Button(my_ready ? TR("Not ready") : TR("Ready"))) np::set_ready(!my_ready);
        ImGui::SameLine();
        ImGui::TextColored(my_ready ? kNpGood : kNpMuted, "%s", my_ready ? TR("You're ready.") : TR("You're not ready."));
        ImGui::SameLine();
        ImGui::TextColored(their_ready ? kNpGood : kNpMuted, TR("%s %s ready."), st.peer_name.c_str(), their_ready ? TR("is") : TR("isn't"));
        if (host) {
            ImGui::BeginDisabled(!(my_ready && their_ready));
            if (ImGui::Button(TR("Start"))) np::start();
            ImGui::EndDisabled();
            ImGui::SameLine();
        }
        if (ImGui::Button(TR("Leave"))) g_np_resume.clear(), np::disconnect();
    }
}


// Back from a netplay game (GSQUAD_NETPLAY_RESUME, set by the game): the host hosts again, the guest joins again
// (retried while the host's program is still coming back), with the same name, port and address.
void netplay_resume() {
    std::string& resume = g_np_resume;
    static std::string name;
    static bool init = false;
    static int tries = 0;
    static double next_try = 0;
    if (!init) {
        init = true;
        if (const char* e = std::getenv("GSQUAD_NETPLAY_RESUME")) resume = e;
        if (const char* e = std::getenv("GSQUAD_NETPLAY_NAME")) name = e;
        if (const char* e = std::getenv("GSQUAD_NETPLAY_MESSAGE")) g_np_note = tr_msg(e);
        for (const char* e : {"GSQUAD_NETPLAY_RESUME", "GSQUAD_NETPLAY_NAME", "GSQUAD_NETPLAY_MESSAGE"}) platform::unset_env(e);
        if (name.empty()) name = settings::get("netplay_name");
    }
    if (resume.empty() || ImGui::GetTime() < next_try) return;
    std::string err;
    if (resume.rfind("host:", 0) == 0) {
        if (!netplay::host(name, uint16_t(std::atoi(resume.c_str() + 5)), err)) {
            if (++tries < 10) { next_try = ImGui::GetTime() + 1.0; return; }  // (the port may still be closing)
            g_np_note = TR("Couldn't host again: ") + tr_msg(err);
        }
        resume.clear();
    } else if (resume.rfind("join:", 0) == 0) {
        if (netplay::status().state == netplay::State::Connected) { resume.clear(); return; }  // (back in: done)
        if (netplay::status().state != netplay::State::Idle) return;
        if (netplay::status().state == netplay::State::Idle && tries > 0 && tries >= 4) { resume.clear(); return; }
        ++tries;
        next_try = ImGui::GetTime() + 2.0;
        if (!netplay::join(name, resume.substr(5), err)) g_np_note = TR("Couldn't join again: ") + tr_msg(err), resume.clear();
    } else {
        resume.clear();
    }
}

void netplay_page(float label_w) {
    namespace np = netplay;
    const np::Status st = np::status();
    static char name[13] = "", address[65] = "";  // (names: 12 characters at most, addresses 64)
    static int port = np::kDefaultPort;
    static bool init = false;
    static std::string err;
    if (!init) {
        init = true;
        std::snprintf(name, sizeof name, "%s", settings::get("netplay_name").c_str());
        std::snprintf(address, sizeof address, "%s", settings::get("netplay_address").c_str());
        if (const int p = std::atoi(settings::get("netplay_port").c_str()); p > 0 && p < 65536) port = p;
    }
    if (st.state == np::State::Connected) {
        g_np_note.clear();
        np_lobby(label_w);
        return;
    }
    if (!g_np_note.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s", g_np_note.c_str());
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 4));
    }
    // (Written to the file a moment after the last change, not at every key: a file write per key press could hold up
    // the frame -- Windows checks each one.)
    auto save = [&] {
        settings::set("netplay_name", name);
        settings::set("netplay_address", address);
        settings::set("netplay_port", std::to_string(port));
        g_np_save_at = SDL_GetTicks() + 800;
    };
    // B / Esc on a text field gives back the text from before the edit (ImGui's cancel): keep what was typed instead, and
    // save it right away (the field also loses focus when an on-screen keyboard opens).
    static std::string typed_name, typed_address;
    auto keep_typed = [&](char* buf, size_t size, std::string& typed) {
        if (ImGui::IsItemActive()) {
            if (typed != buf) typed = buf, save();
        } else if (ImGui::IsItemDeactivated() && typed != buf) {
            std::snprintf(buf, size, "%s", typed.c_str());
            save();
        } else {
            typed = buf;
        }
    };
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kNpMuted, "%s", TR("Play together over a home network or the internet. One player hosts, the other joins with the "
                                 "host's address. Both need the same version of this program."));
    ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s", TR("Experimental. Netplay needs more from your PC than playing alone: both "
                       "PCs run the whole game in step, so the slower one sets the pace for both."));
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 4));
    const bool busy = st.state != np::State::Idle;
    ImGui::BeginDisabled(busy);
    // On-screen keys (a gamepad or a touch screen, e.g. the Steam Deck, has no keyboard): a button by each field shows
    // them. The name gets letters, the address digits and . :, the port digits only.
    static bool name_keys = std::getenv("GSQUAD_NETPLAY_KEYS") != nullptr, addr_keys = name_keys,
                port_keys = name_keys;  // (testing: all open)
    enum Keys { kDigits, kAddress, kLetters };
    const float keys_w = ImGui::CalcTextSize(TR("Keyboard")).x + ImGui::GetStyle().FramePadding.x * 2;
    auto keys = [&](char* buf, size_t size, Keys kind) {
        static bool upper = true;
        const bool letters = kind == kLetters;
        ImGui::PushID(static_cast<const void*>(buf));  // (by address, not the text: each keypad's keys their own IDs: the digit rows are alike)
        struct PopId { ~PopId() { ImGui::PopID(); } } pop_id;
        bool changed = false;
        const float w = ImGui::GetFrameHeight() * 1.1f, sp = ImGui::GetStyle().ItemSpacing.x;
        auto row = [&](const char* chars) {
            ImGui::Dummy(ImVec2(label_w - sp, 0));
            for (const char* c = chars; *c; ++c) {
                char k[2] = {*c, 0};
                if (letters && std::isalpha(static_cast<unsigned char>(*c)))
                    k[0] = char(upper ? std::toupper(static_cast<unsigned char>(*c)) : std::tolower(static_cast<unsigned char>(*c)));
                ImGui::SameLine();
                ImGui::PushID(chars);
                ImGui::PushID(int(c - chars));
                if (ImGui::Button(k, ImVec2(w, 0)) && std::strlen(buf) + 1 < size) std::strncat(buf, k, 1), changed = true;
                ImGui::PopID();
                ImGui::PopID();
            }
        };
        auto key = [&](const char* label, float width) {  // (Del, Clear, Space ...: after the row's keys)
            ImGui::SameLine();
            return ImGui::Button(label, ImVec2(width, 0));
        };
        const char* const del = letters ? "Del##n" : "Del##a";
        const char* const clear = letters ? "Clear##n" : "Clear##a";
        const float wide = w * 2 + sp;
        row("1234567890");
        if (key(del, wide) && buf[0]) buf[std::strlen(buf) - 1] = 0, changed = true;
        if (kind == kDigits) {
            row("");  // (Clear on a row of its own: the port row is narrower)
            if (key(clear, wide) && buf[0]) buf[0] = 0, changed = true;
            return changed;
        }
        if (!letters) {
            row(".:");
            if (key(clear, wide) && buf[0]) buf[0] = 0, changed = true;
            return changed;
        }
        row("qwertyuiop");
        if (key(clear, wide) && buf[0]) buf[0] = 0, changed = true;
        row("asdfghjkl-");
        if (key(upper ? "abc" : "ABC", wide)) upper = !upper;
        row("zxcvbnm_.");
        if (key("Space", wide + w + sp) && std::strlen(buf) + 1 < size) std::strcat(buf, " "), changed = true;
        return changed;
    };
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(TR("Your name"));
    ImGui::SameLine(label_w);
    ImGui::SetNextItemWidth(-(keys_w + ImGui::GetStyle().ItemSpacing.x));
    // (only these characters can be typed: letters, digits, space, - _ . -- at most 12, the buffer's size)
    auto name_chars = [](ImGuiInputTextCallbackData* d) -> int {
        const ImWchar c = d->EventChar;
        return (c < 128 && (std::isalnum(int(c)) || c == ' ' || c == '-' || c == '_' || c == '.')) ? 0 : 1;
    };
    ImGui::InputTextWithHint("##npname", TR("shown to the other player"), name, sizeof name, ImGuiInputTextFlags_CallbackCharFilter, name_chars);
    keep_typed(name, sizeof name, typed_name);
    ImGui::SameLine();
    if (ImGui::Button(name_keys ? TR("Hide##nk") : TR("Keyboard##nk"), ImVec2(keys_w, 0))) name_keys = !name_keys;
    if (name_keys && keys(name, sizeof name, kLetters)) typed_name = name, save();
    ImGui::EndDisabled();

    ImGui::SeparatorText(TR("Host a game"));
    ImGui::BeginDisabled(busy);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(TR("Port (UDP)"));
    ImGui::SameLine(label_w);
    ImGui::SetNextItemWidth(140);
    if (ImGui::InputInt("##npport", &port, 0, 0)) port = std::clamp(port, 1, 65535), save();
    ImGui::SameLine();
    if (ImGui::Button(port_keys ? TR("Hide##pk") : TR("Keyboard##pk"), ImVec2(keys_w, 0))) port_keys = !port_keys;
    ImGui::SameLine();
    const bool host = ImGui::Button(TR("Host"));
    if (port_keys) {
        // (the keys edit this text; the port follows it while it holds a number -- empty after Clear keeps the old one)
        static char port_text[6] = "";
        if (port_text[0] && std::atoi(port_text) != port) port_text[0] = 0;
        if (!port_text[0] && port > 0) std::snprintf(port_text, sizeof port_text, "%d", port);
        static bool cleared = false;
        if (cleared) port_text[0] = 0;
        if (keys(port_text, sizeof port_text, kDigits)) {
            cleared = !port_text[0];
            if (!cleared) {
                port = std::clamp(std::atoi(port_text), 1, 65535);
                std::snprintf(port_text, sizeof port_text, "%d", port);
                save();
            }
        }
    }
    if (host) {
        save();
        g_np_save_at = 0, settings::save();  // (now: a session may restart the program)
        err.clear();
        if (!np::host(name, uint16_t(port), err)) err = TR("Couldn't host: ") + tr_msg(err);
    }
    ImGui::EndDisabled();
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(kNpMuted, TR("Over the internet, the other player needs your public IP address, and UDP port %d forwarded "
                                 "to this PC on your router."), port);
    ImGui::PopTextWrapPos();

    ImGui::SeparatorText(TR("Join a game"));
    ImGui::BeginDisabled(busy);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(TR("Host's address"));
    ImGui::SameLine(label_w);
    const float join_w = 90.0f;
    ImGui::SetNextItemWidth(-(keys_w + join_w + ImGui::GetStyle().ItemSpacing.x * 2));
    auto addr_chars = [](ImGuiInputTextCallbackData* d) -> int {  // (an IP or a host name, and a port)
        const ImWchar c = d->EventChar;
        return (c < 128 && (std::isalnum(int(c)) || c == '.' || c == ':' || c == '-')) ? 0 : 1;
    };
    const bool enter = ImGui::InputTextWithHint("##npaddr", TR("IP, or IP:port"), address, sizeof address,
                                                ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CallbackCharFilter, addr_chars);
    keep_typed(address, sizeof address, typed_address);
    ImGui::SameLine();
    if (ImGui::Button(addr_keys ? TR("Hide##ak") : TR("Keyboard##ak"), ImVec2(keys_w, 0))) addr_keys = !addr_keys;
    ImGui::SameLine();
    bool join = ImGui::Button(TR("Join"), ImVec2(-1, 0)) || enter;
    if (addr_keys && keys(address, sizeof address, kAddress)) typed_address = address, save();
    if (join) {
        save();
        g_np_save_at = 0, settings::save();  // (now: a session may restart the program)
        err.clear();
        if (!np::join(name, address, err)) err = TR("Couldn't join: ") + tr_msg(err);
    }
    ImGui::EndDisabled();

    ImGui::Dummy(ImVec2(0, 6));
    ImGui::PushTextWrapPos(0.0f);
    if (!err.empty()) ImGui::TextColored(kNpBad, "%s", err.c_str());
    else if (!st.message.empty()) ImGui::TextColored(busy ? ImVec4(1, 1, 1, 1) : kNpMuted, "%s", tr_msg(st.message).c_str());
    ImGui::PopTextWrapPos();
    if (st.state == np::State::Hosting || st.state == np::State::Joining) {
        if (ImGui::Button(st.state == np::State::Hosting ? TR("Stop hosting") : TR("Cancel"))) g_np_resume.clear(), np::disconnect();
    }
}

bool g_update_dismissed = false, g_update_opened = false;
void update_window() {
    using updater::State;
    const State s = updater::state();
    const bool offer = s == State::kAvailable || s == State::kDownloading || s == State::kInstalled || s == State::kInstallFailed;
    if (offer && !g_update_dismissed && !g_update_opened) {
        ImGui::OpenPopup(TR("Update available"));
        g_update_opened = true;
    }
    const ImVec2 disp = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowSize(ImVec2(disp.x * 0.86f, disp.y * 0.8f), ImGuiCond_Always);
    ImGui::SetNextWindowPos(ImVec2(disp.x * 0.5f, disp.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal(TR("Update available"), nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove)) return;
    const std::string latest = updater::latest_version();
    ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), TR("Version %s is available (you have %s)."), latest.c_str(),
                       updater::current_version().c_str());
    ImGui::TextDisabled("%s", TR("What's new:"));
    const float buttons = ImGui::GetFrameHeightWithSpacing() * 2 + ImGui::GetTextLineHeightWithSpacing();
    ImGui::BeginChild("changelog", ImVec2(0, -buttons), ImGuiChildFlags_Borders);
    ImGui::TextWrapped("%s", updater::changelog().c_str());
    ImGui::EndChild();
    const float bw = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) / 2;
    auto later = [&] {
        if (ImGui::Button(TR("Not now"), ImVec2(bw, 0))) {
            g_update_dismissed = true;
            ImGui::CloseCurrentPopup();
        }
    };
    auto page = [&] {
        if (ImGui::Button(TR("Open the download page"), ImVec2(bw, 0))) SDL_OpenURL(updater::releases_page().c_str());
    };
    switch (s) {
        case State::kAvailable:
            if (std::getenv("GSQUAD_LAUNCHER_AUTOUPDATE") && updater::can_install()) updater::start_install();  // (testing)
            if (updater::can_install()) {
                ImGui::TextUnformatted(TR("Only the program is replaced: the installed game, settings and saves stay."));
                if (ImGui::Button(TR("Update now"), ImVec2(bw, 0))) {
                    settings::save();
                    updater::start_install();
                }
            } else {
                ImGui::TextWrapped("%s", TR("This copy can't update itself (its folder can't be written, or it isn't a release "
                                   "build): download the new version from the release page."));
                page();
            }
            ImGui::SameLine();
            later();
            break;
        case State::kDownloading:
            ImGui::TextUnformatted(TR("Downloading and checking the new version..."));
            ImGui::ProgressBar(updater::progress(), ImVec2(-1, 0));
            break;
        case State::kInstalled:
            ImGui::TextUnformatted(TR("Updated. Restarting..."));
            ImGui::EndPopup();
            updater::restart();  // (returns only if the new program couldn't be started)
            g_update_dismissed = true;
            return;
        case State::kInstallFailed:
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), TR("%s Nothing was changed."), updater::error().c_str());
            if (ImGui::Button(TR("Try again"), ImVec2(bw, 0))) updater::start_install();
            ImGui::SameLine();
            page();
            later();
            break;
        default: break;
    }
    ImGui::EndPopup();
}

bool run() {
    settings::load();
    const SDL_DisplayID display = SDL_GetPrimaryDisplay();
    const float scale = std::max(1.0f, SDL_GetDisplayContentScale(display));
    // Fit the display: the launcher is laid out for 960x820 (times the display scale), more than small
    // screens have -- a 640x480 / 800x480 / 800x600 arcade CRT cut off the bottom (INSTALL, PLAY). There the
    // UI shrinks to fit, but not below the font's own pixel size (80%: smaller blurs it); what still doesn't
    // fit scrolls (the pages scroll, the buttons stay at the bottom) in a window that fills the screen.
    SDL_Rect area{0, 0, 0, 0};
    if (!SDL_GetDisplayUsableBounds(display, &area) || area.w <= 0 || area.h <= 0) {
        if (const SDL_DisplayMode* m = SDL_GetCurrentDisplayMode(display)) area = SDL_Rect{0, 0, m->w, m->h};
    }
    if (const char* d = std::getenv("GSQUAD_LAUNCHER_DISPLAY")) {  // (testing) pretend the display is WxH
        int w = 0, h = 0;
        if (std::sscanf(d, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) area = SDL_Rect{0, 0, w, h};
    }
    float ui = scale;
    int win_w = int(960 * scale), win_h = int(820 * scale);
    bool fill = false;
    if (area.w > 0 && area.h > 0) {
        const float room_w = float(area.w) * 0.96f;
        const float room_h = float(area.h) - 40.0f * scale;  // the title bar
        const float fit = std::min({1.0f, room_w / float(win_w), room_h / float(win_h)});
        if (fit < 1.0f) {
            ui = scale * std::max(fit, 0.8f);
            fill = fit < 0.8f;
            win_w = std::max(320, int(std::min(960 * ui, room_w)));
            win_h = std::max(240, int(std::min(820 * ui, room_h)));
        }
        std::fprintf(stderr, "[launcher] display %dx%d usable: window %dx%d, UI %.0f%%%s\n", area.w, area.h, win_w, win_h,
                     ui * 100 / scale, fill ? ", scrolls" : "");
    }
    SDL_Window* win = SDL_CreateWindow("Ghost Squad (recomp) - Launcher", win_w, win_h,
                                       SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    if (win && fill && !std::getenv("GSQUAD_LAUNCHER_DISPLAY")) SDL_MaximizeWindow(win);  // all of a small screen
    if (!win) {
        std::fprintf(stderr, "[launcher] window: %s\n", SDL_GetError());
        return true;  // no launcher: start with the saved settings
    }
    SDL_Renderer* ren = SDL_CreateRenderer(win, nullptr);
    if (!ren) {
        std::fprintf(stderr, "[launcher] renderer: %s\n", SDL_GetError());
        SDL_DestroyWindow(win);
        return true;
    }
    SDL_SetRenderVSync(ren, 1);
    SDL_InitSubSystem(SDL_INIT_GAMEPAD);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;  // our own settings file, not imgui.ini
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    // A held direction repeats only after 0.45 s (ImGui's 0.275 s: a slightly long D-pad press moved two rows), then
    // a row every 70 ms.
    io.KeyRepeatDelay = 0.45f;
    io.KeyRepeatRate = 0.07f;
    io.FontGlobalScale = 1.25f * ui;
    i18n::set_language(settings::get("language"));
    i18n::add_fonts();
    style(ui);
    ImGui_ImplSDL3_InitForSDLRenderer(win, ren);
    ImGui_ImplSDLRenderer3_Init(ren);

    if (settings::get("check_updates") != "0") updater::start_check();  // (in the background)
    bool play = false, done = false;
    while (!done) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_GAMEPAD_ADDED) {
                if (SDL_Gamepad* g = SDL_OpenGamepad(e.gdevice.which)) g_pads.push_back(g);
            } else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) {
                std::erase_if(g_pads, [&](SDL_Gamepad* g) { return SDL_GetGamepadID(g) == e.gdevice.which; });
            } else if (e.type == SDL_EVENT_JOYSTICK_ADDED && !SDL_IsGamepad(e.jdevice.which)) {
                SDL_OpenJoystick(e.jdevice.which);  // (a light gun in joystick mode: its buttons can be bound)
            }
            if (g_cap.player >= 0 && SDL_GetTicks() - g_cap.since > kCaptureMs) g_cap.player = -1;  // (nothing pressed)
            if (g_cap.player >= 0 && SDL_GetTicks() - g_cap.since > 250) {  // binding capture
                const std::string b = captured(e);
                if (!b.empty()) {
                    const std::string k = g_cap.player == 2 ? std::string(cabinet_key(g_cap.action))
                                                            : key_of(g_cap.player, io::input::kActions[g_cap.action]);
                    std::string cur = settings::get(k.c_str());
                    settings::set(k.c_str(), g_cap.append && !cur.empty() ? cur + "," + b : b);
                    g_cap.player = -1;
                    continue;
                }
                if (e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                    e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN)
                    continue;  // keep it from the UI while capturing
            }
            ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) done = true;
        }
        // Binding capture for a player aiming with a Wiimote: its (and its Nunchuk's) buttons reach no SDL event.
        if (g_cap.player == 0 || g_cap.player == 1) {
            const std::string aim = settings::get(key_of(g_cap.player, "aim").c_str());
            const int b = io::input::raw_device_press(aim);
            if (b >= 0 && SDL_GetTicks() - g_cap.since > 250) {
                const std::string k = key_of(g_cap.player, io::input::kActions[g_cap.action]);
                const std::string cur = settings::get(k.c_str());
                const std::string bind = std::string("mouse:") + io::input::device_button_name(b);
                settings::set(k.c_str(), g_cap.append && !cur.empty() ? cur + "," + bind : bind);
                g_cap.player = -1;
            }
        }
        if (SDL_GetWindowFlags(win) & SDL_WINDOW_MINIMIZED) {
            SDL_Delay(20);
            continue;
        }
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        // GSQUAD_LAUNCHER_MOUSE=x,y (testing): the mouse rests there (tooltips for screenshots).
        if (const char* m = std::getenv("GSQUAD_LAUNCHER_MOUSE"); m && std::strchr(m, ','))
            io.AddMousePosEvent(float(std::atof(m)), float(std::atof(std::strchr(m, ',') + 1)));
        // GSQUAD_LAUNCHER_CLICK=frame (testing, with GSQUAD_LAUNCHER_MOUSE): a left click there at that frame.
        if (const char* c = std::getenv("GSQUAD_LAUNCHER_CLICK")) {
            const int f = std::atoi(c);
            if (ImGui::GetFrameCount() == f) io.AddMouseButtonEvent(0, true);
            if (ImGui::GetFrameCount() == f + 2) io.AddMouseButtonEvent(0, false);
        }
        // The game art, once the game is installed (again after an install or a folder change).
        if (g_art.stale) {
            if (g_art.bg) SDL_DestroyTexture(g_art.bg);
            if (g_art.logo) SDL_DestroyTexture(g_art.logo);
            g_art = Art{};
        }
        if (const bool inst = install::progress().state != 1 && install::installed(); inst && !g_art.tried)
            load_art(ren);
        else if (install::progress().state == 1)
            g_art.tried = false;
        // GSQUAD_LAUNCHER_NAV=N (testing): Down pressed N times (keyboard: navigates as the D-pad does) (from frame 10, every 4 frames).
        if (const char* nv = std::getenv("GSQUAD_LAUNCHER_NAV")) {
            const int f = ImGui::GetFrameCount() - 10, n = std::atoi(nv);
            if (f >= 0 && f / 4 < n) {
                if (f % 4 == 0) io.AddKeyEvent(ImGuiKey_DownArrow, true);
                if (f % 4 == 2) io.AddKeyEvent(ImGuiKey_DownArrow, false);
            }
        }
        // GSQUAD_LAUNCHER_PAD=key,key,... (testing): gamepad keys pressed one after another (from frame 10, every 4
        // frames): l1, r1, start, down, up; wheel = the mouse wheel down a step at the window's middle.
        if (const char* pk = std::getenv("GSQUAD_LAUNCHER_PAD")) {
            static std::vector<ImGuiKey> keys = [pk] {
                std::vector<ImGuiKey> v;
                std::string s = pk;
                for (size_t i = 0; i <= s.size();) {
                    const size_t j = std::min(s.find(',', i), s.size());
                    const std::string k = s.substr(i, j - i);
                    v.push_back(k == "wheel" ? ImGuiKey_MouseWheelY : k == "l1" ? ImGuiKey_GamepadL1 : k == "r1" ? ImGuiKey_GamepadR1 : k == "start" ? ImGuiKey_GamepadStart
                                : k == "up" ? ImGuiKey_GamepadDpadUp : k == "a" ? ImGuiKey_GamepadFaceDown : k == "right" ? ImGuiKey_GamepadDpadRight
                                : k == "left" ? ImGuiKey_GamepadDpadLeft : ImGuiKey_GamepadDpadDown);
                    i = j + 1;
                }
                return v;
            }();
            io.BackendFlags |= ImGuiBackendFlags_HasGamepad;  // (as with a gamepad connected: else ImGui drops these keys)
            const int f = ImGui::GetFrameCount() - 10;
            if (f >= 0 && size_t(f / 4) < keys.size() && keys[size_t(f / 4)] == ImGuiKey_MouseWheelY) {
                if (f % 4 == 0) io.AddMousePosEvent(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), io.AddMouseWheelEvent(0, -3);
            } else if (f >= 0 && size_t(f / 4) < keys.size()) {
                if (f % 4 == 0) io.AddKeyEvent(keys[size_t(f / 4)], true);
                if (f % 4 == 2) io.AddKeyEvent(keys[size_t(f / 4)], false);
            }
        }
        i18n::set_language(settings::get("language"));  // (changed on the Game files page: at once)
        i18n::prepare_font();
        // A newer version of the language's pack? Only with one installed (not English / Japanese) and update checks
        // on; once per language per run.
        if (static std::string checked; checked != subtitles::game_text_code() && settings::get("check_updates") != "0") {
            checked = subtitles::game_text_code();
            if (subtitles::pack_installed(checked)) subtitles::start_pack_check(checked);
        }
        ImGui::NewFrame();
        if (static const bool nl = std::getenv("GSQUAD_LAUNCHER_NAVLOG") != nullptr; nl) {  // (testing) the cursor per frame
            static ImGuiID last_nav = 0, last_active = 0;
            if (GImGui->NavId != last_nav || GImGui->ActiveId != last_active)
                std::fprintf(stderr, "[navlog] frame %d nav %08x active %08x at %.0f,%.0f\n", ImGui::GetFrameCount(), GImGui->NavId, GImGui->ActiveId,
                             GImGui->NavWindow ? GImGui->NavWindow->NavRectRel[0].Min.x : -1.0f, GImGui->NavWindow ? GImGui->NavWindow->NavRectRel[0].Min.y : -1.0f);
            last_nav = GImGui->NavId, last_active = GImGui->ActiveId;
        }
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(io.DisplaySize);
        if (g_art.bg) ImGui::SetNextWindowBgAlpha(0.0f);  // (the background shows through)
        ImGui::Begin("launcher", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);

        if (g_art.logo) {  // the game's own logo (see load_art)
            const float lh = ImGui::GetFontSize() * 5.0f;
            ImGui::Image(ImTextureID(intptr_t(g_art.logo)), ImVec2(lh * float(g_art.logo_w) / float(g_art.logo_h), lh));
        } else {
            ImGui::SetWindowFontScale(1.6f);
            ImGui::TextColored(theme::kAccent, "%s", TR("GHOST SQUAD"));
            ImGui::SetWindowFontScale(1.0f);
        }
        {  // the version, in the top right corner
            const std::string v = TR("Version ") + updater::current_version();
            const ImVec2 sz = ImGui::CalcTextSize(v.c_str());
            const ImGuiStyle& st = ImGui::GetStyle();
            ImGui::GetWindowDrawList()->AddText(
                ImVec2(ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - st.WindowPadding.x - sz.x, ImGui::GetWindowPos().y + st.WindowPadding.y),
                ImGui::GetColorU32(ImGuiCol_TextDisabled), v.c_str());
        }
        ImGui::Spacing();

        const float label_w = ImGui::GetContentRegionAvail().x * 0.34f;
        const float footer = ImGui::GetFrameHeightWithSpacing() * 2 + ImGui::GetTextLineHeightWithSpacing() * 2;
        // LB / RB: the tab before / after (going round); Start: focus on PLAY.
        constexpr int kTabCount = 7;  // the settings pages, Controls, Netplay, Game files
        constexpr bool kNetplayTab = true;
        auto step_tab = [&](int d) {
            int t = (g_tab_cur + d + kTabCount) % kTabCount;
            if (!kNetplayTab && t == 5) t = (t + d + kTabCount) % kTabCount;
            return t;
        };
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) g_tab_want = step_tab(1);
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) g_tab_want = step_tab(-1);
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false)) g_focus_play = true;
        // (the tab switched to also gets the keyboard / gamepad focus, with the focus frame shown)
        auto tab_flags = [](int i) {
            if (g_tab_want != i) return 0;
            ImGui::SetKeyboardFocusHere();
            ImGui::SetNavCursorVisible(true);
            return int(ImGuiTabItemFlags_SetSelected);
        };
        ImGui::BeginTabBar("tabs");
        // The settings pages: tab title, the settings.cpp sections it shows (a heading per section
        // when there are several). GSQUAD_LAUNCHER_TAB=graphics|display|sound|game (testing, also
        // without game files -- for screenshots; "settings" = graphics).
        struct Page { const char* title; const char* id; std::vector<const char*> sections; };
        static const Page kPages[] = {{TRN("Graphics"), "graphics", {"Graphics"}},
                                      {TRN("Display"), "display", {"Display"}},
                                      {TRN("Sound"), "sound", {"Sound"}},
                                      {TRN("Game"), "game", {"Game", "Cheats", "Updates", "Launcher"}}};
        static const char* const want_tab = std::getenv("GSQUAD_LAUNCHER_TAB");
        const bool show_first = g_show_settings;
        g_show_settings = false;
        for (const Page& page : kPages) {
        const bool asked = want_tab && (!std::strcmp(want_tab, page.id) ||
                                        (!std::strcmp(want_tab, "settings") && &page == kPages));
        const bool pick = (show_first && &page == kPages) || (asked && ImGui::GetFrameCount() >= 3 && ImGui::GetFrameCount() < 6);
        const int tab_i = int(&page - kPages);
        const bool tab_open = ImGui::BeginTabItem((std::string(TR(page.title)) + "###" + page.id).c_str(), nullptr, (pick ? ImGuiTabItemFlags_SetSelected : 0) | tab_flags(tab_i));
        if (ImGui::IsItemFocused()) g_tab_focus_now = true;
        if (!tab_open) continue;
        g_tab_cur = tab_i;
        auto on_page = [&](const char* sec) {
            for (const char* p : page.sections)
                if (!std::strcmp(p, sec)) return true;
            return false;
        };
        // (NavFlattened: the D-pad / arrow keys move between the page's rows and the buttons below as one list,
        // the page scrolling to the row in focus)
        ImGui::BeginChild(page.id, ImVec2(0, -footer), ImGuiChildFlags_NavFlattened);
        if (g_tab_arrived) ImGui::SetScrollY(0);  // (onto the tabs: the page from its top, for Down)
        // GSQUAD_LAUNCHER_SCROLL=1 (testing): the end of the list, for screenshots.
        static const bool scroll_end = std::getenv("GSQUAD_LAUNCHER_SCROLL") != nullptr;
        if (scroll_end && ImGui::GetFrameCount() > 3) ImGui::SetScrollY(ImGui::GetScrollMaxY());
        const char* section = "";
        for (const char* sec : page.sections) {  // (in the page's order)
        for (const auto& o : settings::options()) {
            if (o.choices.empty() || std::strcmp(o.section, sec) || !on_page(o.section)) continue;
            if (!std::strcmp(o.key, "check_updates") && platform::under_recomplauncher()) {  // (the launcher updates it)
                if (std::strcmp(section, o.section)) {
                    section = o.section;
                    ImGui::Spacing();
                    if (page.sections.size() > 1) ImGui::SeparatorText(TR(section));
                }
                ImGui::TextDisabled("%s", TR("RecompLauncher keeps the program up to date."));
                continue;
            }
            if (settings::crosshair_row_hidden(o.key)) continue;  // (crosshair off; colors only for Standard)
            if (settings::preset_row_hidden(o.key)) continue;  // (the difficulty's four: only for Custom)
            if (!std::strcmp(o.key, "game_mode") && !settings::game_modes_available()) continue;  // (Arcade only)
            if (!std::strcmp(o.key, "language")) continue;  // (on the Game files page, with its language pack)
            if (std::strcmp(section, o.section)) {
                section = o.section;
                ImGui::Spacing();
                if (page.sections.size() > 1) ImGui::SeparatorText(TR(section));
            }
            const bool locked = settings::overridden(o.key);
            const std::string cur = settings::get(o.key);
            const bool res_row = !std::strcmp(o.key, "res_scale");  // (choices show the render size)
            auto label_of = [&](const settings::Choice& c) { return res_row ? resolution_label(c.value, TR(c.label)) : std::string(TR(c.label)); };
            std::string cur_label = cur;
            for (const auto& c : o.choices)
                if (cur == c.value) cur_label = label_of(c);
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(TR(o.label));
            ImGui::SameLine(label_w);
            const bool ff_row = !std::strcmp(o.key, "cheat_fast_forward");  // + its key, next to it
            ImGui::SetNextItemWidth(ff_row ? ImGui::GetContentRegionAvail().x * 0.3f : -1.0f);
            ImGui::BeginDisabled(locked);
            if (ImGui::BeginCombo((std::string("##") + o.key).c_str(), cur_label.c_str())) {
                for (const auto& c : o.choices) {
                    if (!std::strcmp(o.key, "renderer") && !std::strcmp(c.value, "vulkan") && !vulkan_built()) continue;
                    const bool sel = cur == c.value;
                    if (ImGui::Selectable(label_of(c).c_str(), sel)) settings::set(o.key, c.value);
                    if (sel) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled | ImGuiHoveredFlags_DelayShort)) {
                if (locked) tooltip(TR("Set by %s=%s in the environment"), o.env, cur.c_str());
                else if (*o.help) tooltip("%s", TR(o.help));
            }
            if (ff_row) {
                const ImGuiStyle& st = ImGui::GetStyle();
                const float dw = ImGui::CalcTextSize(TR("Default")).x + st.FramePadding.x * 2;
                const bool cap = g_cap.player == 2 && g_cap.action == 3;
                const std::string bind = settings::get("fast_forward");
                ImGui::SameLine();
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
                const std::string text = cap ? capture_prompt()
                                             : TR("Hold: ") + (bind.empty() ? std::string(TR("(none)")) : pretty_list(bind));
                if (ImGui::Button((text + "##ffkey").c_str(), ImVec2(ImGui::GetContentRegionAvail().x - dw - st.ItemSpacing.x, 0)))
                    g_cap = {2, 3, false, SDL_GetTicks()};
                ImGui::PopStyleVar();
                if (!cap && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
                    tooltip("%s", TR("The key or button to hold for fast-forward. Click, then press it."));
                ImGui::SameLine();
                if (ImGui::Button(TR("Default##ffkey"), ImVec2(dw, 0)))
                    for (const auto& d : settings::options())
                        if (!std::strcmp(d.key, "fast_forward")) settings::set("fast_forward", d.def);
            }
            if (!std::strcmp(o.key, "cheat_turbo") && cur == "2") {  // each player's Turbo button, right under the cheat
                const ImGuiStyle& st = ImGui::GetStyle();
                const int a = 10;  // (io::input::kActions: "rapid")
                for (int p = 0; p < 2; ++p) {
                    ImGui::PushID(1000 + p);
                    const std::string k = key_of(p, io::input::kActions[a]);
                    const bool cap = g_cap.player == p && g_cap.action == a;
                    ImGui::AlignTextToFramePadding();
                    ImGui::TextUnformatted(p == 0 ? TR("Turbo button (player 1)") : TR("Turbo button (player 2)"));
                    ImGui::SameLine(label_w);
                    const float bw = ImGui::CalcTextSize(TR("Clear")).x + st.FramePadding.x * 2;
                    const float tw = ImGui::GetContentRegionAvail().x - 3 * (bw + st.ItemSpacing.x);
                    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
                    ImGui::Button(cap ? capture_prompt().c_str() : pretty_list(settings::get(k.c_str())).c_str(), ImVec2(tw, 0));
                    ImGui::PopStyleVar();
                    if (!cap && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
                        tooltip("%s", TR("Hold it to keep firing (the guns that fire once per pull). Set: press the key or button."));
                    ImGui::SameLine();
                    if (ImGui::Button(TR("Set"), ImVec2(bw, 0))) g_cap = {p, a, false, SDL_GetTicks()};
                    ImGui::SameLine();
                    if (ImGui::Button("+", ImVec2(bw, 0))) g_cap = {p, a, true, SDL_GetTicks()};
                    ImGui::SameLine();
                    if (ImGui::Button(TR("Clear"), ImVec2(bw, 0))) settings::set(k.c_str(), "");
                    ImGui::PopID();
                }
            }
            if (!std::strcmp(o.key, "ic_cards") && cur == "1") card_rows(label_w);  // (each player's card)
            if (!std::strcmp(o.key, "crosshair_size") && settings::get("crosshair_style") == "custom")
                crosshair_image_rows(win, label_w);  // (only for the Custom style)
            if (!std::strcmp(o.key, "shader_cache") && cur == "0") {
                ImGui::SetCursorPosX(label_w);
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f),
                                   "%s", TR("Warning: with the shader cache off the game will stutter whenever something "
                                   "new appears, every time you play."));
                ImGui::PopTextWrapPos();
            }
        }
        }
        ImGui::EndChild();
        ImGui::EndTabItem();
        }
        static const bool open_controls = std::getenv("GSQUAD_LAUNCHER_TAB") && !std::strcmp(std::getenv("GSQUAD_LAUNCHER_TAB"), "controls");
        const bool controls_open =
            ImGui::BeginTabItem((std::string(TR("Controls")) + "###controls").c_str(), nullptr, (open_controls && ImGui::GetFrameCount() < 3 ? ImGuiTabItemFlags_SetSelected : 0) | tab_flags(4));
        if (ImGui::IsItemFocused()) g_tab_focus_now = true;
        if (controls_open) {
            g_tab_cur = 4;
            ImGui::BeginChild("controls", ImVec2(0, -footer), ImGuiChildFlags_NavFlattened);
            if (g_tab_arrived) ImGui::SetScrollY(0);
            if (std::getenv("GSQUAD_LAUNCHER_SCROLL") && ImGui::GetFrameCount() > 3) ImGui::SetScrollY(ImGui::GetScrollMaxY());
            controls_page(label_w);
            ImGui::EndChild();
            ImGui::EndTabItem();
        }
        if (kNetplayTab) {
            // (GSQUAD_NETPLAY_PAGE: back from a netplay game -- this tab first)
            static const bool np_first = std::getenv("GSQUAD_NETPLAY_PAGE") || (std::getenv("GSQUAD_LAUNCHER_TAB") && !std::strcmp(std::getenv("GSQUAD_LAUNCHER_TAB"), "netplay"));
            const bool np_open = ImGui::BeginTabItem((std::string(TR("Netplay")) + "###netplay").c_str(), nullptr, (np_first && ImGui::GetFrameCount() < 3 ? ImGuiTabItemFlags_SetSelected : 0) | tab_flags(5));
            if (ImGui::IsItemFocused()) g_tab_focus_now = true;
            if (np_open) {
                g_tab_cur = 5;
                ImGui::BeginChild("netplay", ImVec2(0, -footer), ImGuiChildFlags_NavFlattened);
                if (g_tab_arrived) ImGui::SetScrollY(0);
                netplay_page(label_w);
                {
                    // Hosting, or in a lobby: the page scrolls to its end once (Ready / Start / Leave in view), and
                    // the gamepad's cursor goes to Ready (np_lobby).
                    static netplay::State last = netplay::State::Idle;
                    static int to_end = 0;
                    const netplay::State now = netplay::status().state;
                    // (GSQUAD_LAUNCHER_SCROLL=top, testing: the lobby's top stays in view, for screenshots)
                    static const bool top = std::getenv("GSQUAD_LAUNCHER_SCROLL") && !std::strcmp(std::getenv("GSQUAD_LAUNCHER_SCROLL"), "top");
                    if (!top && now != last && (now == netplay::State::Connected || now == netplay::State::Hosting)) {
                        to_end = 3;  // (a few frames: the page's height settles)
                        if (now == netplay::State::Connected) g_np_focus_ready = true;
                    }
                    last = now;
                    if (to_end > 0) --to_end, ImGui::SetScrollHereY(1.0f);
                }
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
        }
        {
            static bool first = true;
            // (GSQUAD_LAUNCHER_TAB=files, testing: this tab first)
            const bool missing = first && (!install::installed() || (std::getenv("GSQUAD_LAUNCHER_TAB") && !std::strcmp(std::getenv("GSQUAD_LAUNCHER_TAB"), "files")));
            first = false;
            // A failed install shows why on this tab: switch to it once.
            static bool failed_shown = false;
            const bool failed = install::progress().state == 3;
            const bool show_failure = failed && !failed_shown;
            failed_shown = failed;
            const bool files_open =
                ImGui::BeginTabItem((std::string(TR("Game files")) + "###files").c_str(), nullptr, (missing || show_failure ? ImGuiTabItemFlags_SetSelected : 0) | tab_flags(6));
            if (ImGui::IsItemFocused()) g_tab_focus_now = true;
            if (files_open) {
                g_tab_cur = 6;
                ImGui::BeginChild("files", ImVec2(0, -footer), ImGuiChildFlags_NavFlattened);
                if (g_tab_arrived) ImGui::SetScrollY(0);
                if (std::getenv("GSQUAD_LAUNCHER_SCROLL") && ImGui::GetFrameCount() > 3) ImGui::SetScrollY(ImGui::GetScrollMaxY());
                game_files_page(win, label_w);
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
        }
        ImGui::EndTabBar();
        g_tab_want = -1;
        // Netplay: the host started (both ready): both launchers close into the game, a moment later (for the
        // other side to hear Start too).
        {
            const netplay::Status ns = netplay::status();
            if (ns.state == netplay::State::Connected && ns.lobby.starting && install::installed()) {
                static Uint64 seen = 0;
                if (!seen) seen = SDL_GetTicks();
                if (SDL_GetTicks() - seen > 600) {
                    netplay::begin_game();
                    play = true;
                    done = true;
                }
            }
        }

        ImGui::Spacing();
        const float bw = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) / 2;
        ImGui::PushStyleColor(ImGuiCol_Button, theme::kPlay);
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, theme::kPlayHover);
        if (ImGui::IsWindowAppearing() || g_focus_play) {
            ImGui::SetKeyboardFocusHere();
            if (g_focus_play) ImGui::SetNavCursorVisible(true);  // (Start: show where the focus went)
            g_focus_play = false;
        }
        // One button: PLAY once the game is installed; before that INSTALL installs from the
        // picked files. It doesn't start the game: the launcher stays open on Settings so players
        // can set things up first, and the button becomes PLAY.
        static bool install_pressed = false;
        install::Progress& ipr = install::progress();
        const bool installing = ipr.state == 1;
        const bool ready = !installing && install::installed();
        const bool can_install = !installing && !ready && !g_files.pic.empty() && !g_files.chd.empty();
        if (install_pressed && !installing) {
            install_pressed = false;
            if (ready) g_just_installed = g_show_settings = true;
        }
        char label[256];
        const bool in_lobby = netplay::status().state == netplay::State::Connected;
        if (ready && in_lobby) std::snprintf(label, sizeof label, "%s", TR("PLAY (netplay: the host starts)"));
        else if (ready) std::snprintf(label, sizeof label, "%s", TR("PLAY"));
        else if (installing) std::snprintf(label, sizeof label, TR("Installing... %d%%"), int(ipr.fraction * 100.0f));
        else if (can_install) std::snprintf(label, sizeof label, "%s", TR("INSTALL"));
        else std::snprintf(label, sizeof label, "%s", TR("PLAY (pick your game files first)"));
        ImGui::BeginDisabled((!ready && !can_install) || in_lobby);
        const bool pressed = ImGui::Button(label, ImVec2(bw, 0)) || (g_press_main && (ready || can_install));
        g_press_main = false;
        if (pressed) {
            if (ready) {
                play = true;
                done = true;
            } else {
                settings::save();  // keep the chosen install folder
                install::start(g_files);
                install_pressed = true;
            }
        }
        ImGui::EndDisabled();
        ImGui::PopStyleColor(2);
        ImGui::SameLine();
        if (ImGui::Button(TR("Quit"), ImVec2(bw, 0))) done = true;
        ImGui::Spacing();
        if (g_just_installed && ready)
            ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), "%s", TR("Installed. Check the settings, then press PLAY."));
        // The log, for bug reports (it holds no personal information: see log.h).
        if (!log::folder().empty()) {
            if (ImGui::Button(TR("Open log folder"))) SDL_OpenURL(("file://" + log::folder()).c_str());
            if (ImGui::IsItemHovered())
                tooltip("%s", TR("ghostsquad.log describes your system, settings and any problems (no names or folder paths).\n"
                                  "Attach it when reporting a problem."));
            ImGui::SameLine();
        }
        ImGui::TextDisabled(TR("Settings: %s"), privacy::scrub(settings::file_path()).c_str());  // (in screenshots too)
        if (g_update_dismissed && updater::state() == updater::State::kAvailable) {  // "Not now": offer again here
            ImGui::SameLine();
            const std::string l = TR("Update to ") + updater::latest_version();
            if (ImGui::SmallButton(l.c_str())) g_update_dismissed = g_update_opened = false;
        }
        update_window();
        // Down past the last row goes round to the top (tabs), up from the top to the bottom.
        ImGui::NavMoveRequestTryWrapping(ImGui::GetCurrentWindow(), ImGuiNavMoveFlags_LoopY);
        // (only when the focus moves there by keys / gamepad -- not a click, and not every frame: the mouse wheel)
        g_tab_focus_now = g_tab_focus_now && GImGui->NavCursorVisible;
        g_tab_arrived = g_tab_focus_now && !g_tab_focused;
        g_tab_focused = g_tab_focus_now;
        g_tab_focus_now = false;
        ImGui::End();

        ImGui::Render();
        SDL_SetRenderScale(ren, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
        SDL_SetRenderDrawColor(ren, 15, 18, 26, 255);
        SDL_RenderClear(ren);
        draw_background(ren);
        SDL_SetRenderScale(ren, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), ren);
        // GSQUAD_LAUNCHER_AUTODIR=folder (testing): pick it as the install folder at frame 3.
        if (const char* ad = std::getenv("GSQUAD_LAUNCHER_AUTODIR"); ad && ImGui::GetFrameCount() == 3) {
            std::lock_guard lk(g_pick_m);
            g_picked[2] = ad;
        }
        // GSQUAD_LAUNCHER_AUTOINSTALL="zip|chd" (testing): pick these files and press INSTALL at
        // frame 5, as a player would.
        if (const char* ai = std::getenv("GSQUAD_LAUNCHER_AUTOINSTALL"); ai && ImGui::GetFrameCount() == 5) {
            const std::string v = ai;
            const size_t bar = v.find('|');
            if (bar != std::string::npos) {
                g_files = {v.substr(0, bar), v.substr(bar + 1)};
                g_files_init = true;
                g_press_main = true;
            }
        }
        netplay_resume();
        // GSQUAD_NETPLAY_HOST=port / GSQUAD_NETPLAY_JOIN=address (testing): host, or join that host, at frame 3;
        // GSQUAD_NETPLAY_AUTOSTART=1: ready as soon as connected, and the host starts when both are.
        if (ImGui::GetFrameCount() == 3 && !std::getenv("GSQUAD_NETPLAY_PAGE")) {  // (not again after a game: resumed)
            std::string e;
            if (const char* nh = std::getenv("GSQUAD_NETPLAY_HOST")) netplay::host("Host", uint16_t(std::atoi(nh)), e);
            if (const char* nj = std::getenv("GSQUAD_NETPLAY_JOIN")) netplay::join("Guest", nj, e);
            if (!e.empty()) std::fprintf(stderr, "[netplay] %s\n", e.c_str());
        }
        if (std::getenv("GSQUAD_NETPLAY_AUTOSTART") && ImGui::GetFrameCount() % 30 == 0) {
            const netplay::Status ns = netplay::status();
            if (ns.state == netplay::State::Connected && ns.ping_ms >= 0) {
                if (!(ns.is_host ? ns.lobby.host_ready : ns.lobby.guest_ready)) netplay::set_ready(true);
                else if (ns.is_host && ns.lobby.guest_ready) netplay::start();
            }
        }
        // GSQUAD_LAUNCHER_AUTOPLAY=N (testing): press PLAY after N frames, as a player would.
        if (const char* ap = std::getenv("GSQUAD_LAUNCHER_AUTOPLAY"); ap && ImGui::GetFrameCount() >= std::atoi(ap) &&
                                                                  install::progress().state != 1 && install::installed()) {
            play = true;
            done = true;
        }
        // GSQUAD_LAUNCHER_SHOT=file.ppm: save the launcher as drawn (from frame 20, 10 frames after any
        // install has finished) and close it (testing).
        static bool shot_taken = false;
        static int idle_frames = 0;  // frames since no install is running
        const bool update_busy = updater::state() == updater::State::kChecking || updater::state() == updater::State::kDownloading;
        idle_frames = install::progress().state == 1 || update_busy ? 0 : idle_frames + 1;
        if (const char* shot = std::getenv("GSQUAD_LAUNCHER_SHOT");
            shot && !shot_taken && ImGui::GetFrameCount() >= 20 && idle_frames >= 10 &&
            ImGui::GetFrameCount() >= 20 + 4 * (std::getenv("GSQUAD_LAUNCHER_NAV") ? std::atoi(std::getenv("GSQUAD_LAUNCHER_NAV")) : 0) +
                                         4 * (std::getenv("GSQUAD_LAUNCHER_PAD") ? int(std::strlen(std::getenv("GSQUAD_LAUNCHER_PAD"))) / 2 : 0) &&
            (!std::getenv("GSQUAD_LAUNCHER_MOUSE") || ImGui::GetTime() >= 1.0) &&  // (a tooltip needs a moment)
            (!std::getenv("GSQUAD_NETPLAY_HOST") || netplay::status().ping_ms >= 0)) {  // (hosting: the lobby, once joined)
            shot_taken = true;
            if (SDL_Surface* s = SDL_RenderReadPixels(ren, nullptr)) {
                SDL_Surface* rgb = SDL_ConvertSurface(s, SDL_PIXELFORMAT_RGB24);
                if (std::FILE* f = rgb ? std::fopen(shot, "wb") : nullptr) {
                    std::fprintf(f, "P6\n%d %d\n255\n", rgb->w, rgb->h);
                    for (int y = 0; y < rgb->h; ++y) std::fwrite(static_cast<const char*>(rgb->pixels) + y * rgb->pitch, 1, size_t(rgb->w) * 3, f);
                    std::fclose(f);
                }
                if (rgb) SDL_DestroySurface(rgb);
                SDL_DestroySurface(s);
            }
            done = true;
        }
        SDL_RenderPresent(ren);
        if (g_np_save_at && SDL_GetTicks() >= g_np_save_at) g_np_save_at = 0, settings::save();
        {  // (the log: launcher frames that took long -- a sticky-feeling menu)
            static Uint64 last = 0;
            static int logged = 0;
            const Uint64 now = SDL_GetTicks();
            if (last && now - last > 70 && ImGui::GetFrameCount() > 30 && logged < 30)
                ++logged, std::fprintf(stderr, "[launcher] slow frame: %llu ms\n", (unsigned long long)(now - last));
            last = now;
        }
    }
    if (g_np_save_at) g_np_save_at = 0, settings::save();

    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    if (g_art.bg) SDL_DestroyTexture(g_art.bg);
    if (g_art.logo) SDL_DestroyTexture(g_art.logo);
    g_art = Art{};
    ImGui::DestroyContext();
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    if (play && !settings::save()) std::fprintf(stderr, "[launcher] could not save the settings file\n");
    if (!netplay::in_game()) netplay::disconnect();  // (a lobby left open: closed, the other player told)
    platform::unset_env("GSQUAD_NETPLAY_PAGE");
    return play;
}

}  // namespace gsq::launcher
