#include <cerrno>
#include "baseboard.h"
#include "platform.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

#include "io/cards.h"
#include "io/jvs.h"
#include "io/outputs.h"
#include "log.h"
#include "io/ohci.h"
#include "io/usb.h"

namespace gsq::io::baseboard {

using u8 = uint8_t;

namespace {

bool trace() {
    static const bool on = std::getenv("GSQUAD_TRACE_USB") != nullptr;
    return on;
}

// EEPROM contents as one region (layout of MAME's "others" region, word-swapped):
//   0x0000 ic10_g24lc64.bin (8 KiB: base board firmware data, serial, region at 0x1F10)
//   0x2000 ic11_24lc024.bin (128 B)
//   0x2080 pc20_g24lc64.bin (8 KiB, read by the AN2131SC)
std::vector<uint8_t> g_region(0x4080, 0xFF);

void load_eeproms() {
    const char* dir = std::getenv("GSQUAD_BIOS_DIR");
    const std::string base = dir ? dir : "work/bios";
    struct { const char* file; size_t off, size; } files[] = {
        {"ic10_g24lc64.bin", 0x0000, 0x2000}, {"ic11_24lc024.bin", 0x2000, 0x80}, {"pc20_g24lc64.bin", 0x2080, 0x2000}};
    for (const auto& f : files) {
        const std::string path = base + "/" + f.file;
        std::FILE* fp = std::fopen(path.c_str(), "rb");
        if (!fp) { std::fprintf(stderr, "[baseboard] missing %s (base board EEPROM)\n", path.c_str()); continue; }
        const size_t n = std::fread(&g_region[f.off], 1, f.size, fp);
        std::fclose(fp);
        for (size_t i = 0; i + 1 < n; i += 2) std::swap(g_region[f.off + i], g_region[f.off + i + 1]);  // ROM_LOAD16_WORD_SWAP
    }
}

// ---- Battery-backed storage the game writes: the AN2131QC's external memory (a 128 KiB SRAM on the
// base board; the game keeps its test-menu settings and bookkeeping there -- 0x2DC bytes at 0x8400) and
// the EEPROMs. Without these the cabinet "forgets" every test-menu change at the next start. Kept in the
// data folder (work/hdd, next to the hard-disk images), opened on the game's first request: the
// launcher can still switch folders after init().
constexpr size_t kSramSize = 0x20000;
std::vector<uint8_t> g_sram(kSramSize, 0);
bool g_backup_ready = false;
// (GSQUAD_HDD_DIR: another data folder -- netplay plays from a fresh one, the same on both PCs.)
std::string hdd_dir() { const char* e = std::getenv("GSQUAD_HDD_DIR"); return e && *e ? e : "work/hdd"; }
std::string g_sram_file, g_eeprom_file;  // (ensure_backup)

void ensure_backup() {
    if (g_backup_ready) return;
    g_backup_ready = true;
    std::error_code ec;
    g_sram_file = hdd_dir() + "/baseboard_sram.bin";
    g_eeprom_file = hdd_dir() + "/baseboard_eeprom.bin";  // g_region as the game last wrote it
    std::filesystem::create_directories(hdd_dir(), ec);
    if (std::FILE* f = std::fopen(g_sram_file.c_str(), "rb")) {
        if (std::fread(g_sram.data(), 1, g_sram.size(), f)) {}
        std::fclose(f);
    }
    if (std::FILE* f = std::fopen(g_eeprom_file.c_str(), "rb")) {
        std::vector<uint8_t> v(g_region.size());
        if (std::fread(v.data(), 1, v.size(), f) == v.size()) g_region = v;
        std::fclose(f);
    }
}

void save_file(const char* path, const std::vector<uint8_t>& data) {
    // Whole file each time (writes are rare: leaving the test menu, bookkeeping), via a temporary
    // file so a crash mid-write can't leave a half-written backup.
    const std::string tmp = std::string(path) + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) {
        std::fprintf(stderr, "[baseboard] can't write %s: %s (%d open files)\n", tmp.c_str(), std::strerror(errno),
                     platform::open_file_count());
        return;
    }
    const bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
    if (std::fclose(f) != 0 || !ok) { std::fprintf(stderr, "[baseboard] can't write %s\n", tmp.c_str()); return; }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {  // some Windows file systems won't replace an existing file by rename
        std::filesystem::remove(path, ec);
        std::filesystem::rename(tmp, path, ec);
    }
    if (ec) std::fprintf(stderr, "[baseboard] can't replace %s: %s\n", path, ec.message().c_str());
}

// IC cards (the game's CARD setting, GSQUAD_IC_CARDS): without it no card is ever "in" a reader.
bool cards_on() {
    static const bool on = [] { const char* e = std::getenv("GSQUAD_IC_CARDS"); return e && !std::strcmp(e, "1"); }();
    return on;
}

// ------------------------------------------------------------------ JVS I/O board
// The cabinet's JVS I/O board (MAME: jvs13551). message() takes a packet body (commands, no sync/len/sum) and
// produces the raw reply in MAME's jvs_host format: {0x00, len, status, reports...}.
class Jvs13551 {
public:
    bool address_set() const { return address_ >= 0; }

