/* Direct-indexed flat dispatch table for low-address PPU functions.
 *
 * PS3 EBOOT code occupies aligned 4-byte addresses below 16 MiB
 * (0x00000004 .. 0x00FFFFFC). Indirect calls resolve these targets with one
 * range-and-alignment mask and one atomic load instead of hashing into the
 * open-addressing registry or thrashing a small per-thread cache.
 *
 * Address 0 is never stored so slot 0 remains null and preserves the
 * null-target sentinel path. Addresses at or above PPU_FLAT_LIMIT (such as
 * PRX code at 0x30000000+) and misaligned addresses return null and fall back
 * to the hash registry.
 */
#ifndef PS3EMU_PPU_FLAT_LOOKUP_H
#define PS3EMU_PPU_FLAT_LOOKUP_H

#include <atomic>
#include <cstdint>

static constexpr uint32_t PPU_FLAT_LIMIT    = 0x01000000u;
static constexpr uint32_t PPU_FLAT_SLOTS    = PPU_FLAT_LIMIT >> 2;
static constexpr uint32_t PPU_FLAT_BAD_MASK = (~(PPU_FLAT_LIMIT - 1u)) | 3u;

struct PpuFlatTable {
    std::atomic<void*> slots[PPU_FLAT_SLOTS];
};

static_assert(std::atomic<void*>::is_always_lock_free,
              "PpuFlatTable requires lock-free pointer atomics");

static inline bool ppu_flat_valid(uint32_t addr)
{
    return addr != 0u && (addr & PPU_FLAT_BAD_MASK) == 0u;
}

static inline void ppu_flat_put(PpuFlatTable* table, uint32_t addr, void* fn)
{
    if (ppu_flat_valid(addr))
        table->slots[addr >> 2].store(fn, std::memory_order_release);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline))
#endif
static inline void* ppu_flat_get(const PpuFlatTable* table, uint32_t addr)
{
#if defined(__GNUC__) || defined(__clang__)
    if (__builtin_expect((addr & PPU_FLAT_BAD_MASK) == 0u, 1))
#else
    if ((addr & PPU_FLAT_BAD_MASK) == 0u)
#endif
        return table->slots[addr >> 2].load(std::memory_order_acquire);
    return nullptr;
}

#endif
