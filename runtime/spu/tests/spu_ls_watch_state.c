/* Link unit for a test that uses the SPU LS accessors without spu_channels.c.
 * Every accessor checks g_spu_ls_watch_n, so the state must exist once. The
 * definitions are the ones of spu_channels.c (spu_ls_watch.inc). */
#include "spu_context.h"
#include "spu_ls_watch.inc"
