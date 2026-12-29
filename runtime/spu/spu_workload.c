/* spu_workload.c — SPU workload / task dispatch registry (see spu_workload.h).
 *
 * Maps a registered SPU image (by FNV-1a-64 content fingerprint) to its
 * pre-lifted native entry, loads the image into a 256 KB local store, and runs
 * it with the SPURS task ABI. cellSpurs's AddWorkload/CreateTask call
 * spu_workload_dispatch(); the registry is populated by the title's lifted set.
 */
#include "spu_workload.h"
#include "spu_lifted_job.h"   /* spu_run_lifted_job */
#include "../ps3_log.h"      /* ps3_log_verbose */
#include "ps3emu/loadtime_trace.h"   /* #11 load-stage timing (observer) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "spu_fingerprint_cache.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#include <errno.h>
#include "../platform/win32_compat.h"   /* LONG, InterlockedExchange, Sleep */
#endif
#include "spu_task_pool.h"              /* PS3RECOMP_SPU_TASK_POOL */

/* Set by the MFC DMA engine (spu_dma.h) when the cri task (image 22) issues a
 * real video-payload GET (>256B from a non-context EA) = it actually decoded,
 * as opposed to the 64-byte context handshake DMAs. The dispatcher's
 * YDKJ_CRI_RESUME poll-loop watches this to know real work arrived. */
int g_cri_video_dma = 0;

/* ---- fingerprint ------------------------------------------------------- */

static uint64_t spu_workload_fingerprint_raw(const void* data, size_t n)
{
    const uint8_t* p = (const uint8_t*)data;
    uint64_t h = 1469598103934665603ULL;          /* FNV offset basis */
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ULL;                     /* FNV prime */
    }
    return h;
}

uint64_t spu_workload_fingerprint(const void* data, size_t n)
{
    return spu_fp_cached(data, n, spu_workload_fingerprint_raw);
}

/* ---- registry ---------------------------------------------------------- */

#ifndef SPU_WORKLOAD_MAX
#define SPU_WORKLOAD_MAX 256
#endif

typedef struct {
    uint64_t            fp;
    spu_lifted_entry_fn fn;
    int                 image_id;
    uint32_t            lift_base;   /* LS base the image was linked at (0 =
                                      * module-relative lift) */
    const char*         name;
} spu_workload_entry;

static spu_workload_entry s_registry[SPU_WORKLOAD_MAX];
static unsigned           s_registry_count = 0;

void spu_workload_register_img_at(uint64_t fingerprint, spu_lifted_entry_fn fn,
                                  int image_id, uint32_t lift_base,
                                  const char* name)
{
    if (!fn) return;
    for (unsigned i = 0; i < s_registry_count; i++) {
        if (s_registry[i].fp == fingerprint) {     /* idempotent on fingerprint */
            s_registry[i].fn        = fn;
            s_registry[i].image_id  = image_id;
            s_registry[i].lift_base = lift_base;
            s_registry[i].name      = name;
            return;
        }
    }
    if (s_registry_count >= SPU_WORKLOAD_MAX) {
        fprintf(stderr, "[spu_workload] registry full (%u); dropping '%s'\n",
                SPU_WORKLOAD_MAX, name ? name : "?");
        return;
    }
    s_registry[s_registry_count].fp        = fingerprint;
    s_registry[s_registry_count].fn        = fn;
    s_registry[s_registry_count].image_id  = image_id;
    s_registry[s_registry_count].lift_base = lift_base;
    s_registry[s_registry_count].name      = name;
    s_registry_count++;
}

uint32_t spu_workload_img_base(uint64_t fingerprint)
{
    for (unsigned i = 0; i < s_registry_count; i++)
        if (s_registry[i].fp == fingerprint)
            return s_registry[i].lift_base;
    return 0;
}

void spu_workload_register_img(uint64_t fingerprint, spu_lifted_entry_fn fn,
                               int image_id, const char* name)
{
    spu_workload_register_img_at(fingerprint, fn, image_id, 0, name);
}

void spu_workload_register(uint64_t fingerprint, spu_lifted_entry_fn fn,
                           const char* name)
{
    spu_workload_register_img(fingerprint, fn, 0, name);
}

spu_lifted_entry_fn spu_workload_find(uint64_t fingerprint)
{
    for (unsigned i = 0; i < s_registry_count; i++)
        if (s_registry[i].fp == fingerprint)
            return s_registry[i].fn;
    return NULL;
}

spu_lifted_entry_fn spu_workload_find_img(uint64_t fingerprint, int* image_id_out)
{
    for (unsigned i = 0; i < s_registry_count; i++)
        if (s_registry[i].fp == fingerprint) {
            if (image_id_out) *image_id_out = s_registry[i].image_id;
            return s_registry[i].fn;
        }
    if (image_id_out) *image_id_out = 0;
    return NULL;
}

unsigned spu_workload_count(void) { return s_registry_count; }

/* ---- staged-codec content probes --------------------------------------- */

#ifndef SPU_STAGE_PROBE_MAX
#define SPU_STAGE_PROBE_MAX 16
#endif

#if SPU_STAGE_PROBE_MAX > 32
#error "SPU_STAGE_PROBE_MAX must stay at or below 32: the window mask is 32 bits"
#endif

typedef struct {
    uint64_t    fp;         /* FNV-1a-64 over the primary PT_LOAD file bytes */
    int         image_id;   /* lifted image whose function table resolves it */
    uint32_t    lift_base;  /* base the lift was linked at (module-relative: 0) */
    uint32_t    entry;      /* module offset of the entry (branch = base+entry) */
    uint32_t    seg_vaddr;  /* module offset the hashed segment loads at */
    uint32_t    seg_size;   /* hashed segment size (p_filesz) */
    const char* name;
    /* Self-modifying staged codecs (MS1 flashATRAC writes a pointer table
     * into its own text during the first entry run) invalidate their own
     * fingerprint. Once this probe has HIT at its lift base, later branches
     * with the same implied base dispatch without re-hashing. A re-staged
     * image rewrites pristine bytes, so a fresh hash still matches. */
    uint8_t     hit_once;
    /* Another probe has the same entry and lift base: two images stage at
     * one base and are first-entered at the same offset. The first hit of
     * this probe then says nothing about the bytes of a later branch, so
     * the probe hashes at every evaluation. */
    uint8_t     shared_entry;
    /* Bit i set: probe i hashes the same LS window against the same fp as
     * this probe (same fp, entry, seg_vaddr and seg_size). Own bit is set. */
    uint32_t    same_win;
} spu_stage_probe;

static spu_stage_probe s_probes[SPU_STAGE_PROBE_MAX];
static unsigned        s_probe_count = 0;

/* Same hashed window for a given pc: same fp, entry and segment. */
static int spu_probe_same_window(const spu_stage_probe* a, const spu_stage_probe* b)
{
    return a->fp == b->fp && a->entry == b->entry &&
           a->seg_vaddr == b->seg_vaddr && a->seg_size == b->seg_size;
}

static void spu_probe_link_windows(void)
{
    for (unsigned i = 0; i < s_probe_count; i++) {
        uint32_t mask = 0;
        uint8_t shared = 0;
        for (unsigned j = 0; j < s_probe_count; j++) {
            if (spu_probe_same_window(&s_probes[i], &s_probes[j])) mask |= 1u << j;
            if (j != i && s_probes[j].entry == s_probes[i].entry &&
                s_probes[j].lift_base == s_probes[i].lift_base) shared = 1;
        }
        s_probes[i].same_win = mask;
        s_probes[i].shared_entry = shared;
    }
}

/* ---- stage-probe miss memo ---------------------------------------------- */
/* Exact common subexpression across CALLS: a window that hashed to a miss
 * hashes to the same miss while none of its bytes changed. Each thread (every
 * SPU lane has its own local store) keeps, per probe and per implied base, an
 * owned copy of the window of its last miss; a byte-identical window skips
 * the hash. memcmp equality is byte equality, so verdict, outputs and
 * hit_once stay the original ones. Two ways per probe: two alternating branch
 * targets at different implied bases each keep their copy. */
#define SPU_PROBE_MEMO_WAYS 2
typedef struct {
    uint8_t* bytes;      /* owned copy, seg_size bytes; NULL until the first store */
    uint64_t fp;         /* the fp the window missed against */
    uint32_t base, seg_vaddr, seg_size;   /* implied module base and window extent */
} spu_probe_memo;
typedef struct {
    spu_probe_memo m[SPU_STAGE_PROBE_MAX][SPU_PROBE_MEMO_WAYS];
    uint8_t next[SPU_STAGE_PROBE_MAX];     /* way a store of a new base replaces */
} spu_probe_memo_set;

static void spu_probe_memo_free(void* value)
{
    spu_probe_memo_set* set = (spu_probe_memo_set*)value;
    if (!set) return;
    for (unsigned i = 0; i < SPU_STAGE_PROBE_MAX; i++)
        for (unsigned w = 0; w < SPU_PROBE_MEMO_WAYS; w++) free(set->m[i][w].bytes);
    free(set);
}

#ifdef _WIN32
static DWORD spu_probe_memo_key = FLS_OUT_OF_INDEXES;
static INIT_ONCE spu_probe_memo_once = INIT_ONCE_STATIC_INIT;
static VOID CALLBACK spu_probe_memo_destructor(PVOID p) { spu_probe_memo_free(p); }
static BOOL CALLBACK spu_probe_memo_make_key(PINIT_ONCE once, PVOID arg, PVOID* context)
{
    (void)once; (void)arg; (void)context;
    spu_probe_memo_key = FlsAlloc(spu_probe_memo_destructor);
    return TRUE;
}
#else
static pthread_key_t spu_probe_memo_key;
static pthread_once_t spu_probe_memo_once = PTHREAD_ONCE_INIT;
static void spu_probe_memo_make_key(void) { pthread_key_create(&spu_probe_memo_key, spu_probe_memo_free); }
#endif

/* The calling thread's set, or NULL while it has none (or when the thread key
 * failed: then every miss hashes, as before). */
static spu_probe_memo_set* spu_probe_memo_get(void)
{
#ifdef _WIN32
    if (!InitOnceExecuteOnce(&spu_probe_memo_once, spu_probe_memo_make_key, NULL, NULL)) return NULL;
    if (spu_probe_memo_key == FLS_OUT_OF_INDEXES) return NULL;
    return (spu_probe_memo_set*)FlsGetValue(spu_probe_memo_key);
#else
    if (pthread_once(&spu_probe_memo_once, spu_probe_memo_make_key)) return NULL;
    return (spu_probe_memo_set*)pthread_getspecific(spu_probe_memo_key);
#endif
}

static spu_probe_memo_set* spu_probe_memo_create(void)
{
    spu_probe_memo_set* set = spu_probe_memo_get();
    if (set) return set;
    set = (spu_probe_memo_set*)calloc(1, sizeof(*set));
    if (!set) return NULL;
#ifdef _WIN32
    if (spu_probe_memo_key == FLS_OUT_OF_INDEXES || !FlsSetValue(spu_probe_memo_key, set)) {
#else
    if (pthread_setspecific(spu_probe_memo_key, set) != 0) {
#endif
        free(set);
        return NULL;
    }
    return set;
}

/* The copy answers for this probe's window only while the probe, the
 * window address and its extent are what it was taken for. */
static int spu_probe_memo_key_eq(const spu_probe_memo* m, const spu_stage_probe* p, uint32_t base)
{
    return m->fp == p->fp && m->base == base &&
           m->seg_vaddr == p->seg_vaddr && m->seg_size == p->seg_size;
}

static int spu_probe_memo_same(const spu_probe_memo_set* set, unsigned i,
                               const spu_stage_probe* p, uint32_t base,
                               const uint8_t* window)
{
    if (!set) return 0;
    for (unsigned w = 0; w < SPU_PROBE_MEMO_WAYS; w++) {
        const spu_probe_memo* m = &set->m[i][w];
        if (m->bytes && spu_probe_memo_key_eq(m, p, base) &&
            memcmp(window, m->bytes, p->seg_size) == 0) return 1;
    }
    return 0;
}

/* Called after the window hashed to a miss: the round-robin way is replaced,
 * so a window that alternates between two contents or two implied bases keeps
 * both. Allocation failure leaves the way empty. */
static void spu_probe_memo_store(spu_probe_memo_set* set, unsigned i,
                                 const spu_stage_probe* p, uint32_t base,
                                 const uint8_t* window)
{
    spu_probe_memo* m = &set->m[i][set->next[i]];
    set->next[i] = (uint8_t)((set->next[i] + 1) % SPU_PROBE_MEMO_WAYS);
    if (m->bytes && m->seg_size != p->seg_size) { free(m->bytes); m->bytes = NULL; }
    if (!m->bytes) m->bytes = (uint8_t*)malloc(p->seg_size);
    if (!m->bytes) return;
    memcpy(m->bytes, window, p->seg_size);
    m->fp = p->fp; m->base = base;
    m->seg_vaddr = p->seg_vaddr; m->seg_size = p->seg_size;
}

void spu_workload_register_stage_probe(uint64_t fingerprint, int image_id,
                                       uint32_t lift_base, uint32_t entry,
                                       uint32_t seg_vaddr, uint32_t seg_size,
                                       const char* name)
{
    if (!fingerprint || !seg_size) return;
    /* Idempotent on (fp, lift_base): the SAME codec registers ONE probe per
     * staging base (module-relative lift_base 0 + one per link-base lift);
     * deduping on fp alone would collapse them into the last registrant. */
    for (unsigned i = 0; i < s_probe_count; i++) {
        if (s_probes[i].fp == fingerprint && s_probes[i].lift_base == lift_base) {
            s_probes[i].image_id  = image_id;
            s_probes[i].entry     = entry;
            s_probes[i].seg_vaddr = seg_vaddr;
            s_probes[i].seg_size  = seg_size;
            s_probes[i].name      = name;
            spu_probe_link_windows();
            return;
        }
    }
    if (s_probe_count >= SPU_STAGE_PROBE_MAX) {
        fprintf(stderr, "[spu_workload] stage-probe table full (%u); dropping '%s'\n",
                SPU_STAGE_PROBE_MAX, name ? name : "?");
        return;
    }
    s_probes[s_probe_count].fp        = fingerprint;
    s_probes[s_probe_count].image_id  = image_id;
    s_probes[s_probe_count].lift_base = lift_base;
    s_probes[s_probe_count].entry     = entry;
    s_probes[s_probe_count].seg_vaddr = seg_vaddr;
    s_probes[s_probe_count].seg_size  = seg_size;
    s_probes[s_probe_count].name      = name;
    s_probes[s_probe_count].hit_once  = 0;
    s_probe_count++;
    spu_probe_link_windows();
}

int spu_workload_stage_probe(const uint8_t* ls, uint32_t pc,
                             uint32_t* base_out, int* image_id_out,
                             uint32_t* lift_base_out, uint32_t* span_out)
{
    if (!ls) return 0;
    /* Bit i: probe i's window missed in this call without a hash. Every probe
     * in that window's mask misses too. */
    uint32_t missed = 0;
    spu_probe_memo_set* memo = spu_probe_memo_get();
    /* Two passes: a link-base lift (lift_base != 0) compiled AT the implied
     * staging base dispatches with rel = 0; prefer it over any earlier
     * content-matching probe (per-base codec lifts share one fingerprint, and
     * the module-relative fallback probe is registered first). Pass 2 keeps
     * the original first-match behavior for probes whose lift is not linked
     * at the staged base (module-relative: lift_base 0 -> interpreter). */
    for (int pass = 0; pass < 2; pass++) {
    for (unsigned i = 0; i < s_probe_count; i++) {
        const spu_stage_probe* p = &s_probes[i];
        if (pc < p->entry) continue;
        uint32_t base = pc - p->entry;             /* implied module base */
        if ((uint64_t)base + p->seg_vaddr + p->seg_size > SPU_LS_SIZE)
            continue;                              /* window off the end */
        if (pass == 0 && base != p->lift_base) continue;
        int hit = p->hit_once && !p->shared_entry && pass == 0 && base == p->lift_base;
        int miss = 0;
        if (!hit) {
            /* Common subexpression in this call: this probe in pass 0, or any
             * probe of the same window, hashed these same LS bytes against
             * the same fp and missed. Hashing again gives the same miss. */
            if (missed & p->same_win) miss = 1;
            /* Common subexpression across calls (see spu_probe_memo_*): the
             * window is byte-identical to the copy of an earlier miss. */
            else if (spu_probe_memo_same(memo, i, p, base, ls + base + p->seg_vaddr)) miss = 1;
        }
        if (hit || (!miss && spu_workload_fingerprint(ls + base + p->seg_vaddr,
                                                    p->seg_size) == p->fp)) {
            ((spu_stage_probe*)p)->hit_once = 1;
            if (base_out)      *base_out      = base;
            if (image_id_out)  *image_id_out  = p->image_id;
            if (lift_base_out) *lift_base_out = p->lift_base;
            if (span_out)      *span_out      = p->seg_vaddr + p->seg_size;
            return 1;
        }
        missed |= 1u << i;
        if (!miss && (memo || (memo = spu_probe_memo_create()) != NULL))
            spu_probe_memo_store(memo, i, p, base, ls + base + p->seg_vaddr);
    }
    }
    return 0;
}

/* ---- SPU ELF loader (32-bit big-endian) -------------------------------- */

static uint16_t rd_be16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
static uint32_t rd_be32(const uint8_t* p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8)  |  (uint32_t)p[3];
}

