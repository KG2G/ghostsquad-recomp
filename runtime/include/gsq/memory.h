// Guest physical/virtual memory layout (Chihiro = Xbox with 128 MiB RAM).
//
//   0x00000000 - 0x07FFFFFF  RAM (128 MiB). XBE is loaded at 0x00010000.
//   0x08000000 - 0x0FFFFFFF  extra RAM for the game's virtual memory (heaps; NtAllocateVirtualMemory), not on
//                            the arcade board: there a reservation costs no memory until it is committed, here
//                            it is backed at once, so heaps that reserve big and grow (1, 2, 4 MB ...) ate the
//                            128 MiB the game's graphics need (Mission Level 16, missions 1->2->3: out of memory).
//                            Kept out of the 128 MiB, the arcade RAM stays for contiguous (GPU, sound, USB) memory.
//                            Host memory is only used for pages that are touched.
//   0x80000000 - 0x87FFFFFF  kernel mirror of RAM (same backing pages); 0x88000000 - 0x8FFFFFFF the extra RAM's
//   0xF0000000 - 0xF7FFFFFF  contiguous/"physical" mirror used by D3D/MmAllocateContiguousMemory
//   0xFD000000 - 0xFDFFFFFF  NV2A MMIO (PGRAPH, PFIFO, PRAMIN, ...)
//   0xFE800000 - 0xFE87FFFF  MCPX APU MMIO
//   0xFFFF0000 + ordinal     sentinel addresses for kernel HLE thunks (never mapped)
//
// The whole 4 GiB guest range is reserved up front (PROT_NONE) and RAM is
// committed via a memfd mapped at every mirror, so writes through one alias
// are visible through the others. MMIO ranges stay unmapped: touching them
// faults, which is where an MMIO trap handler (or explicit accessors) will go.
#pragma once
#include <cstdint>
#include <string>

namespace gsq::mem {

constexpr uint32_t kRamSize = 128u << 20;                       // the arcade's RAM
constexpr uint32_t kExtraBase = kRamSize, kExtraSize = 128u << 20;  // extra RAM for virtual memory (see above)
constexpr uint32_t kMemSize = kRamSize + kExtraSize;              // all guest memory, from address 0
constexpr uint32_t kPhysMask = kMemSize - 1;                      // a physical address (strips the mirror bits)
constexpr uint32_t kRamMirrors[] = {0x00000000, 0x80000000, 0xF0000000};
constexpr uint32_t kNv2aBase = 0xFD000000, kNv2aSize = 0x01000000;
constexpr uint32_t kApuBase = 0xFE800000, kApuSize = 0x00080000;

bool init(std::string& err);
// Map RAM [ram_offset, ram_offset+size) a second time at guest address `guest` (e.g. NV2A PRAMIN).
bool map_ram_alias(uint32_t guest, uint32_t ram_offset, uint32_t size);
void shutdown();

}  // namespace gsq::mem
