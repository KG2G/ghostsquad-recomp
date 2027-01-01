// PGRAPH Kelvin (NV097) renderer.
//
// Consumes Kelvin methods (state captured in a method-indexed array) and
// renders into the guest surfaces in RAM, so scan-out sees the result with no
// copies. Current backend is a software rasteriser:
//   vertex programs (interpreted) / basic fixed-function transform,
//   inline / indexed / array vertex fetch, all primitive types,
//   perspective-correct triangles, textures (swizzled/linear, 16/32-bit,
//   DXT1/3/5, paletted), register combiners + final combiner,
//   alpha test, depth test, blending, colour mask, clears.
#pragma once
#include <cstdint>
#include <functional>
#include <string>

namespace gsq::gpu::pgraph {

struct Host {
    const uint32_t* kelvin;                    // method state, index = method / 4
    std::function<uint32_t(uint32_t)> dma_base;  // DMA object instance -> physical base
    std::function<uint32_t(uint32_t)> dma_limit; // DMA object instance -> limit (0 for none)
};

void init(const Host& host);
void method(uint32_t m, uint32_t data);  // called after kelvin[m/4] = data
// The 2D image blit (NV062 surfaces + NV09F blit, SRCCOPY): a w x h block from src (x, y) to dst (x, y); addresses
// are physical, pitches in bytes, bpp 1/2/4. Runs in command order (GPU thread).
void image_blit(uint32_t src, uint32_t src_pitch, int sx, int sy, uint32_t dst, uint32_t dst_pitch, int dx, int dy, int w, int h,
                int bpp);
// Vertex data in bulk: `n` dwords for INLINE_ARRAY (0x1818), ARRAY_ELEMENT16 (0x1800) or ARRAY_ELEMENT32 (0x1808)
// -- the same as n method() calls, without the per-dword dispatch (hundreds of thousands a frame in heavy scenes).
bool vertex_data(uint32_t m, const uint32_t* p, uint32_t n);  // false: not one of those (use method())
std::string profile_report();            // time spent since the last call (GSQUAD_FPS)

}  // namespace gsq::gpu::pgraph