int spu_elf_load_to_ls(const uint8_t* image, size_t image_size, uint8_t* ls, uint32_t* entry_out)
{
    if (!image || !ls || image_size < 0x34) return 0;

    /* ELF ident: 0x7F 'E' 'L' 'F', ELFCLASS32 (1), ELFDATA2MSB (2). */
    if (!(image[0] == 0x7F && image[1] == 'E' && image[2] == 'L' && image[3] == 'F'))
        return 0;
    if (image[4] != 1 /*ELFCLASS32*/ || image[5] != 2 /*ELFDATA2MSB*/)
        return 0;

    uint32_t e_entry     = rd_be32(image + 0x18);
    uint32_t e_phoff     = rd_be32(image + 0x1C);
    uint16_t e_phentsize = rd_be16(image + 0x2A);
    uint16_t e_phnum     = rd_be16(image + 0x2C);
    if (e_phentsize < 0x20) e_phentsize = 0x20;

    for (uint16_t i = 0; i < e_phnum; i++) {
        size_t po = (size_t)e_phoff + (size_t)i * e_phentsize;
        if (po + 0x20 > image_size) break;
        const uint8_t* ph = image + po;

        uint32_t p_type   = rd_be32(ph + 0x00);
        if (p_type != 1 /*PT_LOAD*/) continue;
        uint32_t p_offset = rd_be32(ph + 0x04);
        uint32_t p_vaddr  = rd_be32(ph + 0x08);
        uint32_t p_filesz = rd_be32(ph + 0x10);
        uint32_t p_memsz  = rd_be32(ph + 0x14);

        /* bounds: segment must fit in local store and in the image */
        if ((uint64_t)p_vaddr + p_memsz > SPU_LS_SIZE)            return 0;
        if ((uint64_t)p_offset + p_filesz > image_size)          return 0;

        if (p_filesz) memcpy(ls + p_vaddr, image + p_offset, p_filesz);
        if (p_memsz > p_filesz)
            memset(ls + p_vaddr + p_filesz, 0, p_memsz - p_filesz);
    }
    if (entry_out) *entry_out = e_entry;
    return 1;
}

size_t spu_elf_image_size(const uint8_t* image, size_t max_avail)
{
    if (!image || max_avail < 0x34) return 0;
    if (!(image[0] == 0x7F && image[1] == 'E' && image[2] == 'L' && image[3] == 'F'))
        return 0;
    if (image[4] != 1 || image[5] != 2) return 0;     /* ELFCLASS32, ELFDATA2MSB */

    uint32_t e_phoff     = rd_be32(image + 0x1C);
    uint32_t e_shoff     = rd_be32(image + 0x20);
    uint16_t e_phentsize = rd_be16(image + 0x2A);
    uint16_t e_phnum     = rd_be16(image + 0x2C);
    uint16_t e_shentsize = rd_be16(image + 0x2E);
    uint16_t e_shnum     = rd_be16(image + 0x30);

    uint64_t end = (uint64_t)e_shoff + (uint64_t)e_shnum * e_shentsize;

    for (uint16_t k = 0; k < e_phnum; k++) {           /* program headers */
        size_t po = (size_t)e_phoff + (size_t)k * e_phentsize;
        if (po + 0x14 > max_avail) break;
        uint32_t p_offset = rd_be32(image + po + 0x04);
        uint32_t p_filesz = rd_be32(image + po + 0x10);
        uint64_t e = (uint64_t)p_offset + p_filesz;
        if (e > end) end = e;
    }
    for (uint16_t k = 0; k < e_shnum; k++) {           /* section headers */
        size_t so = (size_t)e_shoff + (size_t)k * e_shentsize;
        if (so + 0x18 > max_avail) break;
        uint32_t sh_type   = rd_be32(image + so + 0x04);
        uint32_t sh_offset = rd_be32(image + so + 0x10);
        uint32_t sh_size   = rd_be32(image + so + 0x14);
        if (sh_type != 8 /*SHT_NOBITS*/) {
            uint64_t e = (uint64_t)sh_offset + sh_size;
            if (e > end) end = e;
        }
    }
    if (end > max_avail) end = max_avail;
    return (size_t)end;
}

/* ---- dispatch ---------------------------------------------------------- */

int spu_workload_dispatch(const uint8_t* image, uint32_t image_size,
                          uint32_t args_ea)
{
    if (!image || image_size == 0) return 0;

    uint64_t fp = spu_workload_fingerprint(image, image_size);
    spu_lifted_entry_fn fn = NULL;
    int image_id = 0;
    for (unsigned i = 0; i < s_registry_count; i++)
        if (s_registry[i].fp == fp) { fn = s_registry[i].fn; image_id = s_registry[i].image_id; break; }
    if (!fn) {
        fprintf(stderr,
            "[spu_workload] dispatch MISS fp=0x%016llX size=%u "
            "(no lifted SPU binary registered for this image)\n",
            (unsigned long long)fp, image_size);
        return 0;
    }

    /* Load the SPU ELF into a fresh local store, then run the lifted entry with
     * the task arg in r3. 256 KB is heap-allocated (too large for the stack,
     * and spu_run_lifted_job already builds a full spu_context on its stack). */
    uint8_t* ls = (uint8_t*)calloc(1, SPU_LS_SIZE);
    if (!ls) return 0;

    uint32_t entry = 0;
    if (!spu_elf_load_to_ls(image, image_size, ls, &entry)) {
        fprintf(stderr, "[spu_workload] dispatch fp=0x%016llX: not a valid SPU ELF\n", (unsigned long long)fp);
        free(ls);
        return 0;
    }

    if (spu_lane_trace())
        fprintf(stderr,
            "[spu_workload] dispatch HIT fp=0x%016llX entry=0x%05X args=0x%08X image=%d -> running\n",
            (unsigned long long)fp, entry, args_ea, image_id);

    { unsigned long long d0 = loadtime_on() ? loadtime_us() : 0;
      spu_run_lifted_job_img(fn, ls, args_ea, image_id);
      if (loadtime_on()) { char d[128];
          snprintf(d, sizeof d, "fp=%016llX image=%d dur_us=%llu",
                   (unsigned long long)fp, image_id, loadtime_us() - d0);
          loadtime_event("spu_dispatch", d); } }

    free(ls);
    return 1;
}

/* Async dispatch: run the SPU job on its OWN host thread so the PPU caller is
 * not blocked. SPURS service/worker tasks are persistent — they loop waiting on
 * PPU-side signals (DMA, event flags, event queues), so running them inline (as
 * spu_workload_dispatch does) deadlocks: the PPU can never deliver the signal
 * the SPU is waiting for because it is stuck inside the dispatch. Real SPUs run
 * concurrently with the PPU; a detached host thread models that. The image bytes
 * and args live in the shared guest arena (vm_base), so they stay valid. */
typedef struct {
    const uint8_t*      image;
    uint32_t            image_size;
    uint32_t            args_ea;
    spu_lifted_entry_fn fn;
    int                 image_id;
    uint32_t            r3[4];        /* captured race-free at dispatch time */
    int                 have_r3;
    uint32_t            taskset_ea;   /* immutable task owner for this dispatch */
    uint32_t            taskid;
    spu_task_owner      owner;
    uint32_t            phantom_tid; /* lv2-table identity for the task-arg lane (0 = none) */
    spu_task_pool_item  pool_item;   /* PS3RECOMP_SPU_TASK_POOL hand-off */
} spu_async_job;

/* ---- Persistent per-taskset local store (LBP_PERSIST_LS) ------------------
 * Real SPURS time-multiplexes a taskset's tasks onto SPUs, saving/restoring a
 * shared taskset context in LS. Our default model runs each task ONCE on a
 * fresh calloc'd LS, so state one task establishes (e.g. FMOD's SPU DSP handler
 * table at LS 0x39Dxx, built by the init task) is invisible to the next task of
 * the same taskset, which reads the uninitialised image sentinel and
 * branch-to-0's. Give each taskset a PERSISTENT LS reused across its task
 * dispatches (image loaded once, state retained) and SERIALIZE its tasks (one
 * at a time) so they observe each other's setup without racing the shared
 * store -- a cooperative approximation of the kernel's context save/restore.
 * With LBP_WS_DRAIN (a task parked in WAIT_SIGNAL resumes + releases the
 * taskset, letting the next task run), the FMOD init + DSP tasks share one LS
 * and the handler table is populated when the DSP dispatch reads it. Opt-in;
 * default keeps per-dispatch fresh LS. */
typedef struct spu_ts_ls_slot {
    uint32_t taskset_ea;   /* 0 = free slot */
    uint32_t taskid;       /* slot key is (taskset, task): on real SPURS each
                            * task has a PRIVATE LS context (the kernel saves/
                            * restores per task); one shared slot per TASKSET
                            * serialized siblings behind one lock, and FMOD's
                            * persistent mixer (task 0, never returns) starved
                            * its producer (task 1) forever -- the mixer then
                            * DMA-polled a NULL control EA for the whole run. */
    uint64_t generation;
    struct spu_ts_ls_slot* next;
    uint8_t* ls;           /* persistent LS (NULL until first task loads it) */
    int      loaded;       /* image loaded into ls */
#ifdef _WIN32
    SRWLOCK  lock;         /* serializes re-dispatches of this ONE task */
#else
    pthread_mutex_t lock;
#endif
} spu_ts_ls_slot;

static spu_ts_ls_slot* s_ts_ls;
#ifdef _WIN32
static SRWLOCK s_ts_ls_dir = SRWLOCK_INIT;
#else
static pthread_mutex_t s_ts_ls_dir = PTHREAD_MUTEX_INITIALIZER;
#endif

static int spu_persist_ls_enabled(void)
{ static int _p = -1; if (_p < 0) _p = getenv("LBP_PERSIST_LS") ? 1 : 0; return _p; }

/* ---- Global SPU execution serialization (LBP_SPU_SERIAL) ------------------
 * Default runs each SPU task on its own detached host thread, so N tasks race:
 * timing jitter sends each boot down a different path to a different dead end
 * (one run hangs on the FMOD DSP null, the next on an unrelated PPU init spin),
 * which makes any single failure impossible to reproduce and debug. Serialize:
 * only ONE SPU task executes at a time (global lock), so the SPU stage becomes
 * a fixed, repeatable sequence. A task that parks in WAIT_SIGNAL RELEASES the
 * lock so another task can run (and possibly signal it) -- cooperative, mirrors
 * a single SPU's task scheduling; with LBP_WS_DRAIN a genuinely unsignalled
 * task drains and releases. Opt-in; default keeps concurrent per-thread SPU. */
static int spu_serial_enabled(void)
{ static int _s = -1; if (_s < 0) _s = getenv("LBP_SPU_SERIAL") ? 1 : 0; return _s; }
#ifdef _WIN32
static SRWLOCK s_spu_serial = SRWLOCK_INIT;
void spu_serial_acquire(void){ if (spu_serial_enabled()) AcquireSRWLockExclusive(&s_spu_serial); }
void spu_serial_release(void){ if (spu_serial_enabled()) ReleaseSRWLockExclusive(&s_spu_serial); }
#else
static pthread_mutex_t s_spu_serial = PTHREAD_MUTEX_INITIALIZER;
void spu_serial_acquire(void){ if (spu_serial_enabled()) pthread_mutex_lock(&s_spu_serial); }
void spu_serial_release(void){ if (spu_serial_enabled()) pthread_mutex_unlock(&s_spu_serial); }
#endif

/* Find-or-create the slot for a (taskset, task) pair (directory lock held
 * briefly). Per-task keying is load-bearing: see spu_ts_ls_slot.taskid. */
static spu_ts_ls_slot* ts_ls_get(uint32_t taskset_ea, uint32_t taskid)
{
#ifdef _WIN32
    AcquireSRWLockExclusive(&s_ts_ls_dir);
#else
    pthread_mutex_lock(&s_ts_ls_dir);
#endif
    spu_ts_ls_slot* slot;
    for (slot = s_ts_ls; slot; slot = slot->next)
        if (slot->taskset_ea == taskset_ea && slot->taskid == taskid) break;
    if (!slot) {
        slot = calloc(1, sizeof(*slot));
        if (slot) {
            slot->taskset_ea = taskset_ea; slot->taskid = taskid;
#ifdef _WIN32
            InitializeSRWLock(&slot->lock);
#else
            pthread_mutex_init(&slot->lock, NULL);
#endif
            slot->next = s_ts_ls; s_ts_ls = slot;
        } else fprintf(stderr, "[taskset] cannot allocate persistent LS slot\n");
    }
#ifdef _WIN32
    ReleaseSRWLockExclusive(&s_ts_ls_dir);
#else
    pthread_mutex_unlock(&s_ts_ls_dir);
#endif
    return slot;
}

/* Minimal taskset scheduling for tasks the PPU never created.
 *
 * SPU code can create tasks itself, or mark existing ones ready, and rely on
 * the taskset policy module to schedule them. Tasks created from the PPU are
 * dispatched by our cellSpursCreateTask, but nothing looked at the taskset
 * afterwards, so SPU-scheduled work never ran. Guitar Hero III's Havok task
 * hands the rest of each physics step to other tasks and EXITs, and the step
 * then waits forever.
 *
 * Runs when a task of the taskset returns (our runner returns on the EXIT
 * syscall; waiting tasks park instead). The returning task's ready, pending
 * and enabled bits are cleared, as the real policy does on exit, and every
 * other enabled task that is pending or ready and not already running here is
 * started from its ELF.
 *
 * Taskset layout: bitsets of 16 bytes at +0x10 ready, +0x20 pending,
 * +0x30 enabled (task 0 = MSB of byte 0); task_info[t] at +0x80 + 0x30*t with
 * the ELF EA at +0x14 and the context save EA at +0x1C. */
