/* spu_job_dump.h - opt-in dump of the jobs of one SPU image.
 *
 * For each job that enters at one address, the dump holds the local store at
 * entry, each exit from the image span with the local store at the last exit,
 * and the bytes of each DMA transfer in time order. The dump is off by
 * default. The switch and the record format are in spu_job_dump.inc. */
#ifndef SPU_JOB_DUMP_H
#define SPU_JOB_DUMP_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct spu_context;

/* 0: the switch is not read yet. 1: the dump is on. -1: the dump is off. The
 * two hooks below read it on their hot paths. One merged definition per
 * program (selectany / weak), like the option words of spu_context.h: a unit
 * that calls a hook links without spu_job_dump.inc, and spu_job_dump.inc
 * does not define the gate again (fork: tests link parts of the SPU runtime
 * alone). */
#if defined(_MSC_VER)
#define SPU_JOB_DUMP_GATE __declspec(selectany)
#else
#define SPU_JOB_DUMP_GATE __attribute__((weak))
#endif
SPU_JOB_DUMP_GATE int g_spu_job_dump = -1;

#ifdef SPU_JOB_DUMP_IMPL
/* Admission probe of the owned-job path. A probe at the entry address starts
 * a job. A probe that leaves the image span stores an exit point. The next
 * entry, the select-workload address and the exit of the process close the
 * job. `pc` is the address that the admission test examines. */
void spu_job_dump_probe(const struct spu_context* ctx, uint32_t pc);

/* One DMA transfer that will move `size` bytes. `is_get` is the result of
 * mfc_is_get(cmd). `bytes` is the source of the copy: guest memory for a
 * get, local store for a put. */
void spu_job_dump_dma(const struct spu_context* ctx, uint32_t lsa, uint32_t ea,
                      uint32_t size, uint32_t cmd, int is_get, const uint8_t* bytes);

#else /* !SPU_JOB_DUMP_IMPL */
/* A unit that does not include spu_job_dump.inc links these: the dump stays
 * off. The one unit that includes the .inc defines SPU_JOB_DUMP_IMPL before
 * its first include. C rejects a static definition after a prototype with
 * external linkage, so the stubs and the prototypes are in different branches. */
static inline void spu_job_dump_probe(const struct spu_context* ctx, uint32_t pc)
{
    (void)ctx; (void)pc;
}
static inline void spu_job_dump_dma(const struct spu_context* ctx, uint32_t lsa, uint32_t ea,
                                    uint32_t size, uint32_t cmd, int is_get, const uint8_t* bytes)
{
    (void)ctx; (void)lsa; (void)ea; (void)size; (void)cmd; (void)is_get; (void)bytes;
}
#endif /* SPU_JOB_DUMP_IMPL */

#ifdef __cplusplus
}
#endif

#endif /* SPU_JOB_DUMP_H */
