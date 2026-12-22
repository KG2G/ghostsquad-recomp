#include "game_overlay.h"

#include <atomic>
#include <mutex>

namespace gsq::game_overlay {

namespace {
std::mutex g_m;
std::shared_ptr<const gpu::dev::UiDraw> g_draw, g_scene;
// The last combined picture and what it was made from (rebuilt only when one of them changes). The pieces are held,
// not just their addresses: a freed one's address came back for the next one now and then, and the stale picture
// stayed up (the aim dot lagged behind).
struct Made {
    std::shared_ptr<const gpu::dev::UiDraw> game, top;
    float x = 0, y = 0, w = 0, h = 0;
    std::shared_ptr<const gpu::dev::UiDraw> out;
} g_made;
}  // namespace

std::atomic<bool> g_hold_req{false};
std::atomic<float> g_screen_h{0.0f};
float screen_height() { return g_screen_h.load(std::memory_order_relaxed); }
std::atomic<float> g_screen_side{0.0f};
float screen_side() { return g_screen_side.load(std::memory_order_relaxed); }
std::atomic<void (*)()> g_tick{nullptr};
void request_hold(bool on) { g_hold_req = on; }
bool hold_requested() { return g_hold_req; }
void set_tick(void (*fn)()) { g_tick = fn; }
void tick() {
    if (auto fn = g_tick.load()) fn();
}

void set(std::shared_ptr<const gpu::dev::UiDraw> d) {
    std::lock_guard lk(g_m);
    g_draw = std::move(d);
}
void set_scene(std::shared_ptr<const gpu::dev::UiDraw> d) {
    std::lock_guard lk(g_m);
    g_scene = std::move(d);
}
std::shared_ptr<const gpu::dev::UiDraw> scene() {
    std::lock_guard lk(g_m);
    return g_scene;
}
std::shared_ptr<const gpu::dev::UiDraw> get() {
    std::lock_guard lk(g_m);
    return g_draw;
}

std::shared_ptr<const gpu::dev::UiDraw> combined(float x, float y, float w, float h, std::shared_ptr<const gpu::dev::UiDraw> top) {
    g_screen_h.store(h, std::memory_order_relaxed);
    g_screen_side.store(w > 0 ? std::max(0.0f, x) * 640.0f / w : 0.0f, std::memory_order_relaxed);
    const auto game = get();
    if (!game) return top;
    std::lock_guard lk(g_m);
    if (g_made.out && g_made.game == game && g_made.top == top && g_made.x == x && g_made.y == y && g_made.w == w && g_made.h == h)
        return g_made.out;
    auto d = std::make_shared<gpu::dev::UiDraw>();
    const float sx = w / 640.0f, sy = h / 480.0f;
    d->vtx = game->vtx;
    for (auto& v : d->vtx) v.x = x + v.x * sx, v.y = y + v.y * sy;
    d->idx = game->idx;
    for (auto c : game->cmds) {
        c.clip[0] = x + c.clip[0] * sx, c.clip[1] = y + c.clip[1] * sy, c.clip[2] = x + c.clip[2] * sx, c.clip[3] = y + c.clip[3] * sy;
        d->cmds.push_back(c);
    }
    d->textures = game->textures;
    d->version = game->version * 1000003u + (top ? top->version : 0);
    if (top) {
        const auto vbase = uint32_t(d->vtx.size()), ibase = uint32_t(d->idx.size());
        d->vtx.insert(d->vtx.end(), top->vtx.begin(), top->vtx.end());
        d->idx.insert(d->idx.end(), top->idx.begin(), top->idx.end());
        for (auto c : top->cmds) {
            c.vtx_off += vbase, c.idx_off += ibase;
            d->cmds.push_back(c);
        }
        d->textures.insert(d->textures.end(), top->textures.begin(), top->textures.end());
    }
    g_made = {game, top, x, y, w, h, d};
    return d;
}

}  // namespace gsq::game_overlay
