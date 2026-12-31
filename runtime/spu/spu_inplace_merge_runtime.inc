/* Include once in each runtime binary. Standalone DMA consumers use the same
 * configuration and learned-range code as the channel runtime. */
#ifndef SPU_INPLACE_MERGE_RUNTIME_H
#define SPU_INPLACE_MERGE_RUNTIME_H
#include "spu_dma.h"
#include <errno.h>
#include <limits.h>

/* Publish configuration once for all translation units and SPU workers.
 * Environment changes after first use do not change this configuration. */
static struct {
    int on, count, ids[8];
} s_ipm_config;
static int s_ipm_config_ready;
static SRWLOCK s_ipm_config_lock = SRWLOCK_INIT;
static void spu_ipm_config_init(void)
{
    if (__atomic_load_n(&s_ipm_config_ready, __ATOMIC_ACQUIRE)) return;
    AcquireSRWLockExclusive(&s_ipm_config_lock);
    if (!__atomic_load_n(&s_ipm_config_ready, __ATOMIC_RELAXED)) {
        const char* e = getenv("SPU_INPLACE_MERGE");
        s_ipm_config.on = e && strcmp(e, "1") == 0;
        e = getenv("SPU_INPLACE_MERGE_IMAGES");
        while (e && *e == ' ') ++e;
        while (e && *e) {
            char* end;
            errno = 0;
            long image = strtol(e, &end, 10);
            if (end == e || errno == ERANGE || image < 0 || image > INT_MAX ||
                s_ipm_config.count == 8) {
                s_ipm_config.on = 0;
                fprintf(stderr, "[ipm] invalid image filter; merge disabled\n");
                break;
            }
            s_ipm_config.ids[s_ipm_config.count++] = (int)image;
            e = end;
            while (*e == ' ') ++e;
            if (!*e) break;
            if (*e != ',') {
                s_ipm_config.on = 0;
                fprintf(stderr, "[ipm] invalid image filter; merge disabled\n");
                break;
            }
            ++e;
            while (*e == ' ') ++e;
            if (!*e) {
                s_ipm_config.on = 0;
                fprintf(stderr, "[ipm] invalid image filter; merge disabled\n");
            }
        }
        __atomic_store_n(&s_ipm_config_ready, 1, __ATOMIC_RELEASE);
    }
    ReleaseSRWLockExclusive(&s_ipm_config_lock);
}

int spu_ipm_on(void)
{
    spu_ipm_config_init();
    return s_ipm_config.on;
}

int spu_ipm_image_allowed(int image_id)
{
    spu_ipm_config_init();
    if (!s_ipm_config.on || image_id < 0) return 0;
    if (!s_ipm_config.count) return 1;
    for (int i = 0; i < s_ipm_config.count; ++i)
        if (s_ipm_config.ids[i] == image_id) return 1;
    return 0;
}

/* Range-only hashing lets a kernel GET find bytes learned by a later job.
 * The exact image remains part of each key and gates every merged PUT.
 * No allocation generation is available here. Address reuse is not proven safe. */
static struct { uint64_t key; int image_id; } s_ipm_keys[SPU_IPM_KEYS];
static SRWLOCK s_ipm_keys_lock = SRWLOCK_INIT;
long long g_spu_ipm_stat[4];
static uint32_t spu_ipm_slot(uint64_t key)
{
    return (uint32_t)((key * 0x9E3779B97F4A7C15ull) >> 52) & (SPU_IPM_KEYS - 1u);
}

/* Every GET of every SPU asks here, so it takes no lock: a pair is only added,
 * never changed or removed, and its key is stored last. */
int spu_ipm_learned(uint64_t key, int image_id, int any_image)
{
    for (uint32_t n = 0, i = spu_ipm_slot(key); n < SPU_IPM_KEYS;
         ++n, i = (i + 1u) & (SPU_IPM_KEYS - 1u)) {
        const uint64_t held = __atomic_load_n(&s_ipm_keys[i].key, __ATOMIC_ACQUIRE);
        if (!held) return 0;
        if (held == key && (any_image || __atomic_load_n(&s_ipm_keys[i].image_id, __ATOMIC_RELAXED) == image_id))
            return 1;
    }
    return 0;
}

void spu_ipm_learn(uint64_t key, int image_id)
{
    if (!spu_ipm_image_allowed(image_id)) return;
    AcquireSRWLockExclusive(&s_ipm_keys_lock);
    for (uint32_t n = 0, i = spu_ipm_slot(key); n < SPU_IPM_KEYS;
         ++n, i = (i + 1u) & (SPU_IPM_KEYS - 1u)) {
        if (s_ipm_keys[i].key == key && s_ipm_keys[i].image_id == image_id) break;
        if (s_ipm_keys[i].key) continue;
        __atomic_store_n(&s_ipm_keys[i].image_id, image_id, __ATOMIC_RELAXED);
        __atomic_store_n(&s_ipm_keys[i].key, key, __ATOMIC_RELEASE);
        long long count = __atomic_add_fetch(&g_spu_ipm_stat[3], 1, __ATOMIC_RELAXED);
        if (count <= 16 || (count & 255) == 0)
            fprintf(stderr, "[ipm] learned in-place range #%lld image=%d ea=0x%08X size=%u\n",
                    count, image_id, (uint32_t)(key >> 32), (uint32_t)key);
        break;
    }
    ReleaseSRWLockExclusive(&s_ipm_keys_lock);
}
#endif