    std::vector<uint8_t> message(uint8_t dest, const uint8_t* s, size_t n) {
        std::vector<uint8_t> r;
        if (n == 2 && s[0] == 0xF1) {  // set address
            address_ = s[1];
            r = {0x01, 0x01};
        } else if (dest == 0xFF || int(dest) == address_) {
            r.push_back(0x01);  // status: normal
            begin_poll();
            poll_coins();
            size_t i = 0;
            while (i < n) {
                const int used = command(s + i, n - i, r);
                if (used <= 0) { r.push_back(0x02); break; }  // unknown command
                i += size_t(used);
            }
        } else {
            return {};
        }
        std::vector<uint8_t> out = {0x00, uint8_t(r.size() + 1)};
        out.insert(out.end(), r.begin(), r.end());
        return out;
    }

private:
    int address_ = -1;
    uint16_t coins_[2] = {};
    bool prev_coin_[2] = {};

    void poll_coins() {
        const auto st = state();
        for (int i = 0; i < 2; ++i) {
            if (st.coin[i] && !prev_coin_[i]) coins_[i] = uint16_t((coins_[i] + 1) & 0x3FFF);
            prev_coin_[i] = st.coin[i];
        }
    }

    // Returns bytes consumed (0 = unsupported).
    int command(const uint8_t* s, size_t n, std::vector<uint8_t>& r) {
        auto str = [&](const char* t) { r.insert(r.end(), t, t + std::strlen(t) + 1); };
        switch (s[0]) {
            case 0xF0:  // reset (F0 D9)
                if (n < 2) return 0;
                address_ = -1;
                return 2;
            case 0x10: r.push_back(1); str("ghostsquad-recomp;JVS I/O board (emulated)"); return 1;  // (the game doesn't check the ID)
            case 0x11: r.push_back(1); r.push_back(0x11); return 1;  // command format version
            case 0x12: r.push_back(1); r.push_back(0x20); return 1;  // JVS version
            case 0x13: r.push_back(1); r.push_back(0x10); return 1;  // communication version
            case 0x14:                                               // feature list
                r.push_back(1);
                r.insert(r.end(), {0x01, 2, 13, 0,    // switches: 2 players, 13 buttons
                                   0x02, 2, 0, 0,     // coins: 2 slots
                                   0x03, 8, 16, 0,    // analog: 8 channels, 16 bits
                                   0x12, 6, 0, 0,     // general outputs: 6
                                   0x00});
                return 1;
            case 0x20: {  // switches(players, bytes per player)
                if (n < 3) return 0;
                const auto st = state();
                r.push_back(1);
                r.push_back(uint8_t((st.test ? 0x80 : 0)));
                for (int p = 0; p < s[1]; ++p) {
                    const auto& g = st.gun[p < 2 ? p : 0];
                    uint16_t v = 0;
                    if (p < 2) {
                        // Ghost Squad cabinet wiring (its INPUT TEST): change = ACTION, pedal = CHANGE (shot selector)
                        if (g.start) v |= 0x8000;
                        if (st.service && p == 0) v |= 0x4000;
                        if (g.trigger) v |= 0x0200;
                        if (g.offscreen) v |= 0x0100;  // gun screen sensor: set = pointing off screen
                        // (The weapon cheat can take the button over: hooks.cpp, weapon_cheat.)
                        if (g.change && !change_taken(p)) v |= 0x0080;
                        if (g.pedal) v |= 0x0040;
                        if (cards_on() && cards::in_reader(p)) v |= 0x0020;  // the card reader's sensor: a card is in
                    }
                    for (int b = 0; b < s[2]; ++b) r.push_back(uint8_t(v >> (8 * (1 - b))));
                }
                return 3;
            }
            case 0x21:  // coin counters(slots)
                if (n < 2) return 0;
                r.push_back(1);
                for (int i = 0; i < s[1] && i < 2; ++i) { r.push_back(uint8_t(coins_[i] >> 8)); r.push_back(uint8_t(coins_[i])); }
                return 2;
            case 0x22: {  // analog(channels): ch0/1 = P1 X/Y, ch2/3 = P2 X/Y
                if (n < 2) return 0;
                const auto st = state();
                r.push_back(1);
                for (int ch = 0; ch < s[1]; ++ch) {
                    uint16_t v = 0x8000;
                    if (ch < 4) {
                        const auto& g = st.gun[ch / 2];
                        v = g.offscreen ? 0 : (ch & 1 ? g.y : g.x);
                    }
                    r.push_back(uint8_t(v >> 8));
                    r.push_back(uint8_t(v));
                }
                return 2;
            }
            case 0x30: case 0x31: {  // coin decrease / increase(slot, amount)
                if (n < 4) return 0;
                const int slot = s[1] - 1;
                const int amount = (s[2] << 8) | s[3];
                if (slot >= 0 && slot < 2) coins_[slot] = uint16_t((coins_[slot] + (s[0] == 0x30 ? -amount : amount)) & 0x3FFF);
                r.push_back(1);
                return 4;
            }
            case 0x32:  // general output(bytes, data...)
                if (n < 2 || n < size_t(2 + s[1])) return 0;
                if (std::getenv("GSQUAD_TRACE_JVS_OUT")) {
                    static std::string last;
                    std::string cur(reinterpret_cast<const char*>(s + 2), s[1]);
                    if (cur != last) {
                        last = cur;
                        std::fprintf(stderr, "[jvsout] %.1f s:", log::uptime());
                        for (unsigned char b : cur) std::fprintf(stderr, " %02x", b);
                        std::fprintf(stderr, "\n");
                    }
                }
                outputs::jvs_general(s + 2, s[1]);
                r.push_back(1);
                return 2 + s[1];
            case 0x38:  // general output 3
                if (n < 3) return 0;
                if (std::getenv("GSQUAD_TRACE_JVS_OUT")) std::fprintf(stderr, "[jvsout] %.1f s: out3 %02x %02x\n", log::uptime(), s[1], s[2]);
                r.push_back(1);
                return 3;
            default:
                std::fprintf(stderr, "[jvs] unsupported command %02x\n", s[0]);
                return 0;
        }
    }
};

Jvs13551 g_jvs;
std::mutex g_jvs_m;

// Simple bulk endpoint: a read cursor into a byte buffer (IN) or a write cursor (OUT).
struct Endpoint {
    std::vector<uint8_t> data;
    size_t pos = 0, remain = 0;
};

std::vector<uint8_t> descriptor(std::initializer_list<int> bytes) {
    std::vector<uint8_t> v;
    for (int b : bytes) v.push_back(uint8_t(b));
    return v;
}

std::vector<uint8_t> config(int total, int nendpoints, std::initializer_list<int> endpoints) {
    auto v = descriptor({0x09, 0x02, total & 0xFF, total >> 8, 0x01, 0x01, 0x00, 0x80, 0x96,
                         0x09, 0x04, 0x00, 0x00, nendpoints, 0xFF, 0x00, 0x00, 0x00});
    for (int ep : endpoints) {
        const auto e = descriptor({0x07, 0x05, ep, 0x02, 0x40, 0x00, 0x00});
        v.insert(v.end(), e.begin(), e.end());
    }
    return v;
}

// ------------------------------------------------------------------ AN2131QC: JVS bridge
class An2131qc : public usb::StandardDevice {
public:
    An2131qc() {
        device_desc_ = descriptor({0x12, 0x01, 0x00, 0x01, 0x60, 0x00, 0x00, 0x40, 0xA3, 0x0C, 0x02, 0x00, 0x08, 0x01, 0x01, 0x02, 0x00, 0x01});
        config_desc_ = config(0x58, 10, {0x01, 0x02, 0x03, 0x04, 0x05, 0x81, 0x82, 0x83, 0x84, 0x85});
        strings_ = {descriptor({0x04, 0x03, 0x00, 0x00}), descriptor({0x0A, 0x03, 'S', 0, 'E', 0, 'G', 0, 'A', 0}),
                    descriptor({0x0E, 0x03, 'B', 0, 'A', 0, 'S', 0, 'E', 0, 'B', 0x03, 0xFF, 0x0B})};
    }

protected:
    bool vendor_request(const usb::SetupPacket& s) override {
        if (trace()) std::fprintf(stderr, "[an2131qc] request %02x value=%04x index=%04x len=%u\n", s.bRequest, s.wValue, s.wIndex, s.wLength);
        ctl_.resize(s.wLength);
        for (size_t i = 0; i < ctl_.size(); ++i) ctl_[i] = uint8_t(0x50 ^ i);
        std::lock_guard lk(g_jvs_m);
        const uint8_t sense = g_jvs.address_set() ? 0 : 3;
        auto put = [&](size_t i, uint8_t v) { if (i < ctl_.size()) ctl_[i] = v; };
        // PINSA: bits 0-5 filter board DIP switches, bits 6-7 the filter board TEST/SERVICE
        // buttons (MAME's idle value 0x4B). Pressing a button toggles its bit.
        {
            const auto st = state();
            u8 pinsa = 0x4B;
            // The game also samples these, but mirroring TEST/SERVICE here as well as
            // in the JVS switch report makes the test menu see doubled / phantom
            // presses (e.g. releasing TEST advances the GUN ADJUSTMENT cursor), so
            // they are JVS-only unless GSQUAD_PINSA_BUTTONS is set.
            static const bool pinsa_buttons = std::getenv("GSQUAD_PINSA_BUTTONS") != nullptr;
            if (pinsa_buttons && st.test) pinsa ^= 0x80;     // filter board TEST button
            if (pinsa_buttons && st.service) pinsa ^= 0x40;  // filter board SERVICE button
            put(1, pinsa);
        }
        put(2, 0x52 | sense);  // PINSB: JVS sense line in bits 0-1
        put(3, 0x53);          // OUTB
        uint8_t status = 0;
        switch (s.bRequest) {
            case 0x16: set_in(1, g_region.data() + s.wValue, s.wIndex & 0xFF); break;          // read EEPROM 1 via EP1
            case 0x17: set_in(2, g_region.data() + 0x2000 + s.wValue, s.wIndex & 0xFF); break;  // read EEPROM 2 via EP2
            case 0x18:  // read external memory (SRAM) via EP3: address wValue, wIndex bytes
                ensure_backup();
                set_in(3, g_sram.data() + std::min<size_t>(s.wValue, kSramSize),
                       std::min<size_t>(s.wIndex, kSramSize - std::min<size_t>(s.wValue, kSramSize)));
                break;
            case 0x1D:  // write EEPROM 1 / EEPROM 2 / external memory: the data follows on EP1 / EP2 / EP3 OUT
            case 0x1E:
            case 0x1F: {
                ensure_backup();
                const int ep = s.bRequest - 0x1C;
                out_[ep] = {s.wValue, s.wIndex, {}};
                break;
            }
            case 0x1C: case 0x24: break;  // RTC
            case 0x19:  // fetch JVS replies prepared by 0x20, via EP4
                put(4, uint8_t(jvs_out_.size()));
                put(5, uint8_t(jvs_out_.size() >> 8));
                ep_[4].data = jvs_out_;
                ep_[4].pos = 0;
                ep_[4].remain = jvs_out_.size();
                jvs_out_.clear();
                break;
            case 0x20:  // send JVS packets: wIndex bytes follow on EP4 OUT
                if (jvs_out_.empty()) jvs_out_ = {0, 0};
                jvs_in_.clear();
                jvs_in_expected_ = s.wIndex;
                break;
            case 0x30:
                put(4, (s.wValue & 0xFF) == 0 ? 0 : ((s.wValue & 0xFF) < 128 ? 1 : 0));
                put(5, 0);
                break;
            default: status = 0x99; break;
        }
        put(0, status);
        return true;
    }

