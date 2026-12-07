/* A contended sys_lwmutex_trylock answers CELL_EBUSY (0x8001000A).
 *
 * The production handler of runtime/ppu/ppu_sysprx.cpp runs here over
 * big-endian stub guest memory and one semaphore, as the handler uses on the
 * semaphore path (initial count 1, maximum 1). Two guest contexts on one host
 * thread meet on one lwmutex: free, held by the other thread, held by the
 * same thread, and free again. tools/test_lwmutex_trylock_busy.py writes the
 * handler and its three defines into TRYLOCK_EXTRACT before this file
 * compiles. No game input. */
#include "../../platform/win32_compat.h"   /* <windows.h> on Windows, the POSIX shims elsewhere */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define GUEST_SIZE 0x10000u
static uint8_t g_guest[GUEST_SIZE];
static HANDLE g_sem;

struct ppu_context { uint64_t gpr[32]; uint64_t lr; uint64_t thread_id; };
struct LwmSlot { long holder; long long acq_us; int acq_fences; long long acq_cpu_us; };

static uint32_t be32(uint32_t a)
{
    return (uint32_t)g_guest[a] << 24 | (uint32_t)g_guest[a + 1] << 16 |
           (uint32_t)g_guest[a + 2] << 8 | (uint32_t)g_guest[a + 3];
}

static uint32_t vm_read32(uint32_t a) { return be32(a); }

static void vm_write32(uint32_t a, uint32_t v)
{
    g_guest[a] = (uint8_t)(v >> 24); g_guest[a + 1] = (uint8_t)(v >> 16);
    g_guest[a + 2] = (uint8_t)(v >> 8); g_guest[a + 3] = (uint8_t)v;
}

static HANDLE lwm_sem(uint32_t) { return g_sem; }
static int lwm_trace(void) { return 0; }
static struct LwmSlot* lwm_find(uint32_t) { return 0; }
static long long lwm_now_us(void) { return 0; }
static int g_gcm_ref_pub_count;
static long long ppu_thread_cpu_us(uint32_t) { return 0; }

#include TRYLOCK_EXTRACT

#define LWM      0x3000u
#define THREAD_A 0x1111u
#define THREAD_B 0x2222u
#define EBUSY64  0xFFFFFFFF8001000Aull

static int failures;

static void expect(const char* what, int ok)
{
    printf("%s: %s\n", what, ok ? "ok" : "FAILED");
    if (!ok) failures++;
}

static int trylock(ppu_context* ctx, uint32_t thread)
{
    memset(ctx, 0, sizeof *ctx);
    ctx->gpr[3] = LWM;
    ctx->thread_id = thread;
    sys_lwmutex_trylock(ctx);
    return (int)(int32_t)(uint32_t)ctx->gpr[3];
}

int main(void)
{
    ppu_context a, b;
    g_sem = CreateSemaphoreA(0, 1, 1, 0);
    if (!g_sem) { printf("no semaphore\n"); return 2; }
    memset(g_guest, 0, sizeof g_guest);

    /* Free: the caller owns the lwmutex. */
    int rc = trylock(&a, THREAD_A);
    expect("free lwmutex: CELL_OK", rc == 0);
    expect("free lwmutex: owner and count are stamped once", be32(LWM + LWM_OWNER) == THREAD_A && be32(LWM + LWM_RECUR) == 1);

    /* Held by the other thread: CELL_EBUSY, nothing changes. */
    rc = trylock(&b, THREAD_B);
    expect("held by another thread: CELL_EBUSY (0x8001000A)", rc == (int32_t)0x8001000Au);
    expect("held by another thread: the result is the sign-extended 64-bit code", b.gpr[3] == EBUSY64);
    expect("held by another thread: owner and count stay", be32(LWM + LWM_OWNER) == THREAD_A && be32(LWM + LWM_RECUR) == 1);

    /* Held by the other thread, asked again: still CELL_EBUSY. */
    rc = trylock(&b, THREAD_B);
    expect("held by another thread, second call: CELL_EBUSY", rc == (int32_t)0x8001000Au);
    expect("held by another thread, second call: owner stays", be32(LWM + LWM_OWNER) == THREAD_A);

    /* Held by the same thread: recursive count, CELL_OK. */
    rc = trylock(&a, THREAD_A);
    expect("held by the same thread: CELL_OK", rc == 0);
    expect("held by the same thread: count is 2", be32(LWM + LWM_RECUR) == 2);

    /* The owner releases twice (count 2 to 1 keeps the lock, 1 to 0 releases). */
    vm_write32(LWM + LWM_RECUR, 0);
    vm_write32(LWM + LWM_OWNER, 0);
    ReleaseSemaphore(g_sem, 1, 0);

    rc = trylock(&b, THREAD_B);
    expect("released: CELL_OK for the other thread", rc == 0);
    expect("released: the other thread owns it", be32(LWM + LWM_OWNER) == THREAD_B && be32(LWM + LWM_RECUR) == 1);

    CloseHandle(g_sem);
    if (failures) printf("FAIL %d\n", failures); else printf("PASS\n");
    return failures ? 1 : 0;
}