static uint8_t* ts_running(uint32_t ea) { return spu_task_running_locked(ea); }
static void ts_lock(void) { spu_task_lifecycle_lock(); }
static void ts_unlock(void) { spu_task_lifecycle_unlock(); }
static void cancel_job(const spu_async_job* j)
{
    if (!j->taskset_ea) return;
    extern uint8_t* vm_base;
    ts_lock(); spu_task_cancel_locked(&j->owner, vm_base + j->taskset_ea); ts_unlock();
}

#include "spu_task_lifecycle_trace.h"

static void spu_taskset_task_exited(const spu_task_owner* owner,
                                    int image, const uint8_t* ls, int explicit_exit)
{
    extern uint8_t* vm_base;
    uint32_t taskset_ea = owner->taskset_ea, done_task = owner->taskid;
    ts_lock();
    uint8_t* ts = vm_base + taskset_ea;
    uint8_t* run = ts_running(taskset_ea);
    spu_task_lifecycle_trace("return-before", image, explicit_exit ? 0 : UINT32_MAX,
                             taskset_ea, done_task, ls, ts);
    int accepted = spu_task_finish_locked(owner, ts, explicit_exit);
    const char* trace_budget = getenv("SPU_TASK_LIFECYCLE_TRACE");
    if (trace_budget && atoi(trace_budget) > 0) {
        static unsigned count;
        const char* filter = getenv("SPU_TASK_LIFECYCLE_IMAGE");
        if ((!filter || atoi(filter) == image) && count++ < (unsigned)atoi(trace_budget))
            fprintf(stderr, "[task-owner] taskset=%08X task=%u generation=%llu dispatch=%llu exit=%d accepted=%d\n",
                taskset_ea, done_task, (unsigned long long)owner->generation,
                (unsigned long long)owner->dispatch, explicit_exit, accepted);
    }
    spu_task_lifecycle_trace("return-after", image, explicit_exit ? 0 : UINT32_MAX,
                             taskset_ea, done_task, ls, ts);
    if (!accepted) {
        fprintf(stderr, "[taskset] rejected stale cleanup taskset=%08X task=%u\n", taskset_ea, done_task);
        ts_unlock(); return;
    }
    for (uint32_t t = 0; t < 128 && run; t++) {
        uint8_t m = (uint8_t)(0x80u >> (t & 7));
        if (!(ts[0x30 + t / 8] & m) || (run[t / 8] & m)) continue;
        if (!((ts[0x10 + t / 8] | ts[0x20 + t / 8]) & m)) continue;
        const uint8_t* ti = ts + 0x80 + 0x30 * t;
        uint32_t elf = ((uint32_t)ti[0x14] << 24) | ((uint32_t)ti[0x15] << 16) |
                       ((uint32_t)ti[0x16] << 8) | ti[0x17];
        uint32_t ctx = ((uint32_t)ti[0x1C] << 24) | ((uint32_t)ti[0x1D] << 16) |
                       ((uint32_t)ti[0x1E] << 8) | ti[0x1F];
        /* TI_ARGS (+0x00): the game's own 128-bit CellSpursTaskArgument. When
         * CreateTask passed no context save area (ctx==0 -- MotorStorm's race
         * load does this: 'CreateTask(... arg=4BED0180 ... ctx=0x00000000)'),
         * the kernel-side ABI still hands the task its argument; precedent
         * [rwh] img=1 showed r3 == argument word0. Dispatching with args_ea=0
         * there ran a no-op job 28k times. Derive r3 from the argument. */
        uint32_t argw[4];
        int use_arg = spu_taskset_arg_fallback(ti, argw);
        const uint32_t* task_arg = use_arg ? argw : NULL;
        if (!elf) continue;
        size_t sz = spu_elf_image_size(vm_base + elf, 2u * 1024 * 1024);
        if (!sz) continue;
        ts[0x10 + t / 8] &= (uint8_t)~m;                 /* dispatch consumes ready */
        ts[0x20 + t / 8] &= (uint8_t)~m;                 /* pending -> started */
        spu_task_owner next_owner;
        if (!spu_task_claim_locked(taskset_ea, ts, t, &next_owner)) continue;
        fprintf(stderr, "[taskset] start task %u of taskset 0x%08X elf=0x%08X "
                        "(after task %u exited)\n", t, taskset_ea, elf, done_task);
        if (use_arg) { static int _fa = 0;
            if (_fa++ < 16) fprintf(stderr, "[taskset] task %u: no context, r3 "
                            "from CellSpursTaskArgument w0=0x%08X\n", t, argw[0]); }
        if (!spu_workload_dispatch_owned(vm_base + elf, (uint32_t)sz, ctx, task_arg, &next_owner)) {
            /* Dispatch refused (spawn failure / fingerprint MISS): undo the
             * running mark and re-latch ready, else the bit wedges every
             * later signal through signal_arm's "live" return. */
            spu_task_cancel_locked(&next_owner, ts);
            fprintf(stderr, "[taskset] dispatch FAILED task=%u taskset=0x%08X "
                    "-- unmarked running, re-armed ready\n", t, taskset_ea);
        }
    }
    ts_unlock();
}

/* RPCS3 _cellSpursSendSignal pending_ready path: a signal for a task that is
 * NOT running latches the signalled bit AND arms the task ready again so the
 * PM re-dispatches it from entry (cellSpurs.cpp ~@4202). Our runtime only
 * re-dispatched on task-exit events, so a signal arriving after the entry
 * returned (no live thread, no exit event coming) was latched but never acted
 * on -- the waiter parked forever. This is the PPU-side arm: set ready for an
 * enabled, not-running task, then run the same dispatch scan the exit path
 * uses (the scan re-checks enabled+not-running under ts_lock, so a task that
 * is live or since-dispatched is skipped -- no duplicate dispatch). */
/* Round-6 branch-truth logging: ONE line per distinct (taskset, task) every
 * 64 signals, naming WHICH early-return branch signal_arm took plus the
 * live bit state. The wedge signature (signals keep coming, nothing
 * dispatches, zombie/dfailed/pm-slow all silent) is exactly one of these
 * branches; naming it ends the guessing. */
struct arm_diag_ent { uint32_t ea, id; unsigned n; };
static struct arm_diag_ent s_ad[8];
/* Parked-waiter liveness: wait_signal bumps `beat` every time it wakes and
 * consumes a signal. A parked-skip whose beat never advances across 256+
 * signals (>1 s at the fastest cadence; WakeAll makes a live waiter consume
 * in milliseconds) means the registry entry leaked when its runner died and
 * every later signal silently skipped the dispatch. */
struct pd_ent { uint32_t ea, id; unsigned n, beat, beats0, heals; };
static struct pd_ent s_pd[4];
static void spu_taskset_park_beat(uint32_t ea, uint32_t id)
{
    for (int i = 0; i < 4; i++)
        if (s_pd[i].ea == ea && s_pd[i].id == id) { s_pd[i].beat++; return; }
}
static void arm_diag(uint32_t ea, uint32_t id, const char* br, int locked)
{
    struct arm_diag_ent* e = NULL;
    for (int i = 0; i < 8; i++) {
        if (s_ad[i].ea == ea && s_ad[i].id == id) { e = &s_ad[i]; break; }
        if (!e && !s_ad[i].ea && !s_ad[i].n) e = &s_ad[i];
    }
    if (!e) return;
    if (!e->n || e->ea != ea) { e->ea = ea; e->id = id; e->n = 0; }
    e->n++;
    if ((e->n % 64) != 1) return;
    extern uint8_t* vm_base;
    extern int spu_taskset_parked_query(uint32_t, uint32_t);
    extern uint32_t spu_taskset_parked_waitobj(uint32_t, uint32_t);
    uint8_t* ts = vm_base ? vm_base + ea : NULL;
    uint8_t m = (uint8_t)(0x80u >> (id & 7));
    if (!locked) ts_lock();
    uint8_t* run = ts_running(ea);
    int live = run && (run[id/8] & m);
    int have_table = run != NULL;
    if (!locked) ts_unlock();
    fprintf(stderr, "[taskset] arm task=%u ts=0x%08X #%u branch=%s en=%c "
            "rdy=%c pen=%c run=%c tbl=%s park=%d wo=0x%X\n",
            id, ea, e->n, br,
            (ts && (ts[0x30 + id / 8] & m)) ? '1' : '0',
            (ts && (ts[0x10 + id / 8] & m)) ? '1' : '0',
            (ts && (ts[0x20 + id / 8] & m)) ? '1' : '0',
            live ? '1' : '0',
            have_table ? "ok" : "FULL/NULL",
            spu_taskset_parked_query(ea, id),
            spu_taskset_parked_waitobj(ea, id));
    fflush(stderr);
}
void spu_taskset_signal_arm(uint32_t taskset_ea, uint32_t taskId)
{
    extern uint8_t* vm_base;
    if (!taskset_ea || taskId >= 128) return;
    uint8_t* ts = vm_base + taskset_ea;
    ts_lock();
    uint8_t* run = ts_running(taskset_ea);
    uint8_t m = (uint8_t)(0x80u >> (taskId & 7));
    int initially_live = run && (run[taskId/8] & m);
    int initially_enabled = ts[0x30 + taskId/8] & m;
    ts_unlock();
    if (!initially_enabled) {           /* not enabled: nothing to arm */
        static int _ne = 0;
        if (_ne++ < 8) fprintf(stderr, "[taskset] signal task=%u taskset=0x%08X "
                "NOT ENABLED -- dropped\n", taskId, taskset_ea);
        arm_diag(taskset_ea, taskId, "not-enabled", 0);
        return;
    }
    if (initially_live) {
        /* Run bit set: normally the task is live and its own WAIT_SIGNAL
         * consumes the signal. But a dispatch that failed to spawn (or a
         * runner that died) leaves the bit set with NO consumer -- every
         * later signal returned here silently and NOTHING ever dispatched
         * again (the attract wedge: signal #5625, then zero dispatches).
         * Zombie watchdog: after many consecutive signals with the bit set
         * and the task not parked in WAIT_SIGNAL, heal (bounded, per task)
         * by clearing the bit so the scan below re-arms and dispatches. */
        extern int spu_taskset_parked_query(uint32_t, uint32_t);
        if (!spu_taskset_parked_query(taskset_ea, taskId)) {
            struct zw_ent { uint32_t ea, id; unsigned n, heals; };
            static struct zw_ent s_zw[4];
            struct zw_ent* zw = NULL;
            for (int i = 0; i < 4; i++) {
                if (s_zw[i].ea == taskset_ea && s_zw[i].id == taskId) { zw = &s_zw[i]; break; }
                if (!zw && !s_zw[i].ea) zw = &s_zw[i];
            }
            if (zw) {
                if (zw->ea != taskset_ea || zw->id != taskId)
                    { zw->ea = taskset_ea; zw->id = taskId; zw->n = 0; zw->heals = 0; }
                zw->n++;
                if (zw->n == 1 && zw->heals < 3)
                    { fprintf(stderr, "[taskset] signal task=%u taskset=0x%08X run-bit "
                              "set, NOT parked (zombie suspect)\n", taskId, taskset_ea);
                      fflush(stderr); }
                /* ~2.7s of signals at the menu's ~94/s rate: a task computing
                 * that long without parking is rare; a dead runner never
                 * parks. Bounded at 3 heals per task so a live compute task
                 * cannot be re-dispatched unboundedly. */
                if (zw->n >= 256 && zw->heals < 3) {
                    zw->heals++; zw->n = 0;
                    fprintf(stderr, "[taskset] ZOMBIE run-bit task=%u taskset=0x%08X "
                            "-- clearing, arming ready (heal %u)\n",
                            taskId, taskset_ea, zw->heals); fflush(stderr);
                    ts_lock();
                    if (run[taskId / 8] & m) run[taskId / 8] &= (uint8_t)~m;
                    ts[0x10 + taskId / 8] |= m;
                    ts_unlock();
                } else return;
            } else return;
        } else {
            /* Parked: its WAIT_SIGNAL consumes the signal (WakeAll makes that
             * immediate). Consume bumps the beat via spu_taskset_park_beat; a
             * beat that never advances across 256 signals means the parked
             * entry has no live consumer -- the runner died between
             * parked_add and parked_del and every later signal was skipped
             * here in silence. Heal: drop the stale entry, clear the run bit,
             * arm ready, and fall through to the dispatch scan (re-dispatch
             * from entry is safe for a parked task -- park state is
             * re-enterable by design). Bounded at 3 heals per task. */
            struct pd_ent* pd = NULL;
            for (int i = 0; i < 4; i++) {
                if (s_pd[i].ea == taskset_ea && s_pd[i].id == taskId) { pd = &s_pd[i]; break; }
                if (!pd && !s_pd[i].ea) pd = &s_pd[i];
            }
            if (!pd) return;
            if (pd->ea != taskset_ea || pd->id != taskId)
                { pd->ea = taskset_ea; pd->id = taskId; pd->n = 0; pd->beat = 0; pd->beats0 = 0; pd->heals = 0; }
            if (pd->beat != pd->beats0) { pd->beats0 = pd->beat; pd->n = 0; }
            pd->n++;
            arm_diag(taskset_ea, taskId, "parked-skip", 0);
            if (!(pd->n >= 256 && pd->heals < 3)) return;
            pd->heals++; pd->n = 0;
            extern void spu_taskset_parked_del(uint32_t, uint32_t);
            spu_taskset_parked_del(taskset_ea, taskId);
            fprintf(stderr, "[taskset] PARKED-DEAD task=%u taskset=0x%08X "
                    "-- 256+ signals, waiter never consumed; stale park "
                    "dropped, clearing run-bit, arming ready (heal %u)\n",
                    taskId, taskset_ea, pd->heals);
            fflush(stderr);
            ts_lock();
            if (run[taskId / 8] & m) run[taskId / 8] &= (uint8_t)~m;
            ts[0x10 + taskId / 8] |= m;
            ts_unlock();
            /* fall through: the scan below re-dispatches from entry */
        }
    }
    ts_lock();
    if (run && (run[taskId / 8] & m)) { ts_unlock(); return; }
    ts[0x10 + taskId / 8] |= m;                 /* pending_ready -> ready */
    { static int _n = 0; if (_n++ < 24)
        fprintf(stderr, "[taskset] signal armed ready task=%u taskset=0x%08X\n",
                taskId, taskset_ea); fflush(stderr); }
    arm_diag(taskset_ea, taskId, "armed-ready", 1);
    if (!run) arm_diag(taskset_ea, taskId, "run-NULL (run table full of busy)", 1);
    for (uint32_t t = 0; t < 128 && run; t++) {
        uint8_t m2 = (uint8_t)(0x80u >> (t & 7));
        if (!(ts[0x30 + t / 8] & m2) || (run[t / 8] & m2)) continue;
        if (!((ts[0x10 + t / 8] | ts[0x20 + t / 8]) & m2)) continue;
        const uint8_t* ti = ts + 0x80 + 0x30 * t;
        uint32_t elf = ((uint32_t)ti[0x14] << 24) | ((uint32_t)ti[0x15] << 16) |
                       ((uint32_t)ti[0x16] << 8) | ti[0x17];
        uint32_t ctx = ((uint32_t)ti[0x1C] << 24) | ((uint32_t)ti[0x1D] << 16) |
                       ((uint32_t)ti[0x1E] << 8) | ti[0x1F];
        uint32_t argw[4];
        int use_arg = spu_taskset_arg_fallback(ti, argw);
        const uint32_t* task_arg = use_arg ? argw : NULL;
        if (!elf) { if (t == taskId) arm_diag(taskset_ea, taskId, "scan-skip elf=0 (TI.elf zeroed)", 1); continue; }
        size_t sz = spu_elf_image_size(vm_base + elf, 2u * 1024 * 1024);
        if (!sz) { if (t == taskId) arm_diag(taskset_ea, taskId, "scan-skip sz=0 (bad ELF image)", 1); continue; }
        ts[0x10 + t / 8] &= (uint8_t)~m2;
        ts[0x20 + t / 8] &= (uint8_t)~m2;
        spu_task_owner next_owner;
        if (!spu_task_claim_locked(taskset_ea, ts, t, &next_owner)) continue;
        fprintf(stderr, "[taskset] start task %u of taskset 0x%08X elf=0x%08X "
                        "(signal armed)\n", t, taskset_ea, elf);
        if (use_arg) { static int _fb = 0;
            if (_fb++ < 16) fprintf(stderr, "[taskset] task %u: no context, r3 "
                            "from CellSpursTaskArgument w0=0x%08X\n", t, argw[0]); }
        if (!spu_workload_dispatch_owned(vm_base + elf, (uint32_t)sz, ctx, task_arg, &next_owner)) {
            /* Dispatch refused (spawn failure / fingerprint MISS): undo the
             * running mark and re-latch ready, else the bit wedges every
             * later signal through the "live" return above. */
            spu_task_cancel_locked(&next_owner, ts);
            fprintf(stderr, "[taskset] dispatch FAILED task=%u taskset=0x%08X "
                    "-- unmarked running, re-armed ready\n", t, taskset_ea);
        }
    }
    ts_unlock();
}

