/* FIFO block decode (issue 333).
 *
 * The drain of the FIFO (cellGcmSys.c) reads the words of one packet with
 * one read and passes them to rsx_process_block, when these hold:
 *   - RSX_FIFO_BLOCK is not 0 (the default);
 *   - the packet lies in one IO page of 1 MB (the caller has base_ea);
 *   - no debug switch is on.
 * The other packets keep the path of one read for each word.
 *
 * rsx_process_block calls rsx_process_method for each word whose slot is not
 * K_NONE. rsx_process_method returns -1 at once for a word whose slot is
 * K_NONE, before it writes anything, so both paths give the same state.
 * The kind table stays private to rsx_commands.c: this header exports the
 * table itself, the value of K_NONE and the block function. */
#ifndef PS3EMU_RSX_FIFO_BLOCK_H
#define PS3EMU_RSX_FIFO_BLOCK_H

#include <string.h>               /* memcpy -- a word of any alignment */

#include "rsx_commands.h"         /* rsx_state */
#include "ps3emu/endian.h"        /* ps3_bswap32 */
#include "ps3emu/ps3types.h"      /* u32 */

/* One big-endian word of guest memory at p, in host order. A word of the
 * FIFO has a 4-byte alignment and lies in one IO page. The load accepts
 * any alignment, so a word at the end of a page reads the same. */
static inline u32 rsx_fifo_block_word(const unsigned char* p)
{
    u32 raw;
    memcpy(&raw, p, 4);
    return ps3_bswap32(raw);
}

/* The kind table of the decoder: RSX_METHOD_SLOTS bytes, one kind for each
 * method slot of 4 bytes. The answer is the table itself: the kinds change
 * at runtime (training), so a copy would be wrong. */
const unsigned char* rsx_method_kinds(void);

/* The value of the kind that rsx_process_block does not pass. */
u32 rsx_method_none_kind(void);

/* The words of one packet of the FIFO in guest byte order. The method
 * increases by step for each word (type 0), or stays (type 2, step 0).
 * *none is the number of words with the slot K_NONE. The answer is the
 * number of calls of rsx_process_method. */
u32 rsx_process_block(rsx_state* state, u32 method, u32 step, const unsigned char* words, u32 count,
                      u32* none);

#endif