    int bulk(int ep, usb::Pid pid, uint8_t* buf, int len) override {
        if (pid == usb::Pid::In && ep < 6) {
            auto& e = ep_[ep];
            const int n = std::min<int>(len, int(e.remain));
            if (n > 0) std::memcpy(buf, e.data.data() + e.pos, size_t(n));
            e.pos += size_t(n);
            e.remain -= size_t(n);
            return n;
        }
        if (pid == usb::Pid::Out && ep == 4) {
            const int n = std::min<int>(len, int(jvs_in_expected_ - jvs_in_.size()));
            jvs_in_.insert(jvs_in_.end(), buf, buf + n);
            if (n > 0 && jvs_in_.size() == jvs_in_expected_) process_jvs();
            return n;
        }
        if (pid == usb::Pid::Out && ep >= 1 && ep <= 3) {
            auto& w = out_[ep];
            const int n = std::min<int>(len, int(w.expected - w.data.size()));
            if (n <= 0) return len;
            w.data.insert(w.data.end(), buf, buf + n);
            if (w.data.size() == w.expected) finish_write(ep);
            return n;
        }
        return len;  // other OUT endpoints: accept and ignore
    }

private:
    Endpoint ep_[6];
    struct PendingWrite { size_t addr = 0, expected = 0; std::vector<uint8_t> data; };
    PendingWrite out_[4];  // EP1 EEPROM 1, EP2 EEPROM 2, EP3 external memory