/* Round 22: per-image async-lane tallies (dispatch site below, RETURNED
 * site in spu_async_run) -- shared file scope, declared before both. */
static unsigned s_async_disp[64], s_async_ret[64];

static void spu_async_run(spu_async_job* j)
{
    unsigned long long ar0 = loadtime_on() ? loadtime_us() : 0;

    if (j->taskset_ea) {
        extern uint8_t* vm_base;
        ts_lock(); int current = spu_task_start_locked(&j->owner, vm_base + j->taskset_ea); ts_unlock();
        if (!current) { fprintf(stderr, "[taskset] rejected stale dispatch taskset=%08X task=%u\n", j->taskset_ea, j->taskid); free(j); return; }
    }
    /* Persistent per-taskset LS: acquire (+serialize) the taskset's LS, or fall
     * back to a fresh per-dispatch LS when disabled / no taskset. */
    spu_ts_ls_slot* ts_slot = NULL;
    int did_load = 0;           /* whether THIS dispatch (re)loaded the image */
    /* HW SPURS saves a task's LS into its contextSaveStorage at exit and
     * RESTORES it on the next dispatch (that is what contextSaveStorage means;
     * TI_CONTEXT carries the pointer). A fresh-ELF re-dispatch loses all task
     * work state -- the mstream hub: dispatch #1 filled its work-state quad
     * (LS 0x338A0) through the init chain, dispatch #2 ran from a blank image,
     * the work-check gate (F5A8) never passed, and the task polled WAIT_SIGNAL
     * deaf forever. So the taskset lane keeps LS across dispatches by default
     * (equivalent to the kernel save/restore); LBP_NO_TASKSET_LS opts out. */
    { static int s_pl = -1;
      if (s_pl < 0) s_pl = getenv("LBP_NO_TASKSET_LS") ? 0 : 1;
      if (s_pl && j->taskset_ea) {
        ts_slot = ts_ls_get(j->taskset_ea, j->taskid);
        if (!ts_slot) { cancel_job(j); free(j); return; }
      }
    }
    uint8_t* ls;
    if (ts_slot) {
#ifdef _WIN32
        AcquireSRWLockExclusive(&ts_slot->lock);   /* serialize this taskset */
#else
        pthread_mutex_lock(&ts_slot->lock);
#endif
        if (!ts_slot->ls) ts_slot->ls = (uint8_t*)calloc(1, SPU_LS_SIZE);
        ls = ts_slot->ls;
        if (ls) spu_task_reset_ls(&ts_slot->generation, j->owner.generation, ls, SPU_LS_SIZE, &ts_slot->loaded);
        { static int _n = 0; if (_n++ < 24)
            fprintf(stderr, "[persist-ls] taskset=0x%08X task=%u image=%d %s\n",
                    j->taskset_ea, j->taskid, j->image_id,
                    ts_slot->loaded ? "REUSE (state retained)" : "first load"); fflush(stderr); }
    } else {
        ls = (uint8_t*)calloc(1, SPU_LS_SIZE);
    }
    if (ls) {
        uint32_t entry = 0;
        /* Load the image only on a taskset's FIRST task (or every dispatch when
         * not persisting) -- reusing preserves the prior task's LS state. */
        int loaded = (ts_slot && ts_slot->loaded)
                   ? 1
                   : (did_load = 1, spu_elf_load_to_ls(j->image, j->image_size, ls, &entry));
        if (ts_slot && did_load && loaded) ts_slot->loaded = 1;
        if (!loaded) {
            fprintf(stderr, "[spu_workload] async image=%d ELF LOAD FAILED\n",
                    j->image_id); fflush(stderr);
            /* Entry never ran -> no exit event will ever clear the run bit:
             * clear it (and re-latch ready) or the taskset wedges silently. */
            if (j->taskset_ea) {
                extern uint8_t* vm_base;
                cancel_job(j);
                fprintf(stderr, "[taskset] task=%u taskset=0x%08X load failed "
                        "-- unmarked running, re-armed ready\n",
                        j->taskid, j->taskset_ea);
            }
        }
        if (loaded) {
            /* YDKJ_CRI_POLICY (cri build experiment): the cri SPU task
             * (image 22) calls the SPURS task-API via a jump table at LS 0x2700
             * and reads its task descriptor at LS 0x2FB0 — both POLICY-provided,
             * not in the task ELF (so it branch-to-0's at func_00026DE0). Preload
             * the policy module (libsre @0x30021480 -> LS 0xA00) and write the
             * task descriptor {0xFFFFFFFF, 0x400, 0x2700, 0x3000} at 0x2FB0, then
             * run the cri task, to see how much further it gets. Diagnostic only. */
            if (j->image_id == 22 && getenv("YDKJ_CRI_TASKSET")) {
                /* cri build: load the TASKSET POLICY module (libsre 0x23680 ->
                 * LS 0xA00) alongside the cri task (already at 0x3000), then RUN
                 * THE POLICY ENTRY (tsp_spu_func_00000A00) under image 23. The
                 * policy builds the 0x2700 task-API table + dispatches the cri
                 * task. Needs the SpursKernelContext at LS[0x1C0] (instance ptr)
                 * + r80=0x100 context base, mirroring the kernel->policy handoff. */
                extern uint8_t* vm_base;
                extern void tsp_spu_func_00000A00(spu_context*);
                if (vm_base) memcpy(ls + 0xA00, vm_base + 0x30023680, 0x2200);
                /* Build the REAL SpursTasksetContext at LS 0x2700 (taskset ptr @0x27B8,
                 * TaskInfo @0x2780, syscallAddr @0x27C4) from the actual game taskset,
                 * so the policy's DMAs read valid data instead of garbage. The instance
                 * ptr (LS[0x1C0]) was a hardcoded 0x40009D00 that mismatched the game's
                 * real 0x40009F00 -> policy DMA'd garbage -> null branches. */
                extern uint64_t spurs_pm_build_context(uint8_t*, uint32_t, uint32_t, uint32_t, uint32_t);
                extern uint32_t g_ydkj_real_spurs_ea;
                if (j->taskset_ea)
                    spurs_pm_build_context(ls, j->taskset_ea, j->taskid, 0, 0);
                uint32_t inst = g_ydkj_real_spurs_ea ? g_ydkj_real_spurs_ea : 0x40009D00u;
                uint8_t* p = ls + 0x1C0;
                p[0]=0; p[1]=0; p[2]=0; p[3]=0;                 /* hi32 of u64 */
                p[4]=(uint8_t)(inst>>24); p[5]=(uint8_t)(inst>>16);
                p[6]=(uint8_t)(inst>>8);  p[7]=(uint8_t)inst;   /* lo32 */
                fprintf(stderr, "[cri] YDKJ_CRI_TASKSET: loaded taskset policy@0xA00, LS[0x1C0]=inst, running policy entry (img23)\n");
                fflush(stderr);
                /* Run the taskset policy entry instead of the cri task entry.
                 * (Declared by spu_lifted_job.h -- a local extern re-declaration
                 * here conflicts with the header's static inline under clang.) */
                int32_t prc = spu_run_lifted_job_abi(tsp_spu_func_00000A00, ls,
                                                     j->args_ea, 23, 1, j->have_r3 ? j->r3 : 0, 0);
                fprintf(stderr, "[cri] taskset policy RETURNED rc=%d\n", prc);
                fflush(stderr);
                free(ls); free(j); return;
            }
            /* YDKJ HLE cri-task path (image 22, cri_mpvps3spurs.elf): the real
             * SPURS kernel/policy would build the task's SpursTasksetContext (LS
             * 0x2700) before dispatch. In the HLE-cellSpurs path we dispatch the
             * task ELF directly, so LS 0x2700 is empty and the task branch-to-0's:
             * cri func_00026DE0 reads syscallAddr@0x27C4 (=0) and branches there.
             * Plant a minimal context so the task-API call lands on the HLE syscall
             * trampoline (LS 0xA70, intercepted in spu_channels.c) + the task
             * descriptor @0x2FB0. Adopted from JonathanDC64/ps3recomp (aaea4158).
             * Gate: default on for image 22 unless YDKJ_NO_CRI_CTX. */
            if (j->image_id == 22 && !getenv("YDKJ_NO_CRI_CTX")) {
                extern uint64_t spurs_pm_build_context(uint8_t*, uint32_t, uint32_t, uint32_t, uint32_t);
                #define LSBE32(o,v) do{uint32_t _v=(v);ls[(o)+0]=(uint8_t)(_v>>24);ls[(o)+1]=(uint8_t)(_v>>16);ls[(o)+2]=(uint8_t)(_v>>8);ls[(o)+3]=(uint8_t)_v;}while(0)
                if (j->taskset_ea && !getenv("YDKJ_MINIMAL_CTX")) {
                    /* REAL taskset context: build the SpursTasksetContext at LS 0x2700
                     * from the actual BE CellSpursTaskset (spurs ptr, args, TaskInfo)
                     * so the cri leaf reads valid data instead of my planted guesses. */
                    uint64_t elf = spurs_pm_build_context(ls, j->taskset_ea, j->taskid, 0, 0);
                    /* --- Golden-reference context fields for the CRI task, recovered from a
                     * WORKING RPCS3 SPU-LS snapshot via caner's rpcs3-guest-memory-dumper fork
                     * (github.com/canersaka/rpcs3-guest-memory-dumper): YDKJ BLUS30569, SPU0
                     * "CellSpursKernel0" mid-cri-decode. These are what the cri task's context
                     * validator (func_00026E80/F18/FC4) reads; our values differed and tripped
                     * its 0x80410911 error path. CRI-SCOPED (image 22 only) -- overriding these
                     * in the shared build_context breaks the audio SPURS task. */
                    LSBE32(0x2840, 0x53505552u); LSBE32(0x2844, 0x53544153u); /* moduleId "SPURSTASK MODULE" */
                    LSBE32(0x2848, 0x4B204D4Fu); LSBE32(0x284C, 0x44554C45u);
                    /* TI_LS_PATTERN = full-coverage (all-ones). The prior "golden fix"
                     * set this to 0 from the decode-time RPCS3 LS dump, but that region
                     * is post-validation (also zero) so it wasn't authoritative. Runtime
                     * probe YDKJ_CRI_GATE1TRACE proved 0 makes the validator func_00026E80
                     * return 0x8041090F (busy-spin poll); all-ones makes it return 0 -- the
                     * task then passes and reaches the taskset-state getllar (func_00027028).
                     * Verified by direct r3 read (YDKJ_G1_LSPAT=0xFFFFFFFF -> r3=0). */
                    LSBE32(0x27A0, 0xFFFFFFFFu); LSBE32(0x27A4, 0xFFFFFFFFu);
                    LSBE32(0x27A8, 0xFFFFFFFFu); LSBE32(0x27AC, 0xFFFFFFFFu);
                    LSBE32(0x27D0, 0x1F);                       /* dmaTagId = 0x1F (build_context wrote 0) */
                    /* still plant the cri-specific task descriptor @0x2FB0 that build_context
                     * doesn't cover (cri func_00026DE0 reads it). */
                    LSBE32(0x2FB0, 0xFFFFFFFFu); LSBE32(0x2FB4, 0x400);
                    LSBE32(0x2FB8, 0x2700);      LSBE32(0x2FBC, 0x3000);
                    /* GATE1 SWEEP (YDKJ_G1_*): the validator func_00026E80 reads the
                     * TI_CONTEXT(0x2798)/TI_LS_PATTERN(0x27A0) region; YDKJ_CRI_GATE1TRACE
                     * proved r16=rotqby(LS[0x2798],8)=0 forces its 0x8041090F return. The
                     * decode-time RPCS3 dump has this region zero (post-validation), so it
                     * can't be diffed -- sweep candidate values here and read the probe's
                     * r3. Overrides the plants above so one build tests many values. */
                    { const char* _e;
                      if ((_e=getenv("YDKJ_G1_LSPAT"))) { uint32_t v=(uint32_t)strtoul(_e,0,0);
                          LSBE32(0x27A0,v); LSBE32(0x27A4,v); LSBE32(0x27A8,v); LSBE32(0x27AC,v); }
                      if ((_e=getenv("YDKJ_G1_CTX")))   { uint32_t v=(uint32_t)strtoul(_e,0,0);
                          LSBE32(0x2798,v); LSBE32(0x279C,v); } }
                    fprintf(stderr, "[cri] REAL SpursTasksetContext built from taskset 0x%08X task %u (elf=0x%llX)\n",
                            j->taskset_ea, j->taskid, (unsigned long long)elf);
                } else {
                    LSBE32(0x27C0, 0x100);     /* kernelMgmtAddr -> SPURS kernel ctx @LS 0x100 */
                    LSBE32(0x27C4, 0xA70);     /* syscallAddr -> HLE PM syscall trampoline (0xA70) */
                    LSBE32(0x2FB0, 0xFFFFFFFFu); LSBE32(0x2FB4, 0x400);
                    LSBE32(0x2FB8, 0x2700);      LSBE32(0x2FBC, 0x3000);
                    fprintf(stderr, "[cri] HLE cri-task ctx (minimal plant): syscallAddr@0x27C4=0xA70\n");
                }
                #undef LSBE32
                fflush(stderr);
            }
            /* Dump the 64-byte decode context the cri task will DMA from eaContext
             * (r3.word1 = args_ea). This is the job the game's cri_mpv PPU layer is
             * supposed to populate (video-data EA, output buffer). If it's zero/garbage
             * the PPU layer never wrote a real job -> the task decodes nothing. */
            if (j->image_id == 22 && j->args_ea) {
                extern uint8_t* vm_base;
                const uint8_t* c = vm_base + (j->args_ea & 0x0FFFFFFFu);
                fprintf(stderr, "[cri] eaContext=0x%08X 64B decode-context:", j->args_ea);
                for (int i = 0; i < 64; i++) { if ((i&15)==0) fprintf(stderr,"\n     +%02X:", i); fprintf(stderr, " %02X", c[i]); }
                fprintf(stderr, "\n"); fflush(stderr);
            }
            /* Async dispatch is the SPURS-task path: the entry expects the SPURS
             * task kernel ABI in r3 ({0x40 marker, eaContext, queue EA, ...}),
             * captured at dispatch time (j->r3) so it doesn't race the PPU
             * overwriting the stack-allocated context. */
            /* Generic SPURS taskset task (LBP's audio SPEEX/MultiStream tasks,
             * image 6/7 — anything but the cri image 22 handled above): the real
             * kernel runs the task UNDER the taskset policy, which plants a
             * SpursTasksetContext at LS 0x2700 (taskset header, TaskInfo, and
             * syscallAddr=0xA70) and enters it with r3 = task args, r4 = {spurs,
             * taskset args}. We dispatch the task ELF directly, so without this it
             * runs with r3=r4=0 and no context and SPINS FOREVER (observed: image
             * 6/7 ENTER + RUN, never RETURN, 0 DMA, PPU blocks on EventFlag 0x0100).
             * Build the context here from the real taskset CreateTask recorded;
             * spu_run_lifted_job_abi then sets r3/r4 off the 0xA70 sentinel.
             * Env-gated while bringing this up — default leaves every path as-is. */
            /* Timing probe: a real SPURS task is dispatched when work is signaled.
             * We dispatch immediately at CreateTask. If LBP fills the task's work
             * buffer slightly LATER, delaying the run lets it see real data (=>
             * timing bug, fix = defer/re-dispatch on signal); if it still loops on
             * a null base, the buffer is never filled (=> an audio HLE gap). */
            if (j->image_id != 22) {
                const char* d = getenv("LBP_TASK_DELAY");
                if (d && *d) {
#ifdef _WIN32
                    Sleep((unsigned)(atoi(d) * 1000));
#endif
                }
            }
            /* A generic SPURS taskset task (image != cri 22) MUST get its
             * SpursTasksetContext planted at LS 0x2700 -- the real kernel builds
             * it from the taskset before entry, and the task reads its args and
             * every DMA base pointer out of it. Without it the task runs with a
             * null base and DMAs EVERYTHING from EA 0 (observed on LBP's FMOD
             * mixer: 105k GETs from ea=0x0, degenerate handler targets ->
             * branch-to-0, and the PPU pump blocks forever on EventFlag 0x0100).
             * Planting it makes the mixer read the real FMOD control block
             * (0x0094F5xx) and the EventFlag handshake completes. Default ON;
             * LBP_NO_TASKSET restores the old direct-dispatch for comparison. */
            if (j->image_id != 22 && !getenv("LBP_NO_TASKSET")) {
                extern uint64_t spurs_pm_build_context(uint8_t*, uint32_t, uint32_t, uint32_t, uint32_t);
                /* Use the taskset+taskid captured for THIS job at dispatch (not the
                 * globals, which the next CreateTask clobbers -- the race that made
                 * both audio tasks run task 1's descriptor). */
                if (j->taskset_ea) {
                    spurs_pm_build_context(ls, j->taskset_ea, j->taskid, 0, 0);
                    if (spu_lane_trace()) {
                        fprintf(stderr, "[taskset] built SpursTasksetContext image=%d "
                                "taskset=0x%08X task=%u\n", j->image_id,
                                j->taskset_ea, j->taskid);
                        fflush(stderr);
                    }
                }
            }
            /* ---- Bink-layer probe + real-policy A/B (image 3 = binkspu) ----
             * (1) dump binkspu's Bink work-descriptor at its arg EA so we can see
             *     the output-plane EAs and the plane+0x50 "needs-decode" gate that
             *     gates the frame-output PUT (all prior PUTs went to the 0x927E80
             *     control block, never a plane). This tells us whether the missing
             *     output EA is a Bink/PPU-layer field (this descriptor) or a SPURS
             *     taskset-context field (LS 0x2700, below).
             * (2) LBP_REAL_POLICY: run the REAL lifted taskset policy to build its
             *     SpursTasksetContext and diff it against the C reimpl build_context
             *     planted in `ls` -- shows exactly which fields differ. */
            if (j->image_id == 3) {
                extern uint8_t* vm_base;
                uint32_t arg = j->args_ea;
                /* SPU DMA maps EAs as vm_base + (uint32_t)ea with NO masking
                 * (spu_dma.h:186); vm_base spans the full 4GB so VRAM 0xC0000000+
                 * is directly addressable. (The earlier &0x0FFFFFFF mask read main
                 * code at 0x10B88 instead of the real VRAM descriptor.) */
                #define RDBE32(base, off) (((uint32_t)(base)[(off)]<<24)|((uint32_t)(base)[(off)+1]<<16)| \
                                           ((uint32_t)(base)[(off)+2]<<8)|(base)[(off)+3])
                if (vm_base && arg >= 0x10000) {
                    const uint8_t* d = vm_base + arg;         /* FULL EA, no mask */
                    fprintf(stderr, "[bink-desc] arg=0x%08X 256B work-descriptor:", arg);
                    uint32_t words[64];
                    for (int i = 0; i < 256; i += 16) {
                        fprintf(stderr, "\n   +%03X:", i);
                        for (int k = 0; k < 16; k += 4) {
                            uint32_t w = RDBE32(d, i+k); words[(i+k)/4] = w;
                            fprintf(stderr, " %08X", w);
                        }
                    }
                    fprintf(stderr, "\n");
                    /* Follow each plausible pointer one level: dump +0x00..+0x60 so
                     * the output-plane EA + the plane+0x50 "needs-decode" gate show. */
                    for (int wi = 0; wi < 64; wi++) {
                        uint32_t p = words[wi];
                        if (p < 0x10000 || (p >= 0x50000000u && p < 0xC0000000u)) continue;
                        const uint8_t* q = vm_base + p;
                        fprintf(stderr, "  [desc+%02X]=0x%08X -> +00:%08X +40:%08X +50:%08X(gate) +54:%08X\n",
                                wi*4, p, RDBE32(q,0), RDBE32(q,0x40), RDBE32(q,0x50), RDBE32(q,0x54));
                    }
                    fflush(stderr);
                }
                if (getenv("LBP_REAL_POLICY") && j->taskset_ea) {
                    extern int spurs_run_taskset_policy_probe(uint32_t,uint32_t,uint32_t,
                                                              uint64_t,uint32_t,uint8_t*,uint32_t);
                    /* spurs EA from the taskset header lo32 @ +0x64 (be64 @0x60). */
                    uint32_t ts = j->taskset_ea;
                    uint32_t spurs_ea = 0;
                    if (vm_base) { const uint8_t* t = vm_base + ts;
                        spurs_ea = RDBE32(t, 0x64);
                        /* Why did the policy exit without dispatching? Dump the task
                         * bitsets it reads (task N = bit 127-N; task 2 = bit 125). */
                        fprintf(stderr, "[taskset-bits] RUNNING=%08X%08X READY=%08X%08X ENABLED=%08X%08X SIGNALLED=%08X%08X WAITING=%08X%08X\n",
                                RDBE32(t,0x00),RDBE32(t,0x04), RDBE32(t,0x10),RDBE32(t,0x14),
                                RDBE32(t,0x30),RDBE32(t,0x34), RDBE32(t,0x40),RDBE32(t,0x44),
                                RDBE32(t,0x50),RDBE32(t,0x54)); }
                    uint8_t real2700[0x180];
                    int st = spurs_run_taskset_policy_probe(ts, j->taskid, spurs_ea,
                                                            (uint64_t)ts, 3, real2700, sizeof real2700);
                    fprintf(stderr, "[real-pm] status=0x%X -- LS 0x2700 diff (build_context vs real policy):\n", st);
                    for (uint32_t o = 0; o < sizeof real2700; o += 4) {
                        uint32_t bc = ((uint32_t)ls[0x2700+o]<<24)|((uint32_t)ls[0x2700+o+1]<<16)|
                                      ((uint32_t)ls[0x2700+o+2]<<8)|ls[0x2700+o+3];
                        uint32_t rp = ((uint32_t)real2700[o]<<24)|((uint32_t)real2700[o+1]<<16)|
                                      ((uint32_t)real2700[o+2]<<8)|real2700[o+3];
                        if (bc != rp)
                            fprintf(stderr, "   0x%04X: build=%08X real=%08X\n", 0x2700+o, bc, rp);
                    }
                    /* EMPIRICAL TEST (LBP_POLICY_CTX): overlay the REAL policy's
                     * SpursTasksetContext onto binkspu's LS 0x2700, replacing the C
                     * reimpl, then let binkspu run with it. If the movie plane fills
                     * (not green) the policy's fuller ctx is the fix (H1); if still
                     * green, the frame-output gate is Bink-layer (H2). Keeps the
                     * build_context 0x100 kernel ctx (moduleId "TK") intact. */
                    if (getenv("LBP_POLICY_CTX")) {
                        memcpy(ls + 0x2700, real2700, sizeof real2700);
                        fprintf(stderr, "[real-pm] OVERLAID policy ctx onto binkspu LS 0x2700 (LBP_POLICY_CTX)\n");
                    }
                    fflush(stderr);
                }
                #undef RDBE32
            }
            spu_serial_acquire();       /* one SPU task runs at a time (LBP_SPU_SERIAL) */
            /* Phantom identity (task-arg lane): publish the live ctx under an
             * lv2-table id so (a) an OutMbox/OutIntrMbox the job issues routes
             * through g_spu_out_mbox_hook -> spu_find_thread instead of being
             * dropped, and (b) sys_spu_thread_write_spu_mb can poke this
             * worker's InMbox where it stands. Identity only -- no mailbox
             * reply is synthesized. Unpublish on return so a stale PPU poke
             * cannot land on a dead host stack. */
            spu_run_opts phantom_opts;
            memset(&phantom_opts, 0, sizeof phantom_opts);
            phantom_opts.spu_id = j->phantom_tid;
            unsigned long long r0 = loadtime_on() ? loadtime_us() : 0;
            uint32_t explicit_exit = 0;
            int32_t rc = spu_run_lifted_job_abi_result(j->fn, ls, j->args_ea, j->image_id,
                                                1, j->have_r3 ? j->r3 : 0,
                                                j->phantom_tid ? &phantom_opts : 0, &explicit_exit);
            if (loadtime_on()) { char d[160];
                snprintf(d, sizeof d, "image=%d taskset=0x%08X task=%u rc=%d dur_us=%llu",
                         j->image_id, j->taskset_ea, j->taskid, rc, loadtime_us() - r0);
                loadtime_event("spu_task_run", d); }
            if (j->phantom_tid) { extern void spu_thread_publish_ctx(uint32_t, void*);
                spu_thread_publish_ctx(j->phantom_tid, NULL); }
            /* YDKJ_CRI_RESUME: a real SPURS task is PERSISTENT -- on yield (num=0)
             * the kernel re-enters it when work is signaled. Our HLE runs it once,
             * so it polls the (concurrently PPU-updated) eaContext, finds no work,
             * yields and exits before the PPU marks work-ready. Approximate the
             * resume by re-running the task (fresh context re-read from eaContext)
             * in a bounded loop until it actually DECODES (a >256B video GET sets
             * g_cri_video_dma) or we time out. This does NOT fake data: the task
             * only decodes if the PPU genuinely populated real work meanwhile. */
            if (!explicit_exit && j->image_id == 22 && getenv("YDKJ_CRI_RESUME") && !g_cri_video_dma) {
                for (int attempt = 0; attempt < 400 && !g_cri_video_dma; attempt++) {
#ifdef _WIN32
                    Sleep(3);
#else
                    /* The pause is the point: it is the window in which the
                     * PPU marks work ready. Without it the 400 attempts are
                     * spent before the producer runs at all. */
                    { struct timespec _d = { 0, 3 * 1000 * 1000 }; nanosleep(&_d, NULL); }
#endif
                    memset(ls, 0, SPU_LS_SIZE);
                    uint32_t e2 = 0;
                    if (!spu_elf_load_to_ls(j->image, j->image_size, ls, &e2)) break;
                    rc = spu_run_lifted_job_abi_result(j->fn, ls, j->args_ea, j->image_id,
                                                1, j->have_r3 ? j->r3 : 0, 0, &explicit_exit);
                    if (g_cri_video_dma) {
                        fprintf(stderr, "[cri] RESUME: cri task DECODED real video (attempt %d)\n", attempt);
                        break;
                    }
                }
                if (!g_cri_video_dma)
                    fprintf(stderr, "[cri] RESUME: no work-ready after 400 polls (PPU never marked work)\n");
                fflush(stderr);
            }
            /* YDKJ_CRI_WAKE probe: on cri task (image 22) completion, wake any PPU
             * completion-waiter (the SPU->PPU cellSpursEventFlag completion isn't
             * propagated yet). Tests whether the game then advances to draw content. */
            if (j->image_id == 22 && getenv("YDKJ_CRI_WAKE")) {
                extern void ydkj_wake_all_event_flags(void);
                ydkj_wake_all_event_flags();
                fprintf(stderr, "[cri] YDKJ_CRI_WAKE: woke all event-flag waiters on cri completion\n");
            }
            /* SPU_LS_DUMP=<prefix>: write this job's whole local store when it
             * ends. A reference dump from real hardware is a full local store,
             * so the only way to ask "what ELSE is different" -- rather than
             * checking one guessed word at a time -- is to diff all 256 KB. */
            { const char* pfx = getenv("SPU_LS_DUMP");
              if (pfx) { char path[512];
                  snprintf(path, sizeof path, "%s_img%d.bin", pfx, j->image_id);
                  FILE* f = fopen(path, "wb");
                  if (f) { fwrite(ls, 1, SPU_LS_SIZE, f); fclose(f);
                      fprintf(stderr, "[spu_workload] wrote local store -> %s\n", path); } } }
            if (spu_lane_trace())
                fprintf(stderr, "[spu_workload] async image=%d RETURNED rc=%d "
                        "(entry returned)\n", j->image_id, rc);
            { if (j->image_id > 0 && j->image_id < 64)
                  s_async_ret[j->image_id]++; }
            /* Exit-path discriminator: if the taskset still holds THIS task's
             * latched CSTS_SIGNALLED bit (sig bitset at ts+0x40, MSB-first,
             * 0x80u>>(t&7) -- same arithmetic as the restarter) when the entry
             * returns, the guest fell out of its loop with an unconsumed
             * signal: a shutdown-shaped WAIT_SIGNAL return is the suspect. */
            if (j->taskset_ea && j->taskid < 128) {
                extern uint8_t* vm_base;
                if (vm_base) {
                    const uint8_t* sig = vm_base + j->taskset_ea + 0x40u;
                    if (sig[j->taskid / 8] & (uint8_t)(0x80u >> (j->taskid & 7)))
                        fprintf(stderr, "[taskset] entry returned with signal bit "
                                "latched task=%u taskset=0x%08X\n",
                                j->taskid, j->taskset_ea);
                }
            }
            spu_serial_release();
            if (j->taskset_ea) spu_taskset_task_exited(&j->owner, j->image_id, ls, explicit_exit);
        }
        /* Persistent LS is retained in its taskset slot for the next task; a
         * per-dispatch LS is freed. */
        if (!ts_slot) free(ls);
    }
    if (!ls) { fprintf(stderr, "[taskset] LS allocation failed\n"); cancel_job(j); }
    if (ts_slot) {
#ifdef _WIN32
        ReleaseSRWLockExclusive(&ts_slot->lock);
#else
        pthread_mutex_unlock(&ts_slot->lock);
#endif
    }
    if (loadtime_on()) { char d[160];
        snprintf(d, sizeof d, "image=%d taskset=0x%08X task=%u dur_us=%llu",
                 j->image_id, j->taskset_ea, j->taskid, loadtime_us() - ar0);
        loadtime_event("spu_async", d); }
    free(j);
}

