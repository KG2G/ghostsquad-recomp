#include "gpu/grade.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <mutex>

namespace gsq::gpu::grade {
namespace {

float env(const char* name, float def) {
    const char* e = std::getenv(name);
    return e && *e ? float(std::atof(e)) : def;
}
std::atomic<float> g_brightness{env("GSQUAD_BRIGHTNESS", 0.0f)}, g_contrast{env("GSQUAD_CONTRAST", 1.0f)},
    g_gamma{env("GSQUAD_GAMMA", 1.0f)};

dev::Program g_prog;

// The console's own gamma ramp (the video DAC's palette the game sets, D3D SetGammaRamp): 256 entries per channel.
std::mutex g_ramp_m;
std::array<uint8_t, 768> g_ramp = [] {
    std::array<uint8_t, 768> a{};
    for (int i = 0; i < 256; ++i) a[size_t(i) * 3] = a[size_t(i) * 3 + 1] = a[size_t(i) * 3 + 2] = uint8_t(i);
    return a;
}();
std::atomic<bool> g_ramp_on{false};  // not the identity
// GSQUAD_HW_GAMMA=0 (testing): the game's gamma ramp ignored (the picture as before 0.1.4: darker than the cabinet's).
const bool g_ramp_off = [] { const char* e = std::getenv("GSQUAD_HW_GAMMA"); return e && *e == '0'; }();

// A triangle covering the target; texture coordinates 0..1 across it (clip y -1 = row 0), as smaa.cpp.
constexpr const char* kVs =
    "#version 450\n"
    "layout(location = 0) out vec2 vTex;\n"
    "void main() {\n"
    "    vec2 p = vec2((VERTEX_ID << 1) & 2, VERTEX_ID & 2);\n"
    "    vTex = p;\n"
    "    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
constexpr const char* kFs =
    "#version 450\n"
    "layout(std140, binding = 0) uniform GradeBlock { vec4 uGrade; vec4 uRamp[256]; };  // brightness, contrast, 1 / gamma, ramp on; the game's ramp\n"
    "layout(binding = 4) uniform sampler2D src;\n"
    "layout(location = 0) in vec2 vTex;\n"
    "layout(location = 0) out vec4 oColor;\n"
    "void main() {\n"
    "    vec4 c = texture(src, vTex);\n"
    "    vec3 v = clamp(c.rgb, 0.0, 1.0);\n"
    "    if (uGrade.w > 0.5) {  // the game's gamma ramp first (the cabinet's video output), between its entries\n"
    "        vec3 x = v * 255.0, i0 = floor(x), f = x - i0;\n"
    "        ivec3 a = ivec3(i0), b = min(a + 1, ivec3(255));\n"
    "        v = mix(vec3(uRamp[a.r].r, uRamp[a.g].g, uRamp[a.b].b), vec3(uRamp[b.r].r, uRamp[b.g].g, uRamp[b.b].b), f);\n"
    "    }\n"
    "    v = pow(v, vec3(uGrade.z));\n"
    "    v = (v - 0.5) * uGrade.y + 0.5 + uGrade.x;\n"
    "    oColor = vec4(clamp(v, 0.0, 1.0), c.a);\n"
    "}\n";

}  // namespace

void set(float brightness, float contrast, float gamma) {
    g_brightness = brightness;
    g_contrast = contrast > 0.0f ? contrast : 1.0f;
    g_gamma = gamma > 0.0f ? gamma : 1.0f;
}

void set_ramp_entry(int index, int channel, uint8_t value) {
    if (index < 0 || index > 255 || channel < 0 || channel > 2) return;
    std::lock_guard lk(g_ramp_m);
    g_ramp[size_t(index) * 3 + size_t(channel)] = value;
    bool identity = true;
    for (int i = 0; i < 768 && identity; ++i) identity = g_ramp[size_t(i)] == uint8_t(i / 3);
    g_ramp_on = !identity && !g_ramp_off;
}

bool enabled() {
    return g_ramp_on.load() || g_brightness.load() != 0.0f || g_contrast.load() != 1.0f || g_gamma.load() != 1.0f;
}

bool apply(dev::Device& d, dev::Tex src, dev::Tex dst, int w, int h) {
    if (!enabled() || w <= 0 || h <= 0) return false;
    if (!g_prog) g_prog = d.program(kVs, kFs);
    dev::Slice ubo;
    float* u = reinterpret_cast<float*>(d.stream(16 + 256 * 16, d.ubo_align(), ubo));
    if (!u) return false;
    u[0] = g_brightness.load();
    u[1] = g_contrast.load();
    u[2] = 1.0f / g_gamma.load();
    u[3] = g_ramp_on.load() ? 1.0f : 0.0f;
    {
        std::lock_guard lk(g_ramp_m);
        for (int i = 0; i < 256; ++i)
            for (int ch = 0; ch < 4; ++ch) u[4 + i * 4 + ch] = ch < 3 ? float(g_ramp[size_t(i) * 3 + size_t(ch)]) / 255.0f : 1.0f;
    }
    d.set_target(dst, dev::Tex{}, w, h);
    dev::DrawCall dc;
    dc.prog = g_prog;
    dc.ubo0 = ubo;
    dc.tex[0] = src;
    dc.samp[0].min = dc.samp[0].mag = dev::kNearest;  // texel for texel
    dc.samp[0].mip = dev::kMipNone;
    dc.samp[0].wrap_u = dc.samp[0].wrap_v = dev::kClampEdge;
    dc.first = 0;
    dc.count = 3;
    return d.draw(dc);
}

}  // namespace gsq::gpu::grade
