/* CPU reads of device-owned guest pages must observe completed device writes. */
#ifndef PS3RECOMP_GUEST_READ_SYNC_H
#define PS3RECOMP_GUEST_READ_SYNC_H
#include <stdint.h>
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#endif
#ifdef __cplusplus
extern "C" {
#endif
typedef void (*vm_read_sync_handler)(uint32_t address, uint32_t bytes, void *opaque);
extern volatile unsigned char vm_read_sync_pages[1u << 20];
/* Nonzero after `vm_read_sync_mark_range` marks its first page, and from then
 * on. While it is zero, `vm_cpu_read_sync` reads no table byte. */
extern volatile uint32_t vm_read_sync_any;
void vm_read_sync_set_handler(vm_read_sync_handler handler, void *opaque);
int vm_read_sync_mark_range(uint32_t address, uint64_t bytes);
void vm_read_sync_dispatch(uint32_t address, uint32_t bytes);
/* Hook of the fast memory path of the PPU (PPU_FM4). After
 * `vm_read_sync_mark_range` marked its pages and set the flag, it calls
 * the hook with the first and the last page of the range. The hook sets
 * the page byte of the fast memory path for these pages, and for the page
 * before the range. NULL (the start): only the marks are set. The paths
 * of the fast memory before PPU_FM4 test the marks inline, so they need
 * no hook. Install it before the first mark, as the handler. */
typedef void (*vm_read_sync_mark_hook)(unsigned first_page, unsigned last_page);
void vm_read_sync_set_mark_hook(vm_read_sync_mark_hook hook);

/* Hook of the page before a range (PPU_FM4). vm_read_sync_mark_edge calls
 * it with the first page of a range that is marked already. The mark hook
 * gives the page before a range only its read route bit, and the alias
 * table can clear that bit, so a mark of such a range must set the bit
 * again. The hook sets it. Install it with the mark hook. NULL
 * (the start): vm_read_sync_mark_edge answers 0. */
typedef void (*vm_read_sync_edge_hook)(unsigned first_page);
void vm_read_sync_set_edge_hook(vm_read_sync_edge_hook hook);
/* The part of a second `vm_read_sync_mark_range` of a marked range that can
 * change state: the page before the range. The marks, the flag and the page
 * bytes of the range stay set. Returns 1 when the edge hook ran. Returns 0
 * when first_page is 0 or when a hook is not installed: then the caller
 * marks the range again. */
int vm_read_sync_mark_edge(unsigned first_page);

/* The marks of whole pages end: no surface touches them any more. Only the
 * thread that marks may call it, after the last pending device bytes of the
 * pages landed or lost their owner. A client that still sees the old mark
 * takes the handler, which finds no surface. The unmark hook gives the page
 * bytes of the fast memory path (PPU_FM4) back; NULL (the start): only the
 * marks go. */
typedef void (*vm_read_sync_unmark_hook)(unsigned first_page, unsigned last_page);
void vm_read_sync_set_unmark_hook(vm_read_sync_unmark_hook hook);
void vm_read_sync_unmark_range(unsigned first_page, unsigned last_page);

/* The title gave [address, address+bytes) to a new owner: its allocator handed
 * out memory of that old block again. The handler returns when no device
 * surface of the old owner can write there any more, so it can wait for the
 * device. A surface gets its marks when its first draw is recorded, and a depth
 * surface has none, so a range without a mark is reported too. NULL (the
 * start): nothing. */
void vm_memory_given_set_handler(vm_read_sync_handler handler, void *opaque);
void vm_memory_given(uint32_t address, uint32_t bytes);

/* Small immutable native views. The provider must establish device visibility
 * before filling the staging buffer. No installed provider means unavailable;
 * this API never substitutes an unsynchronized guest-memory read.
 *
 * Installation/removal requires quiescent callers, as does handler lifetime.
 * Callers keep guest source allocations alive and own the range descriptors
 * and destination throughout the call.
 * Destination writes are transactional, including provider rejection/failure.
 */
#define VM_READ_SNAPSHOT_MAX_RANGES 16u
#define VM_READ_SNAPSHOT_MAX_BYTES 4096u
typedef struct VmReadSnapshotRange {
    uint32_t address, bytes, output_offset;
} VmReadSnapshotRange;
enum {
    VM_READ_SNAPSHOT_FAILED = -2,
    VM_READ_SNAPSHOT_INVALID = -1,
    VM_READ_SNAPSHOT_UNAVAILABLE = 0,
    VM_READ_SNAPSHOT_OK = 1
};
typedef int (*vm_read_snapshot_handler)(const VmReadSnapshotRange *ranges,
    uint32_t count, void *staging, uint32_t output_bytes, void *opaque);
void vm_read_snapshot_set_handler(vm_read_snapshot_handler handler, void *opaque);
int vm_read_snapshot(const VmReadSnapshotRange *ranges, uint32_t count,
    void *destination, uint32_t output_bytes);
static inline unsigned char vm_read_sync_page(unsigned index) {
#if defined(_MSC_VER) && !defined(__clang__)
    return (unsigned char)_InterlockedCompareExchange8((volatile char *)&vm_read_sync_pages[index],0,0);
#else
    return __atomic_load_n(&vm_read_sync_pages[index], __ATOMIC_ACQUIRE);
#endif
}
static inline void vm_cpu_read_sync(uint32_t address, uint32_t bytes) {
    if (!bytes || (uint64_t)address+bytes > UINT64_C(0x100000000)) return;
#if defined(_MSC_VER) && !defined(__clang__)
    if (!_InterlockedCompareExchange((volatile long *)&vm_read_sync_any, 0, 0)) return;
#else
    if (!__atomic_load_n(&vm_read_sync_any, __ATOMIC_ACQUIRE)) return;
#endif
    unsigned first=address>>12, last=(unsigned)(((uint64_t)address+bytes-1)>>12);
    for (unsigned page=first;page<=last;page++)
        if(vm_read_sync_page(page)) { vm_read_sync_dispatch(address,bytes); return; }
}
/* CPU writes of device-owned guest pages. The device wrote its surface before
 * this store, so the pending device bytes land first and the store goes on top
 * of them. Without that order a later read copies the surface over the store.
 * The marked pages are those of the reads. The handler is a separate one: NULL
 * (the start) means that a store synchronizes nothing. */
void vm_write_sync_set_handler(vm_read_sync_handler handler, void *opaque);
void vm_write_sync_dispatch(uint32_t address, uint32_t bytes);
static inline void vm_cpu_write_sync(uint32_t address, uint32_t bytes) {
    if (!bytes || (uint64_t)address+bytes > UINT64_C(0x100000000)) return;
#if defined(_MSC_VER) && !defined(__clang__)
    if (!_InterlockedCompareExchange((volatile long *)&vm_read_sync_any, 0, 0)) return;
#else
    if (!__atomic_load_n(&vm_read_sync_any, __ATOMIC_ACQUIRE)) return;
#endif
    unsigned first=address>>12, last=(unsigned)(((uint64_t)address+bytes-1)>>12);
    for (unsigned page=first;page<=last;page++)
        if(vm_read_sync_page(page)) { vm_write_sync_dispatch(address,bytes); return; }
}
#ifdef __cplusplus
}
#endif
#endif
