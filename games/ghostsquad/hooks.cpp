// Ghost Squad: hooks into lifted guest functions (config/hooks.txt) and per-vblank game patches.
// No game-specific patches yet; only the generic developer tools (RAM poke / watch / dump).
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "vc3/helpers.h"
#include "vc3/memory.h"
#include "vc3/recomp.h"
#include "game_state.h"
#include "kernel/ps.h"
#include "scheduler.h"
#include "platform.h"

namespace vc3 {

void request_scene_skip() {}

std::atomic<unsigned long> g_vblanks{0};  // per_vblank calls (for logs)

// Not known yet for Ghost Squad: treat both players as in a game (crosshairs always shown).
bool player_in_game(int) { return true; }

namespace {
std::vector<uint32_t> hex_list(const char* env) {
    std::vector<uint32_t> v;
    if (const char* e = std::getenv(env))
        for (const char* p = e; *p;) {
            char* end;
            v.push_back(uint32_t(std::strtoul(p, &end, 16)));
            p = *end ? end + 1 : end;
        }
    return v;
}
}  // namespace

void per_vblank() {
    const unsigned long vb = g_vblanks.fetch_add(1, std::memory_order_relaxed) + 1;
    game::progress_tick(vb);
    // Open files: a line each time a new hundred is passed (a leak shows as a climbing count; at the system's limit,
    // often 1024 for desktop apps, files fail to open and the game crashes).
    if (vb % 60 == 0) {
        static int logged = 0;
        const int n = platform::open_file_count();
        if (n / 100 > logged / 100) {
            std::fprintf(stderr, "[files] %lu: %d open files\n", vb, n);
            logged = n;
        }
    }
    // VC3_DUMP_THREADS=V,V,... (testing): at those vblanks, log what every guest thread is doing.
    if (static const char* dt = std::getenv("VC3_DUMP_THREADS"); dt)
        for (const char* p = dt; *p;) {
            char* end;
            if (std::strtoul(p, &end, 10) == vb)
                std::fprintf(stderr, "[threads] vblank %lu: %s\n%s", vb, sched::describe_lock().c_str(),
                             kernel::ps::dump_threads().c_str());
            p = *end ? end + 1 : end;
        }
    // VC3_RAM_POKE=ADDR=VAL@VBLANK[+],... (hex address, decimal value): write a guest byte at that
    // vblank, or every vblank from it with '+'.
    struct Poke { uint32_t addr; uint8_t val; unsigned long from; bool keep; };
    static const std::vector<Poke> pokes = [] {
        std::vector<Poke> v;
        if (const char* e = std::getenv("VC3_RAM_POKE"))
            for (const char* p = e; *p;) {
                char* end;
                Poke k{uint32_t(std::strtoul(p, &end, 16)), 0, 0, false};
                if (*end == '=') k.val = uint8_t(std::strtoul(end + 1, &end, 10));
                if (*end == '@') k.from = std::strtoul(end + 1, &end, 10);
                if (*end == '+') k.keep = true, ++end;
                v.push_back(k);
                p = *end ? end + 1 : end;
            }
        return v;
    }();
    for (const Poke& k : pokes)
        if (vb == k.from || (k.keep && vb > k.from)) wr<uint8_t>(k.addr, k.val);
    // VC3_RAM_WATCH=ADDR,...: log changes of those guest bytes per vblank.
    static const std::vector<uint32_t> watch = hex_list("VC3_RAM_WATCH");
    static std::vector<int> last(watch.size(), -1);
    for (size_t i = 0; i < watch.size(); ++i)
        if (const int b = rd<uint8_t>(watch[i]); b != last[i]) {
            std::fprintf(stderr, "[watch] vblank %lu %#x: %d -> %d\n", vb, watch[i], last[i], b);
            last[i] = b;
        }
    // VC3_RAM_DUMP=N,N,...: guest RAM 0-16 MiB (VC3_RAM_DUMP_MB) at those vblanks -> work/ramdump/N.bin.
    if (const char* dump = std::getenv("VC3_RAM_DUMP"))
        for (const char* p = dump; *p;) {
            char* end;
            if (std::strtoul(p, &end, 10) == vb) {
                std::filesystem::create_directories("work/ramdump");
                if (std::FILE* f = std::fopen(("work/ramdump/" + std::to_string(vb) + ".bin").c_str(), "wb")) {
                    const char* mb = std::getenv("VC3_RAM_DUMP_MB");
                    std::fwrite(host_ptr(0), 1, size_t(mb ? std::atoi(mb) : 16) << 20, f);
                    std::fclose(f);
                }
            }
            p = *end ? end + 1 : end;
        }
}

// The game's debug print (printf-like, compiled out in the arcade build): VC3_GAME_PRINT=1 logs its messages.
void game_print(Cpu& c) {
    static const bool on = std::getenv("VC3_GAME_PRINT") != nullptr;
    if (!on) return;
    const u32 fmt = rd<u32>(c.esp + 4);
    u32 arg = c.esp + 8;
    std::string out;
    auto cstr = [](u32 a) {
        std::string r;
        for (int i = 0; a && i < 512; ++i) { const char ch = char(rd<u8>(a + u32(i))); if (!ch) break; r += ch; }
        return r;
    };
    const std::string f = cstr(fmt);
    for (size_t i = 0; i < f.size(); ++i) {
        if (f[i] != '%') { out += f[i]; continue; }
        size_t j = i + 1;
        while (j < f.size() && std::strchr("-+ #0123456789.lhI", f[j])) ++j;
        if (j >= f.size()) break;
        std::string spec = f.substr(i, j - i + 1);
        char buf[600];
        const char t = f[j];
        if (t == '%') out += '%';
        else if (t == 's') { std::snprintf(buf, sizeof buf, "%s", cstr(rd<u32>(arg)).c_str()); out += buf; arg += 4; }
        else if (t == 'f' || t == 'g' || t == 'e') { std::snprintf(buf, sizeof buf, "%f", rd<double>(arg)); out += buf; arg += 8; }
        else if (t == 'c') { out += char(rd<u32>(arg)); arg += 4; }
        else {
            for (char& ch : spec) if (ch == 'l' || ch == 'h' || ch == 'I') ch = ' ';
            spec.erase(std::remove(spec.begin(), spec.end(), ' '), spec.end());
            std::snprintf(buf, sizeof buf, spec.c_str(), rd<u32>(arg)); out += buf; arg += 4;
        }
        i = j;
    }
    while (!out.empty() && (out.back() == '\n' || out.back() == '\r')) out.pop_back();
    std::fprintf(stderr, "[game] %s\n", out.c_str());
}

bool guest_hook(Cpu& c, uint32_t entry) {
    switch (entry) {
        case 0x00049770: case 0x00049bc0: game_print(c); return false;
        case 0x000e98b7:
            // XAPI start-up (XDK 5788): patches kernel code by kernel version and, without a debug monitor,
            // narrows the GDT code segment to the kernel's INIT section, found through the kernel image's PE
            // header at 0x80010000. There's no kernel image or GDT here: skip it (a plain `ret`).
            c.esp += 4;
            return true;
    }
    return false;
}

}  // namespace vc3