#ifdef _WIN32
#if defined(__GNUC__) && !defined(_MSC_VER)
/* llvm-mingw's winbase.h does not declare this Vista+ API; MSVC's does. */
WINBASEAPI VOID WINAPI GetCurrentThreadStackLimits(PULONG_PTR, PULONG_PTR);
#endif
static DWORD WINAPI spu_async_thread(LPVOID p) {
    /* Reserve handler headroom so a stack overflow in lifted SPU code (e.g. a
     * runaway brsl recursion) can actually reach the STACKOVERFLOW reporter
     * instead of killing the process silently with 0x80000001. */
    { ULONG g = 256 * 1024; SetThreadStackGuarantee(&g); }
    spu_async_run((spu_async_job*)p);
    /* Nothing on this stack may stay in the lock-line reserver set. */
    { ULONG_PTR lo, hi; GetCurrentThreadStackLimits(&lo, &hi);
      extern void spu_coh_forget_range(uintptr_t, uintptr_t);
      spu_coh_forget_range((uintptr_t)lo, (uintptr_t)hi);
      spu_mfc_forget_range((uintptr_t)lo, (uintptr_t)hi); }
    return 0;
}

/* PS3RECOMP_SPU_TASK_POOL=1 (opt-in): run async SPU tasks on reused host
 * threads instead of one new detached thread per task. Every task still
 * starts at once on a thread of its own (see spu_task_pool.h), so a task that
 * waits for another can never be queued behind it. Pool threads keep the
 * 256 MB stack reservation and exit after 2 s idle. Off: a new thread per
 * task, as before. */