    void finish_write(int ep) {
        auto& w = out_[ep];
        std::lock_guard lk(g_jvs_m);
        if (trace()) std::fprintf(stderr, "[an2131qc] write %zu bytes at %#zx (EP%d)\n", w.data.size(), w.addr, ep);
        if (ep == 3) {
            for (size_t i = 0; i < w.data.size() && w.addr + i < kSramSize; ++i) g_sram[w.addr + i] = w.data[i];
            save_file(g_sram_file.c_str(), g_sram);
        } else {
            const size_t base = ep == 1 ? 0x0000 : 0x2000, size = ep == 1 ? 0x2000 : 0x80;
            for (size_t i = 0; i < w.data.size() && w.addr + i < size; ++i) g_region[base + w.addr + i] = w.data[i];
            save_file(g_eeprom_file.c_str(), g_region);
        }
        w = {};
    }
    std::vector<uint8_t> jvs_in_, jvs_out_;
    size_t jvs_in_expected_ = 0;

    void set_in(int ep, const uint8_t* p, size_t n) {
        ep_[ep].data.assign(p, p + n);
        ep_[ep].pos = 0;
        ep_[ep].remain = n;
    }

    // Host data: {0, npackets, then per packet: 0, 0xE0, dest, len, body(len-1), sum}.
    // Reply (EP4): {0, npackets, then per packet: node, 0, len16, 0xE0, raw reply..., sum}.
    void process_jvs() {
        const size_t np = jvs_in_.size() > 1 ? jvs_in_[1] : 0;
        size_t p = 2;
        std::lock_guard lk(g_jvs_m);
        for (size_t k = 0; k < np && p + 4 <= jvs_in_.size(); ++k) {
            ++p;  // leading 0
            if (jvs_in_[p] != 0xE0) break;
            const uint8_t dest = jvs_in_[p + 1], len = jvs_in_[p + 2];
            p += 3;
            if (p + len > jvs_in_.size() || len == 0) break;
            int sum = dest + len;
            for (int m = 0; m < len - 1; ++m) sum += jvs_in_[p + size_t(m)];
            if ((sum & 0xFF) != jvs_in_[p + len - 1]) { p += len; continue; }
            if (trace()) {
                std::fprintf(stderr, "[jvs] -> %02x:", dest);
                for (int m = 0; m < len - 1; ++m) std::fprintf(stderr, " %02x", jvs_in_[p + size_t(m)]);
                std::fprintf(stderr, "\n");
            }
            const auto reply = g_jvs.message(dest, &jvs_in_[p], size_t(len - 1));
            p += len;
            if (reply.empty()) continue;
            int rs = 0;
            for (uint8_t b : reply) rs += b;
            const size_t body = reply.size() + 2;  // 0xE0 + reply + sum
            jvs_out_.push_back(dest == 0xFF ? 0 : dest);
            jvs_out_.push_back(0);
            jvs_out_.push_back(uint8_t(body));
            jvs_out_.push_back(uint8_t(body >> 8));
            jvs_out_.push_back(0xE0);
            jvs_out_.insert(jvs_out_.end(), reply.begin(), reply.end());
            jvs_out_.push_back(uint8_t(rs));
            jvs_out_[1] = uint8_t(jvs_out_[1] + 1);
        }
    }
};

// ------------------------------------------------------------------ IC card readers
// Ghost Squad's card reader/writers, one per player on the AN2131SC's serial ports (player 1: port 1, player 2: port 0).
// The game asks only when the reader's card sensor (a JVS switch: Jvs13551) says a card is in: then REQ, COL (the
// card's serial), SEL, RED blocks 0-2 and 4-80; a save: REQ, COL (the same serial), SEL, WRT blocks 8-80.
// Frames both ways: command (BE16), payload length (BE16), payload, XOR of all the bytes before. A reply's command is
// the request's | 0x1000 and its payload starts with a status (BE16, 0 = done). The cards: io/cards.h.
class CardReader {
public:
    explicit CardReader(int player) : player_(player) {}

