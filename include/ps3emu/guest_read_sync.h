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
/* Nonzero after `vm_read_sync_mark_range` marks its first page. No function
 * clears a mark, so the flag stays nonzero. While it is zero,
 * `vm_cpu_read_sync` reads no table byte. One merged definition per program
 * (like ps3_vm_watch_hook in vm_watch_hooks.h): a unit that calls
 * `vm_cpu_read_sync` without runtime/memory/guest_read_sync.c still links. */
/* selectany on Windows with every compiler, weak elsewhere: see the comment
 * on ps3_vm_watch_hook. */
#if defined(_WIN32)
__declspec(selectany) volatile uint32_t vm_read_sync_any = 0;
#else
__attribute__((weak)) volatile uint32_t vm_read_sync_any = 0;
#endif
void vm_read_sync_set_handler(vm_read_sync_handler handler, void *opaque);
int vm_read_sync_mark_range(uint32_t address, uint64_t bytes);
void vm_read_sync_dispatch(uint32_t address, uint32_t bytes);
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
#ifdef __cplusplus
}
#endif
#endif