static spu_task_pool s_spu_task_pool = SPU_TASK_POOL_INIT(2000u, (size_t)256u << 20);
static unsigned long long s_spu_task_pool_tasks;   /* for the periodic report */
static int spu_task_pool_enabled(void)
{
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("PS3RECOMP_SPU_TASK_POOL");
        v = e && e[0] == '1' && !e[1];
        if (__atomic_exchange_n(&on, v, __ATOMIC_RELAXED) < 0 && v)
            fprintf(stderr, "[spu_workload] async SPU task thread pool on\n");
    }
    return v;
}
static void spu_task_pool_report(void)
{
    const unsigned long long n = __atomic_add_fetch(&s_spu_task_pool_tasks, 1, __ATOMIC_RELAXED);
    if (n == 1 || n % 2000 == 0) {
        spu_task_pool_lock(&s_spu_task_pool);
        fprintf(stderr, "[spu_workload] task pool: tasks=%llu reused=%llu created=%llu retired=%llu threads=%u\n",
                n, s_spu_task_pool.reused, s_spu_task_pool.created,
                s_spu_task_pool.retired, s_spu_task_pool.threads);
        spu_task_pool_unlock(&s_spu_task_pool);
    }
}
/* A pool thread does per task what spu_async_thread does per thread: the
 * stack guarantee once, and after every task the stack leaves the lock-line
 * reserver set, since the next task reuses that stack. */
static void spu_async_pool_run(void* p)
{
    static __declspec(thread) int t_guarantee;
    if (!t_guarantee) { ULONG g = 256 * 1024; SetThreadStackGuarantee(&g); t_guarantee = 1; }
    spu_async_run((spu_async_job*)p);
    { ULONG_PTR lo, hi; GetCurrentThreadStackLimits(&lo, &hi);
      extern void spu_coh_forget_range(uintptr_t, uintptr_t);
      spu_coh_forget_range((uintptr_t)lo, (uintptr_t)hi);
      spu_mfc_forget_range((uintptr_t)lo, (uintptr_t)hi); }
}
#else
static void* spu_async_thread(void* p) { spu_async_run((spu_async_job*)p); return NULL; }

/* PS3RECOMP_SPU_TASK_POOL=1 (opt-in): run async SPU tasks on reused host
 * threads instead of one new detached thread per task. Every task still
 * starts at once on a thread of its own (see spu_task_pool.h), so a task that
 * waits for another can never be queued behind it. Pool threads keep the
 * 256 MB stack reservation and exit after 2 s idle. Off: a new thread per
 * task, as before. */
static spu_task_pool s_spu_task_pool = SPU_TASK_POOL_INIT(2000u, (size_t)256u << 20);
static unsigned long long s_spu_task_pool_tasks;   /* for the periodic report */
static int spu_task_pool_enabled(void)
{
    static int on = -1;
    int v = __atomic_load_n(&on, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("PS3RECOMP_SPU_TASK_POOL");
        v = e && e[0] == '1' && !e[1];
        if (__atomic_exchange_n(&on, v, __ATOMIC_RELAXED) < 0 && v)
            fprintf(stderr, "[spu_workload] async SPU task thread pool on\n");
    }
    return v;
}
static void spu_task_pool_report(void)
{
    const unsigned long long n = __atomic_add_fetch(&s_spu_task_pool_tasks, 1, __ATOMIC_RELAXED);
    if (n == 1 || n % 2000 == 0) {
        spu_task_pool_lock(&s_spu_task_pool);
        fprintf(stderr, "[spu_workload] task pool: tasks=%llu reused=%llu created=%llu retired=%llu threads=%u\n",
                n, s_spu_task_pool.reused, s_spu_task_pool.created,
                s_spu_task_pool.retired, s_spu_task_pool.threads);
        spu_task_pool_unlock(&s_spu_task_pool);
    }
}
static void spu_async_pool_run(void* p) { spu_async_run((spu_async_job*)p); }
#endif

int spu_workload_dispatch_job(const uint8_t* image, uint32_t image_size,
                              uint32_t job_ea, uint32_t job_desc_size)
{
    if (!image || image_size == 0) return 0;

    uint64_t fp = spu_workload_fingerprint(image, image_size);
    spu_lifted_entry_fn fn = NULL;
    int image_id = 0;
    for (unsigned i = 0; i < s_registry_count; i++)
        if (s_registry[i].fp == fp) { fn = s_registry[i].fn; image_id = s_registry[i].image_id; break; }
    if (!fn) {
        /* Capped: an unlifted job a title dispatches every frame (Tornado
         * Outbreak's Wwise audio jobs) wrote 2 GB of these in three minutes,
         * and the logging itself distorts guest timing. */
        { static unsigned long long miss_n = 0;
          if (++miss_n <= 32 || miss_n % 100000 == 0)
            fprintf(stderr, "[spurs-job] dispatch MISS fp=0x%016llX size=%u job=0x%08X (#%llu)\n",
                    (unsigned long long)fp, image_size, job_ea, miss_n); }
        /* SPU_DUMP_MISS=<dir>: write the unrecognised image out so it can be
         * lifted and registered. SPURS job binaries are raw code+data blobs
         * the title loads from its own data files -- unlike sys_spu_image
         * programs they are NOT embedded ELFs in the EBOOT, so
         * tools/extract_spu_images.py cannot find them and this is the only
         * place the bytes exist. One file per fingerprint. */
        { const char* _dir = getenv("SPU_DUMP_MISS");
          if (_dir && *_dir) {
              static uint64_t _seen[64]; static unsigned _nseen = 0;
              unsigned _k = 0;
              for (; _k < _nseen; _k++) if (_seen[_k] == fp) break;
              if (_k == _nseen && _nseen < 64) {
                  char _path[512];
                  _seen[_nseen++] = fp;
                  snprintf(_path, sizeof(_path), "%s/spujob_%016llX_%u.bin",
                           _dir, (unsigned long long)fp, image_size);
                  FILE* _f = fopen(_path, "wb");
                  if (_f) {
                      fwrite(image, 1, image_size, _f);
                      fclose(_f);
                      fprintf(stderr, "[spurs-job] dumped -> %s\n", _path);
                  }
              }
          } }
        return 0;
    }
    /* Two lines plus two explicit flushes PER JOB. A title running its audio
     * chain does ~1500 jobs/s, so this alone was ~6k writes/s through one FILE
     * lock, and it starved the guest threads competing for that lock badly
     * enough to change what the title does (see ps3_log.h). Milestones stay;
     * the per-job pair is verbose-only. */
    int verbose = ps3_log_verbose();
    if (verbose) {
        fprintf(stderr, "[spurs-job] dispatch HIT fp=0x%016llX image=%d job=0x%08X\n",
                (unsigned long long)fp, image_id, job_ea);
        fflush(stderr);
    }
    int rc = spu_run_spurs_job(fn, image_id, job_ea, job_desc_size);
    if (verbose) {
        fprintf(stderr, "[spurs-job] job 0x%08X RETURNED rc=%d\n", job_ea, rc);
        fflush(stderr);
    }
    return 1;
}

/* ---- SPURS task signal channel (real WAIT_SIGNAL semantics) --------------
 *
 * Mirrors the kernel/RPCS3 contract (spursTasksetProcessSyscall):
 *   - _cellSpursSendSignal / cellSpursEventFlagSet mark the task's bit in the
 *     taskset's `signalled` bitset (BE, in the GUEST CellSpursTaskset) and
 *     wake it if sleeping.
 *   - The WAIT_SIGNAL taskset syscall consumes a pending signal, or sleeps
 *     the task until one arrives (POLL_SIGNAL-then-wait, no lost wakeups:
 *     the guest bit is set under the same lock the waiter checks it).
 * The bitset is guest state (SPU-visible); the host lock/condvar exist only
 * to block and wake the task's host thread. */
#include "../../libs/spurs/spurs_taskset.h"

#ifdef _WIN32
static SRWLOCK            s_sig_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE s_sig_cv;   /* zero-init == CONDITION_VARIABLE_INIT */
#else
static pthread_mutex_t s_sig_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_sig_cv   = PTHREAD_COND_INITIALIZER;
#endif

/* Which (taskset, task) pairs are currently parked in WAIT_SIGNAL.
 *
 * A PPU->SPU event-flag Set must be able to reach a task that parked WITHOUT
 * registering a wait slot in the flag: our Set path only signalled tasks listed
 * in the flag`s `used` bitmask, so such a task slept forever while the producer`s
 * memory looked perfectly intact. Same failure class canersaka documented for
 * SPURS queues in Yakuza Dead Souls ("the HLE previously woke only its host
 * condvar, which lifted SPU consumer tasks never wait on").
 *
 * ponytail: deliberately lock-free and racy. A missed entry costs one 1s poll
 * timeout in the waiter; a stale entry costs one spurious signal, which is safe
 * because signals are LATCHED in guest state (CSTS_SIGNALLED) and every wait
 * loop re-checks its own predicate. Add a lock only if this ever needs to be
 * authoritative rather than a hint. */
void spu_taskset_signal_task(uint32_t taskset_ea, uint32_t taskId);  /* defined below */

#define SPU_PARKED_MAX 64
static volatile uint64_t s_parked[SPU_PARKED_MAX];   /* (taskset<<32)|(taskId+1), 0 = free */
static volatile uint32_t s_parked_obj[SPU_PARKED_MAX];  /* LS[0x2FD0] wait object, 0 = unknown */

void spu_taskset_parked_add(uint32_t taskset_ea, uint32_t taskId, uint32_t wait_obj)
{
    uint64_t key = ((uint64_t)taskset_ea << 32) | (uint64_t)(taskId + 1);
    for (int i = 0; i < SPU_PARKED_MAX; i++)
        if (s_parked[i] == 0) { s_parked_obj[i] = wait_obj; s_parked[i] = key; return; }
}

void spu_taskset_parked_del(uint32_t taskset_ea, uint32_t taskId)
{
    uint64_t key = ((uint64_t)taskset_ea << 32) | (uint64_t)(taskId + 1);
    for (int i = 0; i < SPU_PARKED_MAX; i++)
        if (s_parked[i] == key) { s_parked[i] = 0; return; }
}

/* Is a task of `taskset_ea` currently parked in WAIT_SIGNAL? A run bit with
 * no parked waiter and no exit event is either a task executing guest code
 * or a zombie whose runner is gone; signal_arm's watchdog uses this to tell
 * them apart. */
int spu_taskset_parked_query(uint32_t taskset_ea, uint32_t taskId)
{
    uint64_t key = ((uint64_t)taskset_ea << 32) | (uint64_t)(taskId + 1);
    for (int i = 0; i < SPU_PARKED_MAX; i++)
        if (s_parked[i] == key) return 1;
    return 0;
}

/* Round-6: the wait object a parked task named in WAIT_SIGNAL (0 = none).
 * signal_arm's branch-truth log prints it so a stale park is identifiable. */
uint32_t spu_taskset_parked_waitobj(uint32_t taskset_ea, uint32_t taskId)
{
    uint64_t key = ((uint64_t)taskset_ea << 32) | (uint64_t)(taskId + 1);
    for (int i = 0; i < SPU_PARKED_MAX; i++)
        if (s_parked[i] == key) return s_parked_obj[i];
    return 0;
}

/* Event bits owed to a task, keyed by the OBJECT it waits on (flag - 0x80).
 *
 * Writing the bits at Set time loses a race: the guest reads them from
 * object+0x30 immediately on resuming, and a task that took the latched-wake
 * path was never parked for the Set to target. So the Set only RECORDS what is
 * owed, and the WAIT_SIGNAL handler writes it into guest memory just before it
 * hands control back -- at which point the guest cannot yet have read it. */
#define SPU_EFBITS_MAX 16
static volatile uint32_t s_efbits_obj[SPU_EFBITS_MAX];
static volatile uint32_t s_efbits_val[SPU_EFBITS_MAX];

void spu_ef_bits_post(uint32_t obj, uint16_t bits)
{
    if (!obj) return;
    for (int i = 0; i < SPU_EFBITS_MAX; i++)
        if (s_efbits_obj[i] == obj) { s_efbits_val[i] |= bits; return; }
    for (int i = 0; i < SPU_EFBITS_MAX; i++)
        if (s_efbits_obj[i] == 0) { s_efbits_val[i] = bits; s_efbits_obj[i] = obj; return; }
}

/* Take (and clear) whatever is owed to `obj`. 0 = nothing pending. */
uint16_t spu_ef_bits_take(uint32_t obj)
{
    if (!obj) return 0;
    for (int i = 0; i < SPU_EFBITS_MAX; i++)
        if (s_efbits_obj[i] == obj) {
            uint16_t v = (uint16_t)s_efbits_val[i];
            s_efbits_obj[i] = 0; s_efbits_val[i] = 0;
            return v;
        }
    return 0;
}

/* A direction-2 Set that finds NOBODY parked yet is a lost wakeup: the task
 * parks a moment later and sleeps through the signal it was meant to get. Latch
 * one pending wake per taskset; the next task to park consumes it instead of
 * sleeping. One bit, not a counter -- SPURS signals are latched, not queued, so
 * two Sets before a park must not buy two passes through the wait. */