    void receive(const uint8_t* b, size_t n) {
        in_.insert(in_.end(), b, b + n);
        while (in_.size() >= 5) {
            const size_t len = size_t(in_[2]) << 8 | in_[3];
            if (len > 0x100) { in_.clear(); return; }  // (not in step: start again with the next frame)
            if (in_.size() < len + 5) return;
            uint8_t x = 0;
            for (size_t i = 0; i < len + 4; ++i) x ^= in_[i];
            const uint16_t cmd = uint16_t(in_[0] << 8 | in_[1]);
            const std::vector<uint8_t> payload(in_.begin() + 4, in_.begin() + long(len) + 4);
            const bool ok = x == in_[len + 4];
            in_.erase(in_.begin(), in_.begin() + long(len) + 5);
            if (ok) command(cmd, payload);
            else if (trace()) std::fprintf(stderr, "[card] P%d: bad checksum, command %04x\n", player_ + 1, cmd);
        }
    }
    // Reply bytes waiting for the game (up to max), removed.
    std::vector<uint8_t> take(size_t max) {
        const size_t n = std::min(max, out_.size());
        std::vector<uint8_t> v(out_.begin(), out_.begin() + long(n));
        out_.erase(out_.begin(), out_.begin() + long(n));
        return v;
    }
    size_t pending() const { return out_.size(); }

private:
    int player_;
    std::vector<uint8_t> in_, out_;
    bool selected_ = false;
    static constexpr uint16_t kHandle = 0x0001;

