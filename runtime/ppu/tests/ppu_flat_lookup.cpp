/* Fixture for runtime/ppu/ppu_flat_lookup.h and the production
 * ppu_register_function / ppu_lookup slice of runtime/ppu/ppu_loader.cpp. */
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "ppu_flat_lookup.h"

struct ppu_context;
typedef void (*ppu_fn)(ppu_context*);

#include PPU_FLAT_SLICE

static volatile int g_sink = 0;
static void fn_a(ppu_context*) { g_sink = 1; }
static void fn_b(ppu_context*) { g_sink = 2; }
static void fn_c(ppu_context*) { g_sink = 3; }
static void fn_d(ppu_context*) { g_sink = 4; }
static void fn_e(ppu_context*) { g_sink = 5; }
static void fn_f(ppu_context*) { g_sink = 6; }

static int fail(const char* msg)
{
    std::fprintf(stderr, "FAIL: %s\n", msg);
    return 1;
}

int main()
{
    if (fn_a == fn_b || fn_b == fn_e || fn_d == fn_e || fn_e == fn_f)
        return fail("distinct test functions folded to identical addresses");
    /* Empty table misses all addresses. */
    const uint32_t probe_addrs[] = {
        0u, 4u, 0x00010200u, 0x00D2ABE0u, 0x00FFFFFCu,
        0x01000000u, 0x01000004u, 0x30014DC4u, 0xFFFFFFFCu,
        0x00010201u, 0x00010202u, 0x00010203u
    };
    for (uint32_t a : probe_addrs) {
        if (ppu_flat_get(&g_fn_flat, a) != nullptr)
            return fail("empty flat table returned non-null");
        if (ppu_lookup(a) != nullptr)
            return fail("empty lookup returned non-null");
    }

    /* Address 0 must never populate slot 0 in the flat table. */
    ppu_flat_put(&g_fn_flat, 0u, (void*)fn_a);
    if (ppu_flat_get(&g_fn_flat, 0u) != nullptr)
        return fail("address 0 entered flat table");

    /* Low aligned EBOOT addresses enter flat table and resolve via flat path. */
    const uint32_t low_addrs[] = { 0x00000004u, 0x00010200u, 0x00D2ABE0u, 0x00FFFFFCu };
    const ppu_fn low_fns[]     = { fn_a, fn_b, fn_c, fn_d };
    for (int i = 0; i < 4; ++i) {
        ppu_register_function(low_addrs[i], low_fns[i]);
        if (ppu_flat_get(&g_fn_flat, low_addrs[i]) != (void*)low_fns[i])
            return fail("registered low address missing from flat table");
        if (ppu_lookup(low_addrs[i]) != low_fns[i])
            return fail("ppu_lookup failed for low address");
    }

    /* Overwrite updates the flat table immediately, not only the hash table. */
    ppu_register_function(0x00010200u, fn_e);
    if (ppu_flat_get(&g_fn_flat, 0x00010200u) != (void*)fn_e)
        return fail("overwrite did not update flat table");
    if (ppu_lookup(0x00010200u) != fn_e)
        return fail("overwrite did not update ppu_lookup");

    /* Misaligned addresses never collide with aligned flat slots. */
    for (uint32_t off = 1u; off <= 3u; ++off) {
        const uint32_t bad = 0x00010200u + off;
        if (ppu_flat_get(&g_fn_flat, bad) != nullptr)
            return fail("misaligned address hit aligned flat slot");
        ppu_register_function(bad, fn_f);
        if (ppu_flat_get(&g_fn_flat, bad) != nullptr)
            return fail("misaligned address entered flat table");
        if (ppu_flat_get(&g_fn_flat, 0x00010200u) != (void*)fn_e)
            return fail("misaligned registration corrupted aligned flat slot");
        if (ppu_lookup(bad) != fn_f)
            return fail("misaligned address missed hash fallback");
    }

    /* High / PRX addresses (>= PPU_FLAT_LIMIT) bypass flat table and use hash. */
    const uint32_t high_addrs[] = { 0x01000000u, 0x01010200u, 0x30014DC4u, 0xFFFFFFFCu };
    for (uint32_t h : high_addrs) {
        if (ppu_flat_get(&g_fn_flat, h) != nullptr)
            return fail("high address hit flat table");
        ppu_register_function(h, fn_f);
        if (ppu_flat_get(&g_fn_flat, h) != nullptr)
            return fail("high address entered flat table");
        if (ppu_lookup(h) != fn_f)
            return fail("high address missed hash fallback");
    }
    if (ppu_flat_get(&g_fn_flat, 0x00010200u) != (void*)fn_e)
        return fail("high address aliased low flat slot");

    /* Verify ppu_lookup actually uses the flat table before probing g_fn. */
    const uint32_t flat_only_addr = 0x00040000u;
    ppu_flat_put(&g_fn_flat, flat_only_addr, (void*)fn_d);
    if (ppu_lookup(flat_only_addr) != fn_d)
        return fail("ppu_lookup did not check flat table first");
    ppu_flat_put(&g_fn_flat, flat_only_addr, nullptr);

    /* Multi-threaded publish + overwrite + lookup stress test. */
    constexpr uint32_t kBase = 0x00200000u;
    constexpr uint32_t kCount = 2048u;
    std::atomic<bool> done{false};
    std::atomic<int> bad_reads{0};
    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&]() {
            while (!done.load(std::memory_order_acquire)) {
                for (uint32_t k = 0; k < kCount; ++k) {
                    void* p = ppu_flat_get(&g_fn_flat, kBase + k * 4u);
                    if (p != nullptr && p != (void*)fn_a && p != (void*)fn_b)
                        bad_reads.fetch_add(1, std::memory_order_relaxed);
                }
            }
        });
    }
    for (uint32_t k = 0; k < kCount; ++k)
        ppu_flat_put(&g_fn_flat, kBase + k * 4u, (void*)fn_a);
    for (uint32_t k = 0; k < kCount; ++k)
        ppu_flat_put(&g_fn_flat, kBase + k * 4u, (void*)fn_b);
    done.store(true, std::memory_order_release);
    for (auto& th : readers) th.join();
    if (bad_reads.load() != 0)
        return fail("concurrent reader saw torn pointer");
    for (uint32_t k = 0; k < kCount; ++k) {
        if (ppu_flat_get(&g_fn_flat, kBase + k * 4u) != (void*)fn_b)
            return fail("final concurrent value mismatch");
    }

    std::printf("PASS\n");
    return 0;
}