#define SPU_WAKE_LATCH_MAX 16
static volatile uint32_t s_wake_latch[SPU_WAKE_LATCH_MAX];   /* taskset EA, 0 = free */

void spu_taskset_latch_wake(uint32_t taskset_ea)
{
    if (!taskset_ea) return;
    for (int i = 0; i < SPU_WAKE_LATCH_MAX; i++)
        if (s_wake_latch[i] == taskset_ea) return;          /* already latched */
    for (int i = 0; i < SPU_WAKE_LATCH_MAX; i++)
        if (s_wake_latch[i] == 0) { s_wake_latch[i] = taskset_ea; return; }
}

/* Consume a latched wake for this taskset. Returns 1 if one was pending. */
int spu_taskset_consume_wake(uint32_t taskset_ea)
{
    if (!taskset_ea) return 0;
    for (int i = 0; i < SPU_WAKE_LATCH_MAX; i++)
        if (s_wake_latch[i] == taskset_ea) { s_wake_latch[i] = 0; return 1; }
    return 0;
}

/* Signal every task of `taskset_ea` currently parked. Returns how many. */
/* Wake only the task parked on `wait_obj` (0 = any task of the taskset).
 * The guest names its wait object in the WAIT_SIGNAL argument, and for YDKJ`s
 * CRI tasks the flag the PPU sets is exactly wait_obj + 0x80 -- so a Set can
 * address the one task that was waiting for it instead of every parked task. */
int spu_taskset_signal_parked_obj(uint32_t taskset_ea, uint32_t wait_obj)
{
    if (!taskset_ea) return 0;
    int n = 0;
    for (int i = 0; i < SPU_PARKED_MAX; i++) {
        uint64_t k = s_parked[i];
        if (!k || (uint32_t)(k >> 32) != taskset_ea) continue;
        if (wait_obj && s_parked_obj[i] && s_parked_obj[i] != wait_obj) continue;
        spu_taskset_signal_task(taskset_ea, (uint32_t)(k & 0xFFFFFFFFu) - 1u);
        n++;
    }
    return n;
}

/* Deliver a signal to a task (callable from any PPU/host thread). */
void spu_taskset_signal_task(uint32_t taskset_ea, uint32_t taskId)
{
    if (!taskset_ea || taskId >= 128) return;
#ifdef _WIN32
    AcquireSRWLockExclusive(&s_sig_lock);
    ts_lock(); spurs_bitset_set(taskset_ea + CSTS_SIGNALLED, taskId); ts_unlock();
    WakeAllConditionVariable(&s_sig_cv);
    ReleaseSRWLockExclusive(&s_sig_lock);
#else
    pthread_mutex_lock(&s_sig_lock);
    ts_lock(); spurs_bitset_set(taskset_ea + CSTS_SIGNALLED, taskId); ts_unlock();
    pthread_cond_broadcast(&s_sig_cv);
    pthread_mutex_unlock(&s_sig_lock);
#endif
    /* Periodic after the burst: an early hard cap made a whole analysis wave
     * read "signals stopped" off a censored log (F-av-01 in the knowledge
     * base). 1875 signals ~ 10 s at the 187.5 Hz audio cadence. */
    { static unsigned _n = 0; if (_n++ < 24 || (_n % 1875) == 0)
        fprintf(stderr, "[spu_workload] signal task %u (taskset 0x%08X) #%u\n",
                taskId, taskset_ea, _n); fflush(stderr); }
    /* HW pending_ready: if this task is enabled but NOT running (entry already
     * returned -- no exit event will come), arm it ready and re-dispatch from
     * entry. Signals to a live task are consumed by its WAIT_SIGNAL instead. */
    spu_taskset_signal_arm(taskset_ea, taskId);
    /* SPU_SIG_STATS=1: signals per second per (taskset, task, caller). */
    { static int s_on = -1; if (s_on < 0) s_on = getenv("SPU_SIG_STATS") ? 1 : 0;
      if (s_on) {
          static uint32_t ts[32], tk[32]; static uintptr_t ca[32]; static unsigned cnt[32];
          static unsigned long long t0;
          extern unsigned long long ps3_ms_now(void);
          const uintptr_t c = (uintptr_t)__builtin_return_address(0);
          for (int i = 0; i < 32; i++) {
              if (cnt[i] && ts[i] == taskset_ea && tk[i] == taskId && ca[i] == c) { cnt[i]++; break; }
              if (!cnt[i] && !ts[i]) { ts[i] = taskset_ea; tk[i] = taskId; ca[i] = c; cnt[i] = 1; break; }
          }
          unsigned long long now = ps3_ms_now();
          if (!t0) t0 = now;
          if (now - t0 >= 5000) {
              for (int i = 0; i < 32 && ts[i]; i++) {
                  fprintf(stderr, "[sig-stats] taskset=0x%08X task=%u caller=%p %.1f/s\n",
                          ts[i], tk[i], (void*)ca[i], cnt[i] * 1000.0 / (now - t0));
                  cnt[i] = 0; ts[i] = 0;
              }
              t0 = now;
          }
      } }
}

/* WAIT_SIGNAL from the task side (runs ON the task's host thread, called by
 * the 0xA70 taskset-syscall intercept). Consumes a pending signal or blocks
 * until one is delivered. Returns 0 (the syscall's success rc). */
/* Round-7 task-side read window. bg_259 proved the parked waiter WAKES and
 * consumes (beat advances, pen=0), runs its quantum, finds its progress gate
 * still unset in guest memory, and parks again -- the silent wedge loop. The
 * resume path arms the round-5 guest-read ring (spu_channels.c) and this
 * dumps it at WAIT_SIGNAL re-entry: the repeated EA=VALUE names the guest
 * condition no producer ever clears. The ring is global, so a concurrent PM
 * quantum can overwrite entries -- diagnostic bleed, accepted. */
static volatile int s_task_ring_on;
static volatile uint32_t s_task_ring_ts, s_task_ring_tid;
int spu_taskset_ring_repark(uint32_t ts, uint32_t tid)
{
    extern void spu_gread_disarm(void);
    extern void spu_gread_dump(const char*, uint32_t, uint32_t);
    if (!s_task_ring_on) return 0;
    s_task_ring_on = 0;
    spu_gread_disarm();
    if (ts != s_task_ring_ts || tid != s_task_ring_tid) return 0;
    struct rp_ent { uint32_t ea, id; unsigned n; };
    static struct rp_ent s_rp[4];
    struct rp_ent* e = NULL;
    for (int i = 0; i < 4; i++) {
        if (s_rp[i].ea == ts && s_rp[i].id == tid) { e = &s_rp[i]; break; }
        if (!e && !s_rp[i].ea) e = &s_rp[i];
    }
    if (!e || e->n >= 8) return 0;
    if (!e->n) { e->ea = ts; e->id = tid; }
    e->n++;
    fprintf(stderr, "[taskset] re-park task=%u ts=0x%08X (#%u)\n", tid, ts, e->n);
    spu_gread_dump("[taskset] re-park", tid, 0);
    return 1;
}
static unsigned long long spu_wait_signal_now_ms(void)
{
    extern unsigned long long ps3_ms_now(void);
    return ps3_ms_now();
}

static int spu_wait_signal_poll_ms(void)
{
    static int s_poll_ms = -1;
    int v = __atomic_load_n(&s_poll_ms, __ATOMIC_RELAXED);
    if (v < 0) {
        const char* e = getenv("PS3RECOMP_SPU_SIGNAL_POLL_MS");
        const int parsed = e && *e ? atoi(e) : 2;
        v = parsed < 1 ? 1 : (parsed > 1000 ? 1000 : parsed);
        __atomic_store_n(&s_poll_ms, v, __ATOMIC_RELAXED);
    }
    return v;
}

/* A timed-out pass of the WAIT_SIGNAL loop: keep the once-a-second log and the
 * LBP_WS_DRAIN deadline on wall time now that a pass is poll_ms, not 1 s.
 * Returns 1 when the drain deadline is reached. */
static int spu_wait_signal_tick(unsigned long long t_start, unsigned* secs,
                                uint32_t taskId, uint32_t taskset_ea, unsigned drain)
{
    const unsigned el = (unsigned)((spu_wait_signal_now_ms() - t_start) / 1000ull);
    if (el <= *secs) return 0;
    *secs = el;
    static unsigned s_logged = 0;
    if (__atomic_fetch_add(&s_logged, 1, __ATOMIC_RELAXED) < 16) {
        fprintf(stderr, "[spu_workload] task %u (taskset 0x%08X) sleeping "
                "%us in WAIT_SIGNAL\n", taskId, taskset_ea, el);
        fflush(stderr);
    }
    return drain && el >= drain;
}

int spu_taskset_wait_signal(uint32_t taskset_ea, uint32_t taskId)
{
    if (!taskset_ea || taskId >= 128) return 0;
    /* ran= is the wall time this task spent OUT of the wait (decode/mix work
     * per round) -- decisive for "is the Bink decode CPU-bound". TLS: each
     * task runs on its own host thread. */
    static _Thread_local unsigned long long s_wait_exit_ms;
    { extern unsigned long long ps3_ms_now(void);
      unsigned long long _now = ps3_ms_now();
      /* SPU_DEBUG_PRINTS=1 (default 0 / unset): this fires on every task
       * wait-enter; the wait/error diagnostics below are unaffected. TLS:
       * runs on the task's host thread. */
      static _Thread_local int s_dbg = -1;
      if (s_dbg < 0) { const char* e = getenv("SPU_DEBUG_PRINTS");
                       s_dbg = e && atoi(e) != 0; }
      if (s_dbg) {
          static _Thread_local int _n = 0;
          if (_n++ < 200 || (_n % 500) == 0)
              fprintf(stderr, "[spu_workload] WAIT_SIGNAL#%d enter task=%u "
                      "taskset=0x%08X ran=%llums\n", _n, taskId, taskset_ea,
                      s_wait_exit_ms ? (_now - s_wait_exit_ms) : 0ull);
      }
    }
    /* LBP_SYNC_ACK: taskset sync-lane bookkeeping. On real SPURS the taskset
     * POLICY MODULE advances the per-SPU progress lanes (sync+0x40+16*row:
     * ticket u16 @+0, consumer lanes @+2..) as tasks are processed; our HLE
     * runs the task on a dedicated thread and re-runs the PM ~never, so the
     * lanes froze and the skip path's min-of-lanes barrier (sub_4D3730) hung
     * forever. A task ENTERING WAIT_SIGNAL has by definition drained all work
     * dispatched to it, so advancing the active lanes to the published ticket
     * here is semantically the PM's bookkeeping, batched. Validation gate. */
    if (getenv("LBP_SYNC_ACK")) {
        extern uint32_t g_barrier_sync_watch;
        uint32_t b = g_barrier_sync_watch;
        if (b) {
            for (int row = 0; row < 4; row++) {
                uint32_t p = b + 0x40 + 16u * (uint32_t)row;
                extern uint8_t* vm_base;
                uint16_t ticket = (uint16_t)((vm_base[p] << 8) | vm_base[p+1]);
                for (int lane = 0; lane < 7; lane++) {
                    uint32_t la = p + 2 + 2u * (uint32_t)lane;
                    uint16_t cur = (uint16_t)((vm_base[la] << 8) | vm_base[la+1]);
                    if (cur != 0xFFFF && cur < ticket) {
                        vm_base[la]   = (uint8_t)(ticket >> 8);
                        vm_base[la+1] = (uint8_t)ticket;
                    }
                }
            }
            { static int _a = 0; if (_a++ < 8)
                fprintf(stderr, "[sync-ack] lanes advanced to tickets (sync=0x%08X)\n", b); }
        }
    }
    unsigned secs = 0;
    /* LBP_WS_DRAIN=<secs>: EXPERIMENT (general work-drained approximation).
     * A task ENTERING WAIT_SIGNAL has drained the work dispatched to it. In our
     * one-shot SPU model the producer task ran to completion already, so the
     * signal never arrives and the consumer blocks forever (movie/audio/loading
     * deadlock). If set, after <secs> of no real signal we RETURN rc=0 as if the
     * kernel resumed the task with "no pending work" -- lets it run its post-wait
     * path (complete its loop / set completion flags) instead of hanging. 0/unset
     * keeps the block-forever behaviour. Reversible, opt-in. */
    unsigned drain = 0; { const char* e = getenv("LBP_WS_DRAIN"); if (e) { drain = (unsigned)atoi(e); if (!drain) drain = 1; } }
    int drained = 0;
    /* Release the global SPU-serial lock while parked so another SPU task can
     * run (and possibly signal us); re-acquired before returning to resume. */
    spu_serial_release();
    /* The signalled bit is latched in guest memory and re-checked every pass,
     * so how often we look is only a latency bound. Some signal paths can set
     * the bit without waking s_sig_cv (the s_parked table is a racy hint), and
     * with the old 1 s timed wait each missed wake stalled the waiter for 1 s.
     * PS3RECOMP_SPU_SIGNAL_POLL_MS bounds it (default 2; 1000 = old behaviour). */
    const int poll_ms = spu_wait_signal_poll_ms();
    const unsigned long long t_start = spu_wait_signal_now_ms();
#ifdef _WIN32
    AcquireSRWLockExclusive(&s_sig_lock);
    while (!spurs_bitset_test(taskset_ea + CSTS_SIGNALLED, taskId)) {
        if (!SleepConditionVariableSRW(&s_sig_cv, &s_sig_lock, (DWORD)poll_ms, 0) &&
            spu_wait_signal_tick(t_start, &secs, taskId, taskset_ea, drain)) { drained = 1; break; }
    }
    if (!drained) { ts_lock(); spurs_bitset_clear(taskset_ea + CSTS_SIGNALLED, taskId); ts_unlock(); }
    ReleaseSRWLockExclusive(&s_sig_lock);
#else
    pthread_mutex_lock(&s_sig_lock);
    while (!spurs_bitset_test(taskset_ea + CSTS_SIGNALLED, taskId)) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += poll_ms / 1000;
        ts.tv_nsec += (long)(poll_ms % 1000) * 1000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_nsec -= 1000000000L; ts.tv_sec++; }
        if (pthread_cond_timedwait(&s_sig_cv, &s_sig_lock, &ts) != 0 &&
            spu_wait_signal_tick(t_start, &secs, taskId, taskset_ea, drain)) { drained = 1; break; }
    }
    if (!drained) { ts_lock(); spurs_bitset_clear(taskset_ea + CSTS_SIGNALLED, taskId); ts_unlock(); }
    pthread_mutex_unlock(&s_sig_lock);
#endif
    spu_taskset_park_beat(taskset_ea, taskId);   /* liveness beat for the parked-skip heal */
    /* Round-7: resume -- the consumed signal returns this task into its SPU
     * quantum. Open the guest-read window; the WAIT_SIGNAL intercept dumps it
     * when the task comes back to park. */
    { extern void spu_gread_arm(void);
      spu_gread_arm();
      s_task_ring_ts = taskset_ea; s_task_ring_tid = taskId; s_task_ring_on = 1; }
    if (drained) { static int _d = 0; if (_d++ < 24)
        fprintf(stderr, "[spu_workload] task %u (taskset 0x%08X) WS_DRAIN resume "
                "after %us (no signal)\n", taskId, taskset_ea, secs); fflush(stderr); }
    spu_serial_acquire();       /* resume: re-take the serial lock */
    { extern unsigned long long ps3_ms_now(void);
      s_wait_exit_ms = ps3_ms_now(); }   /* stamp for the next entry's ran= */
    return 0;
}