    void reply(uint16_t cmd, uint16_t status, const std::vector<uint8_t>& data = {}) {
        std::vector<uint8_t> f = {uint8_t((cmd | 0x1000) >> 8), uint8_t(cmd | 0x1000), 0, 0, uint8_t(status >> 8), uint8_t(status)};
        f.insert(f.end(), data.begin(), data.end());
        const size_t len = f.size() - 4;
        f[2] = uint8_t(len >> 8);
        f[3] = uint8_t(len);
        uint8_t x = 0;
        for (uint8_t b : f) x ^= b;
        f.push_back(x);
        if (out_.size() < 0x4000) out_.insert(out_.end(), f.begin(), f.end());
    }

    void command(uint16_t cmd, const std::vector<uint8_t>& p) {
        if (trace()) {
            std::fprintf(stderr, "[card] P%d <- %04x:", player_ + 1, cmd);
            for (uint8_t b : p) std::fprintf(stderr, " %02x", b);
            std::fprintf(stderr, "\n");
        }
        const size_t before = out_.size();
        switch (cmd) {
            case 0x20:  // REQ: a card in the reader?
                selected_ = false;
                if (cards::present(player_)) reply(cmd, 0x0000);
                else reply(cmd, kNoCard);
                break;
            case 0x21: {  // COL: the card's serial number
                uint8_t uid[8];
                if (!cards::present(player_)) { reply(cmd, kNoCard); break; }
                cards::serial(player_, uid);
                reply(cmd, 0x0000, std::vector<uint8_t>(uid, uid + 8));
                break;
            }
            case 0x22:  // SEL(serial): a handle for the card
                if (!cards::present(player_)) { reply(cmd, kNoCard); break; }
                selected_ = true;
                reply(cmd, 0x0000, {uint8_t(kHandle >> 8), uint8_t(kHandle)});
                break;
            case 0x34: {  // RED(handle, first block, count: BE16 each)
                if (p.size() < 6) { reply(cmd, kNoCard); break; }
                const size_t first = size_t(p[2]) << 8 | p[3], count = size_t(p[4]) << 8 | p[5];
                std::vector<uint8_t> d(count * cards::kBlockSize);
                if (!selected_ || !cards::read(player_, first, count, d.data())) { reply(cmd, kNoCard); break; }
                reply(cmd, 0x0000, d);
                break;
            }
            case 0x35: {  // WRT(handle, first block, count: BE16 each, then the data)
                if (p.size() < 6) { reply(cmd, kNoCard); break; }
                const size_t first = size_t(p[2]) << 8 | p[3], count = size_t(p[4]) << 8 | p[5];
                if (!selected_ || p.size() < 6 + count * cards::kBlockSize ||
                    !cards::write(player_, first, count, &p[6])) { reply(cmd, kNoCard); break; }
                reply(cmd, 0x0000);
                break;
            }
            case 0x27:  // HAL: done with the card
                selected_ = false;
                reply(cmd, 0x0000);
                break;
            default:  // (set-up commands: 0x10, 0x11, 0x14, 0x15, 0x16)
                reply(cmd, 0x0000);
                break;
        }
        if (trace() && out_.size() > before) {
            std::fprintf(stderr, "[card] P%d ->", player_ + 1);
            for (size_t i = before; i < out_.size(); ++i) std::fprintf(stderr, " %02x", out_[i]);
            std::fprintf(stderr, "\n");
        }
    }
    static constexpr uint16_t kNoCard = 0x8001;
};

// ------------------------------------------------------------------ AN2131SC: serial ports
// Port 0: send = request 0x22 then EP2 OUT, receive = request 0x1A then EP2 IN; port 1 the same with 0x23 / 0x1B / EP3.
class An2131sc : public usb::StandardDevice {
public:
    An2131sc() {
        device_desc_ = descriptor({0x12, 0x01, 0x00, 0x01, 0x60, 0x01, 0x00, 0x40, 0xA3, 0x0C, 0x03, 0x00, 0x10, 0x01, 0x01, 0x02, 0x00, 0x01});
        config_desc_ = config(0x3C, 6, {0x01, 0x02, 0x03, 0x81, 0x82, 0x83});
        strings_ = {descriptor({0x04, 0x03, 0x00, 0x00}), descriptor({0x0A, 0x03, 'S', 0, 'E', 0, 'G', 0, 'A', 0}),
                    descriptor({0x0E, 0x03, 'B', 0, 'A', 0, 'S', 0, 'E', 0, 'B', 0, 'D', 0})};
    }

protected:
    bool vendor_request(const usb::SetupPacket& s) override {
        if (trace() && s.bRequest != 0x1A && s.bRequest != 0x1B)
            std::fprintf(stderr, "[an2131sc] request %02x value=%04x index=%04x len=%u\n", s.bRequest, s.wValue, s.wIndex, s.wLength);
        ctl_.resize(s.wLength);
        for (size_t i = 0; i < ctl_.size(); ++i) ctl_[i] = uint8_t(0x50 ^ i);
        auto put = [&](size_t i, uint8_t v) { if (i < ctl_.size()) ctl_[i] = v; };
        put(1, 0); put(2, 0x52); put(3, 0x53); put(4, 0); put(5, 0); put(6, 0x56); put(7, 0x57);
        uint8_t status = 0;
        std::lock_guard lk(m_);
        switch (s.bRequest) {
            case 0x16:  // read EEPROM via EP1
                ep_[1].data.assign(g_region.begin() + 0x2080 + s.wValue, g_region.begin() + 0x2080 + s.wValue + (s.wIndex & 0xFF));
                ep_[1].pos = 0;
                ep_[1].remain = ep_[1].data.size();
                break;
            case 0x17: case 0x1E: status = 0x90; break;
            case 0x1A: case 0x1B: {  // port 0 / 1 receive: what's waiting (up to wIndex bytes) via EP2 / EP3
                const int port = s.bRequest - 0x1A;
                auto& e = ep_[2 + port];
                e.data = reader_[port].take(s.wIndex ? s.wIndex : 0x40);
                e.pos = 0;
                e.remain = e.data.size();
                put(4, uint8_t(e.data.size())); put(5, uint8_t(e.data.size() >> 8));
                break;
            }
            case 0x1D: case 0x22: case 0x23: case 0x25: case 0x26: case 0x27: case 0x28: case 0x31: break;
            case 0x2E: midi_rs232_ = uint8_t(s.wValue); break;
            case 0x2F: put(4, midi_rs232_); break;
            case 0x30: put(4, (s.wValue & 0xFF) == 0 ? 0 : ((s.wValue & 0xFF) < 128 ? 1 : 0)); put(5, 0); break;
            default: status = 0x99; break;
        }
        put(0, status);
        return true;
    }

    int bulk(int ep, usb::Pid pid, uint8_t* buf, int len) override {
        std::lock_guard lk(m_);
        if (pid == usb::Pid::In && ep >= 1 && ep <= 3) {
            Endpoint& e = ep_[ep];
            const int n = std::min<int>(len, int(std::min(e.remain, e.data.size() - e.pos)));
            if (n > 0) std::memcpy(buf, e.data.data() + e.pos, size_t(n));
            e.pos += size_t(n);
            e.remain -= size_t(n);
            return n;
        }
        if (pid == usb::Pid::Out && (ep == 2 || ep == 3)) {
            if (len > 0) reader_[ep - 2].receive(buf, size_t(len));
            return len;
        }
        return pid == usb::Pid::Out ? len : 0;
    }

private:
    std::mutex m_;
    Endpoint ep_[4];
    CardReader reader_[2] = {CardReader(1), CardReader(0)};  // port 0: player 2, port 1: player 1
    uint8_t midi_rs232_ = 0;
};

An2131qc g_qc;
An2131sc g_sc;

}  // namespace

void init() {
    load_eeproms();
    ohci::attach(0, 0, &g_qc);
    ohci::attach(0, 1, &g_sc);
}

}  // namespace gsq::io::baseboard
