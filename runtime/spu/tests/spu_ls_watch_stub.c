/* Link unit for a test fixture that reads or writes the local store through
 * spu_context.h without spu_channels.c: gcc emits the inline watch readers of
 * that header into every such unit, so the watch state must exist once. The
 * watch stays off, as the harness of tools/test_spu_smc_lqa_stqa.py keeps it. */
#include <stdint.h>

int g_spu_ls_watch_n = 0;
void spu_ls_watch_slow(uint32_t lsa, int is_write, const uint8_t* p, uint32_t pc, uint32_t lr)
{ (void)lsa; (void)is_write; (void)p; (void)pc; (void)lr; }