/* ---- SPU_TASK_FINGERPRINT_MEMO: the fingerprint of the task image --------------- */
/* The task dispatch of cellSpursCreateTask hashes the whole task image for each create. One
 * create of the Havok step hashes 124150 bytes on a PPU worker (docs/research/HAVOK_STEP.md,
 * section 3.1). With SPU_TASK_FINGERPRINT_MEMO=1 an unchanged image reuses its hash after an
 * exact byte comparison; the other callers of the fingerprint keep the full hash. Each calling
 * thread prints one line per second of its creates:
 * [task-fp-memo] thread= calls= hits= misses= bytes= hit_p50_us= hit_p90_us= miss_p50_us= miss_p90_us=
 * A time is the time of the create in its class, as the upper bound of its bin. */
static unsigned long long memo_now_us(void) {
#ifdef _WIN32
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f);
    return (unsigned long long)(t.QuadPart / f.QuadPart) * 1000000ULL +
           (unsigned long long)(t.QuadPart % f.QuadPart) * 1000000ULL / (unsigned long long)f.QuadPart;
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000ULL + (unsigned long long)ts.tv_nsec / 1000ULL;
#endif
}
static const unsigned memo_bins[] = { 5, 10, 20, 50, 100, 200, 500, 1000, 5000 };
#define MEMO_BIN_COUNT ((int)(sizeof(memo_bins) / sizeof(memo_bins[0])) + 1)
typedef struct {
    unsigned long long calls, hits, misses, bytes, line_us;
    unsigned long long hit_bins[MEMO_BIN_COUNT], miss_bins[MEMO_BIN_COUNT];
} task_memo_counters;
static SPU_FP_THREAD_LOCAL task_memo_counters s_task_memo;
static void memo_bin_add(unsigned long long* bins, unsigned long long us) {
    int i = 0;
    while (i + 1 < MEMO_BIN_COUNT && us >= memo_bins[i]) i++;
    bins[i]++;
}
static unsigned memo_bound(const unsigned long long* bins, unsigned percent) {
    unsigned long long total = 0, seen = 0;
    int i;
    for (i = 0; i < MEMO_BIN_COUNT; i++) total += bins[i];
    if (!total) return 0;
    for (i = 0; i < MEMO_BIN_COUNT; i++) {
        seen += bins[i];
        if (seen * 100 >= total * percent) return i + 1 < MEMO_BIN_COUNT ? memo_bins[i] : 10000;
    }
    return 0;
}
/* One create of the thread: its class, its time, and the line of a closed second. */
static void memo_count(int hit, unsigned long long spent_us, size_t n) {
    task_memo_counters* m = &s_task_memo;
    const unsigned long long now = memo_now_us();
    m->calls++; m->bytes += (unsigned long long)n;
    memo_bin_add(hit ? m->hit_bins : m->miss_bins, spent_us);
    if (hit) m->hits++; else m->misses++;
    if (!m->line_us) { m->line_us = now; return; }
    if (now - m->line_us < 1000000ULL) return;
    m->line_us = now;
#ifdef _WIN32
    { const unsigned long thread_id = (unsigned long)GetCurrentThreadId();
#else
    { const unsigned long thread_id = (unsigned long)(uintptr_t)pthread_self();
#endif
      fprintf(stderr, "[task-fp-memo] thread=%lu calls=%llu hits=%llu misses=%llu bytes=%llu "
              "hit_p50_us=%u hit_p90_us=%u miss_p50_us=%u miss_p90_us=%u\n", thread_id,
              (unsigned long long)m->calls, (unsigned long long)m->hits, (unsigned long long)m->misses,
              (unsigned long long)m->bytes, memo_bound(m->hit_bins, 50), memo_bound(m->hit_bins, 90),
              memo_bound(m->miss_bins, 50), memo_bound(m->miss_bins, 90)); }
    memset(m, 0, sizeof(*m)); m->line_us = now;
}
uint64_t spu_workload_fingerprint_task(const void* data, size_t n)
{
    if (!spu_fp_task_memo_on()) return spu_workload_fingerprint(data, n);
    spu_fp_cache* c = spu_fp_thread_get();
    const uint64_t hits = c ? c->hits : 0;
    const unsigned long long start = memo_now_us();
    const uint64_t hash = spu_fp_cached_on(data, n, spu_workload_fingerprint_raw);
    c = spu_fp_thread_get();
    memo_count(c && c->hits != hits, memo_now_us() - start, n);
    return hash;
}

int spu_workload_dispatch_owned(const uint8_t* image, uint32_t image_size,
    uint32_t args_ea, const uint32_t* task_arg, const spu_task_owner* owner)
{
    if (owner && (!owner->taskset_ea || owner->taskid >= 128 || !owner->generation || !owner->dispatch)) return 0;
    uint32_t taskset_ea = owner ? owner->taskset_ea : 0, taskid = owner ? owner->taskid : 0;
    if (!image || image_size == 0) return 0;

    uint64_t fp = spu_workload_fingerprint_task(image, image_size);
    spu_lifted_entry_fn fn = NULL;
    int image_id = 0;
    for (unsigned i = 0; i < s_registry_count; i++)
        if (s_registry[i].fp == fp) { fn = s_registry[i].fn; image_id = s_registry[i].image_id; break; }
    { if (image_id > 0 && image_id < 64) {
          /* bg_278 round 22: per-image dispatch/return tallies. img 210
           * must dispatch through THIS lane (the resident-code DISPATCH
           * probe sees it never); the image whose returns stop at the
           * wedge boundary is the lost-completion victim. */
          unsigned n = ++s_async_disp[image_id];
          if (n <= 8 || (n % 128) == 0) {
              fprintf(stderr, "[async-lane] dispatch img=%d #%u (ret/disp: ",
                      image_id, n);
              for (int k = 1; k < 64; k++)
                  if (s_async_disp[k])
                      fprintf(stderr, "%d:%u/%u ", k, s_async_ret[k], s_async_disp[k]);
              fprintf(stderr, ")\n"); fflush(stderr);
          } } }
    if (!fn) {
        /* SPU_DUMP_MISS also applies here. The sync path has written the
         * unrecognised image out for a while and the async path did not, so a
         * workload policy module -- which is always dispatched async, being a
         * persistent worker -- could only ever report a fingerprint you had no
         * way to resolve. These blobs are not ELFs in the EBOOT, so this dump
         * is the only place their bytes exist. */
        { const char* _dir = getenv("SPU_DUMP_MISS");
          if (_dir && *_dir) {
              static uint64_t _seen[64]; static unsigned _nseen = 0;
              unsigned _k = 0;
              for (; _k < _nseen; _k++) if (_seen[_k] == fp) break;
              if (_k == _nseen && _nseen < 64) {
                  char _path[512];
                  _seen[_nseen++] = fp;
                  snprintf(_path, sizeof(_path), "%s/spujob_%016llX_%u.bin",
                           _dir, (unsigned long long)fp, image_size);
                  FILE* _f = fopen(_path, "wb");
                  if (_f) { fwrite(image, 1, image_size, _f); fclose(_f);
                      fprintf(stderr, "[spu_workload] wrote %s\n", _path); }
              }
          } }
        fprintf(stderr, "[spu_workload] async dispatch MISS fp=0x%016llX size=%u\n",
                (unsigned long long)fp, image_size);
        return 0;
    }

    spu_async_job* j = (spu_async_job*)malloc(sizeof(*j));
    if (!j) return 0;
    j->image = image; j->image_size = image_size; j->args_ea = args_ea;
    j->fn = fn; j->image_id = image_id;
    /* Ownership comes from this call, independently of other dispatchers. */
    j->taskset_ea = taskset_ea; j->taskid = taskid;
    j->owner = owner ? *owner : (spu_task_owner){0};
    /* Capture the SPURS task register image NOW (PPU thread, synchronous).
     * Two sources, priority order:
     *   1. task_arg = the game's own 128-bit CellSpursTaskArgument (TI_ARGS).
     *      This is what the SPURS kernel loads into r3 on HW, for the FIRST
     *      dispatch and every re-dispatch alike. Supplied by the taskset
     *      scans (task exit / signal-armed re-dispatch).
     *   2. the game's descriptor at eaContext+0x10 = {0x40-marker handle,
     *      workload EAs} -- the form CreateTask's own dispatch path still
     *      uses (task_arg==NULL there). The async SPU thread reading it
     *      later would race the PPU stack. word1 of the override is only
     *      substituted with args_ea when the game's word1 is zero. */
    j->have_r3 = 0;
    if (task_arg) {
        for (int k = 0; k < 4; k++) j->r3[k] = task_arg[k];
        j->have_r3 = 1;
    } else if (args_ea) {
        extern uint8_t* vm_base;
        const uint8_t* c = vm_base + args_ea + 0x10;
        for (int k = 0; k < 4; k++)
            j->r3[k] = ((uint32_t)c[k*4]<<24)|((uint32_t)c[k*4+1]<<16)|
                       ((uint32_t)c[k*4+2]<<8)|c[k*4+3];
        if ((j->r3[0] >> 16) == 0x40) j->have_r3 = 1;   /* valid marker */
    }
    /* Task-arg lane gets an lv2-table identity (see spu_async_run). Allocated
     * on the PPU thread so the entry exists before the job's first mailbox
     * word. Exhaustion returns 0 -> old identity-less behavior. */
    j->phantom_tid = 0;
    if (task_arg) { extern uint32_t spu_thread_register_phantom(void);
        j->phantom_tid = spu_thread_register_phantom(); }

    if (spu_lane_trace())
        fprintf(stderr,
            "[spu_workload] dispatch HIT (async) fp=0x%016llX args=0x%08X image=%d -> spawning thread\n",
            (unsigned long long)fp, args_ea, image_id);
    if (args_ea) { extern uint8_t* vm_base; const uint8_t* c = vm_base + args_ea;
        static int _d=0; if (_d++ < 1) {
            /* Dump a larger window of the task context buffer + scan for any word
             * that looks like the LS[0xBEC0] target (i.e. a small LS-range value),
             * to see if the kernel-restored LS data lives here (real game data). */
            /* The policy module restores the task context from a save buffer into
             * LS 0xB200; LS[0xBEC0] = ctxbuf + 0xCC0. Check the heap-EA candidates
             * in the descriptor for a save buffer whose +0xCC0/+0xCC8 holds a
             * small LS pointer (a valid P for LS[0xBEC8]). */
            uint32_t cand[5];
            cand[0]=((uint32_t)c[0x14]<<24)|((uint32_t)c[0x15]<<16)|((uint32_t)c[0x16]<<8)|c[0x17];
            cand[1]=((uint32_t)c[0x1C]<<24)|((uint32_t)c[0x1D]<<16)|((uint32_t)c[0x1E]<<8)|c[0x1F];
            cand[2]=((uint32_t)c[0x98]<<24)|((uint32_t)c[0x99]<<16)|((uint32_t)c[0x9A]<<8)|c[0x9B];
            cand[3]=((uint32_t)c[0xB8]<<24)|((uint32_t)c[0xB9]<<16)|((uint32_t)c[0xBA]<<8)|c[0xBB];
            cand[4]=((uint32_t)c[0x16C]<<24)|((uint32_t)c[0x16D]<<16)|((uint32_t)c[0x16E]<<8)|c[0x16F];
            for (int ci=0; ci<5; ci++) {
                uint32_t ea=cand[ci]; if (!ea || ea>=0x10000000) continue;
                const uint8_t* b = vm_base + ea + 0xCC0;
                fprintf(stderr, "[ctxbuf cand 0x%08X +0xCC0]:", ea);
                for (int k=0;k<0x20;k+=4) {
                    uint32_t w=((uint32_t)b[k]<<24)|((uint32_t)b[k+1]<<16)|((uint32_t)b[k+2]<<8)|b[k+3];
                    fprintf(stderr, " %08X%s", w, (w>0&&w<0x40000)?"<LS":"");
                }
                fprintf(stderr, "\n");
            } } }

#include "../platform/thread_name.h"   /* ps3_thread_setname: CPU-time attribution */
#ifdef _WIN32
    /* 256MB RESERVE (not commit): the Bink SPU decoder's per-macroblock brsl
     * chains are deep host call chains with fat lifted frames -- a 1MB stack
     * blew the guard page (STATUS_GUARD_PAGE_VIOLATION 0x80000001, silent
     * process death) the moment the real decode path first executed. */
    if (spu_task_pool_enabled()) {
        /* j may be freed by its task as soon as it is handed off. */
        HANDLE nt = NULL;
        if (!spu_task_pool_submit_ex(&s_spu_task_pool, &j->pool_item, spu_async_pool_run, j, &nt)) {
            free(j);
            return 0;
        }
        if (nt) { ps3_thread_setname((uintptr_t)nt, "spu_async"); CloseHandle(nt); }
        spu_task_pool_report();
        return 1;
    }
    HANDLE th = CreateThread(NULL, 256u << 20, spu_async_thread, j,
                             STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!th) { free(j); return 0; }
    ps3_thread_setname((uintptr_t)th, "spu_async");
    CloseHandle(th);   /* detached */
#else
    /* Same 256 MB reservation, for the same reason: pthread stacks are
     * mmap'd and committed on touch, so this reserves address space rather
     * than memory. The default is 512 KB on Darwin, half the 1 MB that blew
     * the guard page above. */
    if (spu_task_pool_enabled()) {
        if (!spu_task_pool_submit(&s_spu_task_pool, &j->pool_item, spu_async_pool_run, j)) {
            free(j);
            return 0;
        }
        spu_task_pool_report();
        return 1;
    }
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    int prc = EINVAL;
    if (pthread_attr_setstacksize(&attr, 256u << 20) == 0)
        prc = pthread_create(&th, &attr, spu_async_thread, j);
    pthread_attr_destroy(&attr);
    /* A host that will not reserve that much still gets the thread, on the
     * default stack: a shallow SPU job runs there, and a deep one dying
     * beats never dispatching at all. */
    if (prc != 0)
        prc = pthread_create(&th, NULL, spu_async_thread, j);
    if (prc != 0) { free(j); return 0; }
    pthread_detach(th);
#endif
    return 1;
}

int spu_workload_dispatch_async(const uint8_t* image, uint32_t image_size,
                                uint32_t args_ea, const uint32_t* task_arg)
{
    return spu_workload_dispatch_task(image, image_size, args_ea, task_arg, 0, 0);
}

int spu_workload_dispatch_task(const uint8_t* image, uint32_t image_size,
    uint32_t args_ea, const uint32_t* task_arg, uint32_t taskset_ea, uint32_t taskid)
{
    if (taskid >= 128 || (!taskset_ea && taskid)) return 0;
    if (!taskset_ea) return spu_workload_dispatch_owned(image, image_size, args_ea, task_arg, NULL);
    extern uint8_t* vm_base;
    spu_task_owner owner;
    ts_lock(); int claimed = spu_task_claim_locked(taskset_ea, vm_base + taskset_ea, taskid, &owner); ts_unlock();
    if (!claimed) return 0;
    int result = spu_workload_dispatch_owned(image, image_size, args_ea, task_arg, &owner);
    if (!result) { ts_lock(); spu_task_cancel_locked(&owner, vm_base + taskset_ea); ts_unlock(); }
    return result;
}
