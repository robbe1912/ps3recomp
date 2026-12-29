/*
 * ps3recomp - SPU (Synergistic Processing Unit) execution context
 *
 * Models the full architectural state of an SPU:
 *   - 128 x 128-bit general-purpose registers
 *   - 256 KB local store
 *   - Channel state (MFC command queue, mailboxes, signal notification)
 */

#ifndef SPU_CONTEXT_H
#define SPU_CONTEXT_H
#include "../../include/ps3emu/spu_execution_observer.h"

#include "../../include/ps3emu/ps3types.h"
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Portable 16-byte alignment (MSVC __declspec vs GCC/clang __attribute__). */
#if defined(_MSC_VER)
#  define SPU_ALIGN16 __declspec(align(16))
#else
#  define SPU_ALIGN16 __attribute__((aligned(16)))
#endif

/* Portable cold/noinline and always-inline qualifiers. */
#ifndef SPU_NOINLINE_COLD
#  if defined(_MSC_VER) && !defined(__clang__)
#    define SPU_NOINLINE_COLD __declspec(noinline)
#  else
#    define SPU_NOINLINE_COLD __attribute__((noinline, cold))
#  endif
#endif
#ifndef SPU_ALWAYS_INLINE
#  if defined(_MSC_VER) && !defined(__clang__)
#    define SPU_ALWAYS_INLINE static __forceinline
#  else
#    define SPU_ALWAYS_INLINE static inline __attribute__((always_inline))
#  endif
#endif

/* Local store size: 256 KB */
#define SPU_LS_SIZE         (256 * 1024)
#define SPU_LS_MASK         (SPU_LS_SIZE - 1)

/* ---------------------------------------------------------------------------
 * Reusable env-driven LS watchpoint (mini-debugger, no rebuild to retarget).
 *   SPU_LS_WATCH=0x1BE80        watch one 16-byte LS line (reads + writes)
 *   SPU_LS_WATCH=0x1BE80,0x927D80  up to 4 comma-separated addresses
 * Fires from every SPU image's spu_ls_read128/write128. Cheap: one cached
 * compare on the hot path when disabled.
 * -----------------------------------------------------------------------*/
/* The check sits on every spu_ls_read128/write128, so the disabled case must
 * be one load and a branch: it was a real call (the function-local statics
 * kept it out of line) and ~9% of GH3's FMOD mixer task. The list lives in
 * spu_channels.c; g_spu_ls_watch_n is -1 until the first check reads the env. */
extern int g_spu_ls_watch_n;
void spu_ls_watch_slow(uint32_t lsa, int is_write, const uint8_t* p, uint32_t pc, uint32_t lr);
unsigned* spu_ls_watch_list(int* out_n);   /* the armed lines (n may be 0) */
static inline void spu_ls_watch_hit2(uint32_t lsa, int is_write, const uint8_t* p,
                                     uint32_t pc, uint32_t lr) {
    if (__builtin_expect(g_spu_ls_watch_n == 0, 1)) return;
    spu_ls_watch_slow(lsa, is_write, p, pc, lr);
}
static inline void spu_ls_watch_hit(uint32_t lsa, int is_write, const uint8_t* p) {
    spu_ls_watch_hit2(lsa, is_write, p, 0, 0);
}

/* Maximum number of MFC tag groups */
#define SPU_MFC_MAX_TAGS    32

/* Mailbox / signal capacities */
#define SPU_MBOX_DEPTH      1    /* SPU write outbound mailbox depth */
#define SPU_INTR_MBOX_DEPTH 1    /* SPU write inbound interrupt mailbox depth */

/* ---------------------------------------------------------------------------
 * SPU channel IDs
 * -----------------------------------------------------------------------*/
#define SPU_RdEventStat     0
#define SPU_WrEventMask     1
#define SPU_WrEventAck      2
#define SPU_RdSigNotify1    3
#define SPU_RdSigNotify2    4
#define SPU_WrDec           7
#define SPU_RdDec           8
#define SPU_RdEventMask     11
#define SPU_RdMachStat      13
#define SPU_WrSRR0          14
#define SPU_RdSRR0          15
#define SPU_WrOutMbox       28
#define SPU_RdInMbox        29
#define SPU_WrOutIntrMbox   30

/* MFC channels */
#define MFC_WrMSSyncReq     9
#define MFC_RdTagMask       12
#define MFC_LSA             16
#define MFC_EAH             17
#define MFC_EAL             18
#define MFC_Size            19
#define MFC_TagID           20
#define MFC_Cmd             21
#define MFC_WrTagMask       22
#define MFC_WrTagUpdate     23
#define MFC_RdTagStat       24
#define MFC_RdListStallStat 25
#define MFC_WrListStallAck  26
#define MFC_RdAtomicStat    27

/* ---------------------------------------------------------------------------
 * MFC DMA command opcodes
 * -----------------------------------------------------------------------*/
#define MFC_PUT_CMD         0x20
#define MFC_PUTB_CMD        0x21
#define MFC_PUTF_CMD        0x22
#define MFC_GET_CMD         0x40
#define MFC_GETB_CMD        0x41
#define MFC_GETF_CMD        0x42
#define MFC_PUTL_CMD        0x24
#define MFC_PUTLB_CMD       0x25
#define MFC_PUTLF_CMD       0x26
#define MFC_GETL_CMD        0x44
#define MFC_GETLB_CMD       0x45
#define MFC_GETLF_CMD       0x46
#define MFC_SNDSIG_CMD      0xA0
#define MFC_BARRIER_CMD     0xC0
#define MFC_EIEIO_CMD       0xC8
#define MFC_SYNC_CMD        0xCC

/* Atomic (lock-line reservation) commands -- operate on a 128-byte line. */
#define MFC_GETLLAR_CMD     0xD0   /* get + reserve line                      */
#define MFC_PUTLLC_CMD      0xB4   /* store conditional (fails if line moved) */
#define MFC_PUTLLUC_CMD     0xB0   /* store unconditional, clears reservation */
#define MFC_PUTQLLUC_CMD    0xB8   /* queued store unconditional              */
#define MFC_ATOMIC_LINE     128

/* ---------------------------------------------------------------------------
 * Channel state
 * -----------------------------------------------------------------------*/
/* Channel capacity. Most SPU channels are genuinely one deep, but the PPU->SPU
 * inbound mailbox is FOUR on hardware, and a title that sends a multi-word
 * message writes the words back to back after checking the free-slot count. A
 * one-deep channel drops all but one of them, and the SPU then blocks forever
 * on a message it half received -- silently, because nothing is wrong with
 * either side. The Orange Box sends CB.SPU descriptors of two words from one
 * call site and FIVE from another -- one more than the mailbox is deep, so a
 * whole message never fits at once and the sender has to poll free slots while
 * the SPU drains, exactly as on hardware. (The rcv_evt[4] queue below is the
 * same problem, solved once ad hoc for sys_spu_thread_receive_event's
 * four-word reply.) */
/* Capacity is NOT the hardware depth, deliberately.
 *
 * Hardware is four deep and back-pressures the writer: the PPU polls the
 * free-slot count and its store stalls until there is room. We cannot model
 * that half -- an MMIO store into the problem-state window is a plain memory
 * write on the host, already committed by the time the handler runs, so there
 * is no way to refuse it. Anything that does not fit is simply lost.
 *
 * Losing one word of a multi-word descriptor desynchronises the reader
 * permanently: it takes the words it did get, then waits for a word that has
 * already been and gone. The Orange Box sends CB.SPU bursts of two words and
 * of five -- one more than hardware depth -- and its worker reads a long
 * sequence across several call sites, so a single lost word strands it.
 *
 * So buffer generously and let the free-slot count keep advertising the
 * hardware depth (SPU_IN_MBOX_HW_DEPTH): a guest that polls sees the numbers it
 * expects, and a guest that does not poll still cannot lose data. */
#define SPU_CHANNEL_CAP      64
#define SPU_IN_MBOX_HW_DEPTH 4

typedef struct spu_channel {
    uint32_t value;   /* head: the value the next read returns */
    uint32_t count;   /* number of valid entries, 0..SPU_CHANNEL_CAP */
    uint32_t q[SPU_CHANNEL_CAP];
    uint32_t head;
    volatile long lock;  /* spu_channel_write/read: producer and consumer are different host threads */
} spu_channel;

/* One slot of the per-context DMA repeat-wedge guard (see spu_context).
 * Identity is the FULL transfer: EA64, LSA, size and command. */
typedef struct dma_rep_slot {
    uint64_t ea;        /* effective address, both halves */
    uint32_t lsa;       /* local store address */
    uint32_t size;      /* transfer size in bytes */
    uint32_t cmd;       /* MFC command opcode */
    uint32_t rep;       /* repeats while this tuple stays resident */
} dma_rep_slot;
/* ---------------------------------------------------------------------------
 * SPU execution context
 * -----------------------------------------------------------------------*/
typedef struct spu_context {
    /* 128 general-purpose 128-bit registers */
    SPU_ALIGN16 u128 gpr[128];

    /* 256 KB local store, 16-byte aligned, addressed through `ls`.
     *
     * Indirect because a RAW SPU's local store is not private: lv2 maps it into
     * the process at 0xE0000000 + n*0x100000, and the PPU writes the SPU's code
     * and its command buffers there WHILE IT RUNS (runtime/spu/spu_raw.c). Such
     * a context points `ls` straight at guest memory; every other context points
     * it at ls_store, so no other path changes -- ctx->ls[i], &ctx->ls[i] and
     * ctx->ls + n all still compile and mean the same thing.
     *
     * A context memset without spu_context_init would leave this NULL.
     * spurs_policy.c memsets and calls the init immediately after; keep it so. */
    SPU_ALIGN16 uint8_t ls_store[SPU_LS_SIZE];
    uint8_t* ls;

    /* Program counter (local store address, 0-0x3FFFF) */
    uint32_t pc;

    /* SPU status (running, stopped, etc.) */
    uint32_t status;
    #define SPU_STATUS_STOPPED      0x0
    #define SPU_STATUS_RUNNING      0x1
    #define SPU_STATUS_STOPPED_BY_STOP  0x2
    #define SPU_STATUS_STOPPED_BY_HALT  0x4
    #define SPU_STATUS_WAITING_CHANNEL  0x8

    /* 14-bit signal code of the most recent `stop`/`stopd`. SPURS leaf tasks
     * invoke kernel syscalls via `stop <code>` (CELL_SPURS_TASK_SYSCALL_EXIT=0,
     * YIELD=1, WAIT_SIGNAL=2, POLL=3, RECV_WKL_FLAG=4; |0x10 = the v2 form), so
     * the taskset-PM emulation must read the code, not just halt. */
    uint32_t stop_code;
    uint32_t task_exit_requested; /* Set only by the real task EXIT syscall. */
    #define SPU_STATUS_SINGLE_STEP  0x10

    /* SPU thread identification */
    uint32_t spu_id;
    uint32_t spu_group_id;

    /* Active recompiled image for per-context indirect-branch dispatch. SPURS
     * loads kernel/policy/job into overlapping LS addresses at different times,
     * so spu_indirect_branch resolves pc within the image currently selected
     * here. 0 = match any image (back-compat for single-image contexts). */
    int image_id;

    /* When set, a rchcnt(SPU_RdInMbox) that finds the inbound mailbox EMPTY halts
     * the SPU (spu_halt longjmp) instead of returning 0. Lets a persistent-worker
     * SPU (e.g. the Rubber Ducky AsyncCopy raw SPU) run SYNCHRONOUSLY: it does its
     * full init + ready-mailbox handshake, then parks the first time it idle-waits
     * for a PPU command -- no async host thread racing the PPU. */
    int park_on_empty_inmbox;

    /* Decrementer: a free-running down counter, ticking at the PS3 timebase.
     * SPU_WrDec latches the reload value here and stamps dec_base_ns; SPU_RdDec
     * derives the live value from the host clock. Storing only the written
     * value (and returning it unchanged) makes every timed wait immortal --
     * see SPU_RdDec in spu_channels.c. */
    uint32_t decrementer;
    uint64_t dec_base_ns;

    /* SRR0 - Save/Restore Register (exception return address) */
    uint32_t srr0;

    /* Event status / mask */
    uint32_t event_status;
    uint32_t event_mask;

    /* Channels */
    spu_channel ch_out_mbox;        /* SPU -> PPU outbound mailbox */
    spu_channel ch_in_mbox;         /* PPU -> SPU inbound mailbox */
    /* sys_spu_thread_receive_event (stop 0x110) replies with FOUR values --
     * {CELL_OK, data1, data2, data3} -- and the worker reads them back with
     * four rdch SPU_RdInMbox. spu_channel holds one, so queue the reply here
     * and let the in-mailbox read drain it first. */
    uint32_t rcv_evt[4];
    int      rcv_evt_n;             /* remaining unread reply words */
    int      rcv_evt_i;
    spu_channel ch_out_intr_mbox;   /* SPU -> PPU interrupt mailbox */
    spu_channel ch_sig_notify[2];   /* Signal notification 1 & 2 */

    /* MFC command staging registers (written via channels before issuing cmd) */
    uint32_t mfc_lsa;
    uint32_t mfc_eah;
    uint32_t mfc_eal;
    uint32_t mfc_size;
    uint32_t mfc_tag;

    /* MFC tag completion mask and status */
    uint32_t mfc_tag_mask;
    uint32_t mfc_tag_status;

    /* Repeat-wedge guard slots (mfc_submit, spu_dma.h): two-slot LRU of this
     * context's most recent DMA transfers. Was function-local statics there --
     * one pair per translation unit shared by every SPU compiling it in, so
     * one context's repeated transfer could halt a DIFFERENT SPU, and another
     * context's traffic reset the poll count. The count belongs to one run:
     * spu_run_with_halt clears both slots at its start, because the context of
     * a policy module lives for many runs. A zeroed slot matches only a zero
     * transfer, which counts as a fresh tuple (rep 0 -> 1), never a spurious
     * halt. */
    dma_rep_slot dma_rep[2];

    /* Atomic reservation state (GETLLAR/PUTLLC lock-line semantics). Multiple
     * SPU kernel threads share a lock-free queue in main memory; PUTLLC must
     * FAIL if the reserved 128-byte line changed since GETLLAR, or concurrent
     * claims corrupt the queue. */
    uint32_t resv_ea;          /* reserved 128-byte line EA, aligned (0 = none) */
    int      resv_valid;
    uint32_t atomic_stat;      /* last atomic op result -> MFC_RdAtomicStat */
    uint64_t dbg_getllar;      /* SPU_PUTLLC_WHY: GETLLARs issued      */
    uint8_t  resv_line[128];   /* snapshot of the line at GETLLAR time */

    /* SPURS policy-module run mode (spurs_policy.c): nonzero while a lifted
     * policy module runs under the HLE'd kernel handoff. spu_indirect_branch
     * intercepts branches to the two reserved kernel-service addresses below
     * only when this is set. */
    int policy_mode;
    /* LS base the image is loaded at. SPURS loads a policy module at
     * LS 0xA00, but its lift labels are image-relative; guest-visible
     * ABSOLUTE targets (irq vector at LS 0, srr0, kernel-context function
     * pointers) are LS-space and must retry the lookup at pc - img_ls_base.
     * 0 = image at LS 0 (the common case; no retry). */
    uint32_t img_ls_base;
    /* Native policy pass (SPU_NATIVE_POLICY_PASS=1): exclusive end of the
     * image window in LS. The module load sets it only when the loaded
     * window hashes to the registered key of image_id; 0 keeps the policy
     * text interpreted outside the resident owners and the services. */
    uint32_t pm_pass_end;
    /* Kernel-home pass (SPU_PM_HOME_PASS=1): FNV-1a-64 of the first
     * SPU_PM_HOME_PASS_SPAN bytes of the image window, set by the module
     * load; 0 keeps the entry and the interrupt glue interpreted. */
    uint64_t pm_home_hash;
    /* Interpreter iret-bail idle detection: a policy module that returns to
     * its enable-interrupts idle loop (branch-to-self waiting for the next
     * SPU event) re-bails at the same pc forever. Count consecutive bails
     * per pc; past the threshold with no events pending the run yields to
     * the host scheduler (the real SPU sleeps; the next kick re-arms it). */
    uint32_t iret_idle_pc, iret_idle_count;

    /* Resident code-overlay image id (0 = none). FMOD's mixer swaps per-DSP
     * plugin code in and out of ONE LS scratch region (e.g. the Compressor
     * streams over the Fader plugin's slot), so one static per-image function
     * registry cannot hold both: their lifted addresses overlap. The MFC GET
     * path recognizes a registered overlay's source EA and records which
     * overlay is now resident; dispatch retries a missed lookup against it. */
    int resident_ovl;
    /* Independently streamed code buffers can coexist with the policy overlay.
     * Each mapping records which translated image owns that local-store span. */
    struct {
        uint32_t lsa, size, source_ea;
        int image_id;
        /* Offset to SUBTRACT from a staged pc to reach the owning lift's
         * address space: staged_lsa - lift_base. 0 = the owning image's lift
         * registers these LS addresses directly (overlay streamed over its
         * own range, or a C0DEC0DE job image lifted at its declared link
         * base and staged right there -- MS1's WWS jobmods at 0x4000).
         * lsa = module-relative lift staged at a foreign base (legacy base-0
         * jobmod lifts under the img-200 PM's LS 0x4000 staging). */
        uint32_t rel;
    } resident_code[4];
    /* Incremental FNV-1a-64 over a contiguous burst of policy-mode staging
     * GETs (see spu_overlay_note_get): matched against the workload registry
     * to learn which jobmod image owns the staged span. */
    uint32_t stage_lo, stage_hashed;
    /* EA of the FIRST GET of the current burst, recorded at burst reset.
     * The transfer that lands module byte 0 reads the module's own EA --
     * the only reliable source anchor under DMA-list scatter staging. */
    uint32_t stage_ea0;
    uint64_t stage_fnv;
    /* SPU_JOBMOD_HEADER_FNV=1: a burst whose first transfer is a C0DEC0DE
     * job image linked at its staging address is also identified by its
     * declared image minus the 0x20-byte trailer (stage_hdr_span bytes),
     * independent of any load padding after it. 0 span = not tracked. */
    uint32_t stage_hdr_span, stage_hdr_len;
    uint64_t stage_hdr_fnv;
    /* Un-lifted span currently being interpreted (SPU_INTERP_UNLIFTED): while
     * set, the interpreter must not "rejoin" a lift inside the range. A module
     * the title stages at runtime (MS1's flashATRAC codec at LS 0x33880)
     * shares addresses with the base image's own registry entries, and those
     * are the wrong bytes now. Cleared when the interpreter returns. */
    uint32_t interp_span_lo, interp_span_hi;
    /* Original callable link survives interpreter scheduler/IRQ yields. */
    uint32_t interp_return_pc;
    /* Round 28 walk-in completion guard (SPU_PM_RETIRE_GUARD): a jobmod the
     * PM launches by walking into its staged span can be cut off mid-run --
     * spu_run_with_halt restarts the PM at its entry every pass, and the
     * state machine's per-slot prep (0x2EF0 class) wipes the launch/input
     * tables (0xEB0/0x11B0) the module still reads. wi_state: 0 = not in a
     * staged span, 1 = inside one, 2 = was inside, pc has since left. Set on
     * span entry; cleared (to 2) when pc leaves the span toward PM code. */
    int      wi_state;
    int      wi_img;
    uint32_t wi_span_lo, wi_span_hi;
    /* Round 34 (SPU_PM_YIELD_RESUME): when a walk-in module ends its pass
     * by STOP inside the span, the natural continuation is the bisl LINK
     * (the PM site that launched it, e.g. 0x3068) -- on HW the module's
     * return lands there and the retire->rebuild->launch window completes.
     * wi_resume_link is captured at walk-in ENTER as prev-pc+4 (the bisl);
     * wi_link_pending is set at the module STOP; the next pass resumes at
     * the link instead of re-executing the stopd. Cleared at kernel
     * handoff. pm_win_touched: this pass executed inside [0x2EF0,0x3078]
     * (probe flag for designed-exit class logging). */
    uint32_t wi_resume_link;
    int      wi_link_pending;
    uint32_t wi_prev_pc;
    int      pm_win_touched;
    /* Round 33 critical-window resume (SPU_PM_FLOW_RESUME): 1 = the last
     * interp pass ended at a DESIGNED cooperative yield (kernel handoff at
     * the exit/select vectors, idle-bail park, or a genuine stop), so the
     * next pass restarts at the PM entry as before. 0 = the pass was cut
     * somewhere else (drain emptied mid-flow, recoverable bail, budget
     * ceiling) -- the next pass must CONTINUE from ctx->pc, because on HW
     * the retire->rebuild->launch window (0x2EF0..0x3074) runs without
     * interruption and the restart stranded it half-updated (bg_289:
     * 12A0=0/12C0 parked/12D0=-1 with live bit-30 0xEB0 entries). */
    int      pm_designed;

    /* Resident SPURS-taskset TASK image id (0 = none) retires the id-0 wildcard
     * for co-resident tasks. A taskset may hold several tasks that all lift at the
     * SAME LS base (the shared task-code region at LS 0x3000+), so an LS address
     * alone cannot say which one owns it. Outside the region it is cleared;
     * on entry/resume it is resolved from the resident policy's TaskInfo ELF
     * registration, or the legacy entry map if no ELF metadata is available.
     * This also handles returns to internal PCs after scheduler calls. */
    int      resident_task;

    /* --- SPU_DRAIN trampoline execution model (faithful-adopt, canersaka) ---
     * host_depth counts live lifted call frames (matched brsl/bisl). SPU_RET
     * (`bi $r0`) does a host `return` while host_depth>0 (the caller's frame is
     * live); at 0 it dispatches to the link register instead (a cross-context
     * task resume / restack unwind killed the frame). module_img_a00 is the
     * persistent workload-module image adopted at LS 0xA00, re-applied at
     * dispatch after a call-bracket image restore. */
    uint32_t host_depth;

    /* Trampoline steps taken since this context started running. Only needed
     * to tell a job's INITIAL entry at LS 0 from a later return to LS 0, which
     * means something quite different (see spu_task_launch_check). */
    uint32_t steps;
    int      module_img_a00;

    /* SPU lockstep gate (spu_lockstep.c; env SPU_LOCKSTEP, default off).
     * quantum_ctr counts tick sites toward a token handoff; release_tb stamps
     * the guest-timebase moment this ctx last released the token. dec_start_tb
     * is the lockstep decrementer-freeze anchor (written only while armed). */
    uint64_t lockstep_quantum_ctr;
    uint64_t lockstep_release_tb;
    uint64_t dec_start_tb;

    /* Channel-stall contract (spu_channels.c): a blocking spu_rdch on an empty
     * RdInMbox/RdSigNotify/RdEventStat parks the SPU host thread on this per-SPU
     * CV until a producer (mailbox/signal write, event raise) calls spu_ch_wake.
     * Storage for a Win32 CONDITION_VARIABLE + SRWLOCK -- each is pointer-sized
     * and zero-init is the valid initial value (CONDITION_VARIABLE_INIT /
     * SRWLOCK_INIT == {0}), so spu_context_init's memset is enough. Kept as
     * void* to avoid pulling <windows.h> into this widely-included header;
     * spu_channels.c casts to the real types. */
    void* ch_wait_cv;
    void* ch_wait_lock;

    /* --- SPU interrupt facility (faithful; WWS jobmanager depends on it) ---
     * The bi-family E/D bits (bie/bid, irete/iretd...) toggle int_enable; while
     * enabled, a pending (event_status & event_mask) vectors execution to LS 0
     * at the next trampoline transfer (SPU_DRAIN hook -> spu_take_interrupt):
     * srr0 <- interrupted pc, int_enable <- 0, pc <- target of the guest-planted
     * branch instruction AT LS 0 (pm_wwsjob's entry writes `bra 0xA2C` there).
     * The handler returns via iret (pc <- srr0). If an excursion strands the
     * lane on unrecoverable bytes (zero words in virgin LS, runtime-built
     * stub pages), spu_pm_recoverable_bail replays the same return: restore
     * irq_gpr, resume at srr0 -- a lane must never die on data words. */
    uint32_t int_enable;
    /* The host frame that took the pending interrupt (spu_drain_call's loop),
     * innermost first. The WWS handler leaves through a routine it assembles
     * at the top of local store, from wherever its state machine happens to
     * be -- several lifted calls deep -- so the iret rarely returns to the
     * frame that entered the handler. When the iret's register restore fires
     * deeper than the taking frame, execution unwinds to that frame and goes
     * on at srr0 from there; the handler's host frames hold nothing the guest
     * still needs. Without it the interrupted code resumed INSIDE the
     * handler's frames and its return address then missed every drain on the
     * way up (drain-mismatch return_pc=0xA90 pc=0x2D28, once per job). */
    void*    irq_frame;

    /* Parked DMA-list commands (stall-and-notify), keyed PER TAG GROUP. A
     * GETL/PUTL that transfers a list element with the stall-and-notify bit
     * (bit 31 of word0) set raises SPU event 0x2 (SPU_EVENT_SN) and parks the
     * remainder here; MFC_WrListStallAck for the tag resumes it.
     *
     * The WWS job manager pipelines Load/Run/Store stages, each issuing its own
     * barriered-null-list interrupt on a DISTINCT tag (readCommands=0,
     * writeShareableBuffers=3, writeAllShareableBuffers=5, writeJobBuffers=6 --
     * see jobmanagerdmatags.h), so multiple stalls can be outstanding at once.
     * A single-slot park dropped all but the last -> a pipeline stage's
     * completion interrupt was lost -> the job ring deadlocked. Hardware (and
     * RPCS3) accumulate: ch_stall_stat ORs (1<<tag) per stall; rdch returns the
     * accumulated mask then clears it; ch_stall_mask tracks parked tags and is
     * cleared per-tag by WrListStallAck. Modelled here as per-tag arrays. */
    uint32_t list_stall_mask;             /* bit t set = tag t has a parked list */
    uint32_t list_stall_stat;             /* readable notify mask (rdch clears) */
    uint32_t list_stall_elem_lsa[32];     /* LS addr of NEXT element, per tag */
    uint32_t list_stall_remaining[32];    /* elements left after stall, per tag */
    uint32_t list_stall_dest_lsa[32];     /* accumulated destination LSA, per tag */
    uint64_t list_stall_ea_base[32];      /* ea base (hi32 carries), per tag */
    uint32_t list_stall_cmd[32];          /* base (non-list) MFC command, per tag */

    /* Register file saved when an interrupt is taken, restored at its iret
     * (spu_drain.c). Per context: it used to be an 8-slot global table claimed
     * without a lock, and two SPU threads taking interrupts at once could take
     * the same slot -- one lost its save and returned from the handler with
     * the handler's registers. */
    int      irq_saved;
    uint32_t irq_resume_pc;
    u128     irq_gpr[128];

    /* Return pc of the innermost spu_drain_call (0 = none). The interpreter
     * rejoins there: a return point sits mid-function, so it is no lifted
     * entry, and without this the interpreter ran a job's return straight on
     * through the caller's code until the next lifted entry -- GH3's job
     * manager then ran its buffer loop a second time on the job's registers
     * and died in its own assert (the song-freeze). */
    uint32_t drain_ret_pc; /* 0: none; SPU_LS_SIZE: a live return to LS 0 */

    /* Host-visible contexts use ordinary DMA before execution starts. */
    uint32_t ipm_ls_exposed;
    /* In-place merge: the image the eligibility flag was read for (0 = none)
     * and whether that image is in SPU_INPLACE_MERGE_IMAGES. */
    int ipm_image;
    int ipm_image_ok;
} spu_context;

/* Reserved LS addresses (inside the kernel area, below the 0xA00 policy-module
 * base) that the HLE kernel plants as exitToKernelAddr / selectWorkloadAddr in
 * the SpursKernelContext. A policy module branching to them is performing a
 * kernel service; spu_indirect_branch intercepts (policy_mode only). */
#define SPURS_PM_EXIT_TO_KERNEL_LS   0x9C0u
#define SPURS_PM_SELECT_WORKLOAD_LS  0x9D0u

/* The taskset policy module's syscall trampoline. Both the full resolver
 * (spu_channels.c) and the musttail fast path (spu_dispatch_mt.c) must treat a
 * branch here as special, so the address lives here rather than being #defined
 * twice -- it was, and the second copy carried a "mirrors the other one"
 * comment, which is a drift bug waiting for someone to change one of them. */
#define SPURS_TASKSET_PM_SYSCALL_LS  0xA70u

/* Image whose dispatch must always reach the full resolver: the CRI audio
 * image needs the resolver's r4 fixup, which the fast path cannot do without
 * becoming the resolver. Named here for the same reason as the address above.
 * ponytail: still a per-title magic id -- the durable fix is residency-aware
 * dispatch (issue #59), which subsumes this. */
#define SPU_RESOLVER_ONLY_IMAGE_ID   23

/* ---------------------------------------------------------------------------
 * Initialization
 * -----------------------------------------------------------------------*/
/* Release private DMA state only when the execution owner has stopped using
 * the context. Pair with spu_coh_unregister before a reset or destruction. */
void spu_mfc_release(spu_context* ctx);
/* Retire stopped owners on an abandoned host stack without reading ctx. */
void spu_mfc_forget_range(uintptr_t lo, uintptr_t hi);

static inline void spu_context_init(spu_context* ctx, uint32_t spu_id)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->spu_id = spu_id;
    ctx->ls     = ctx->ls_store;   /* a raw SPU repoints this at guest memory */
    /* Fresh context counts as "designed" so the FIRST pass takes the entry
     * reset; only a mid-flow cut leaves it 0. */
    ctx->pm_designed = 1;
    ctx->status = SPU_STATUS_STOPPED;
}

/* ---------------------------------------------------------------------------
 * Local store access helpers
 * -----------------------------------------------------------------------*/
static inline uint8_t* spu_ls_ptr(spu_context* ctx, uint32_t lsa)
{
    return &ctx->ls[lsa & SPU_LS_MASK];
}

static inline uint32_t spu_ls_read32(const spu_context* ctx, uint32_t lsa)
{
    lsa &= SPU_LS_MASK;
    const uint8_t* p = &ctx->ls[lsa];
    /* SPU local store is big-endian */
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}

static inline void spu_ls_write32(spu_context* ctx, uint32_t lsa, uint32_t val)
{
    lsa &= SPU_LS_MASK;
    uint8_t* p = &ctx->ls[lsa];
    p[0] = (uint8_t)(val >> 24);
    p[1] = (uint8_t)(val >> 16);
    p[2] = (uint8_t)(val >> 8);
    p[3] = (uint8_t)(val);
}

/* Local-store quadword access.
 *
 * LS bytes are big-endian (the SPU's native order); registers in our
 * model are stored in native (little-endian on x86) order so that
 * `_u32[i]` directly gives lane i's value and `spu_preferred_u32(r)`
 * == `r._u32[0]`. The byte-swap below converts between the two on
 * every quadword load/store, mirroring what `spu_ls_read32` already
 * does explicitly. Doing the swap here (rather than in every channel
 * extractor) keeps the per-word `_u32[i]` semantics that the lifter
 * helpers in `spu_helpers.h` were written against. */
/* The 128-bit LS accessors are THE hot primitive of lifted SPU execution
 * (every load/store in a Bink movie frame's ~millions of lifted instructions
 * runs through here). On x86 the whole BE<->LE quadword swizzle is one
 * SSSE3 byte-shuffle instead of 16 scalar byte ops -- measured against the
 * scalar path with the same per-lane _u32 semantics. */
#if defined(_MSC_VER)
#include <stdlib.h>
#define SPU_BSWAP32(x) _byteswap_ulong(x)
#define SPU_LS_FAST 1
#elif defined(__GNUC__) || defined(__clang__)
#define SPU_BSWAP32(x) __builtin_bswap32(x)
#define SPU_LS_FAST 1
#endif

/* A unit that the compiler builds with SSSE3 enabled swaps a quadword of the
 * local store with one byte shuffle. The build switch SPU_SIMD selects it.
 * Without it, the form above serves. */
#if defined(SPU_SIMD) && SPU_SIMD && defined(__SSSE3__)
#include <tmmintrin.h>
#define SPU_LS_SSSE3 1
#else
#define SPU_LS_SSSE3 0
#endif

/* One gate for the probes of spu_ls_read128 and spu_ls_write128. Inlined, the
 * probes kept every LS load a real call (~10% of GH3's FMOD mixer task).
 *
 * g_spu_ls_gate is -1 until the first accessor call reads the environment.
 * Then each set bit is one armed probe, and 0 means that no probe is armed:
 * one load and one predicted branch per call, like g_spu_ls_watch_n. An
 * armed probe runs out of line with its old code. A probe that only a
 * context class arms ([wws-res], [wws-code], [pm-fill]) also needs
 * SPU_LANE_TRACE, so that a default run does not test the context class
 * at all. */

/* SPU_LANE_TRACE: the diagnostic lines of the SPU lane hot paths. Default
 * off. One cached read of the environment for the process. A value that is
 * not empty and not 0 is on. Lines behind it: [pm-fetch], [spurs-pm] poll,
 * [pm-fill], [modspan-w], [spurs-pm] DMA, [taskset] built, the [spu_workload]
 * dispatch HIT and async RETURNED lines, and [WAIT] semaphore_wait. Error
 * lines, halts and [pm-end] lines do not use it. */

/* The diagnostic gates the inline helpers below read. Defined here rather than
 * in spu_channels.c, as one merged definition per program (selectany / weak),
 * so every target that includes this header links whether or not it builds
 * spu_channels.c -- the SPU unit tests and sync_stress do not. */
#if defined(_MSC_VER)
#  define SPU_GATE __declspec(selectany)
#else
#  define SPU_GATE __attribute__((weak))
#endif
#define SPU_LS_GATE_LOWREAD 1   /* SPU_LS_LOWREAD: [spu-lowread]         */
#define SPU_LS_GATE_SMC     2   /* SPU_SMC_WATCH: [spu-SMC]              */
#define SPU_LS_GATE_TRACE   4   /* SPU_LANE_TRACE: [wws-res], [wws-code], [pm-fill] */
#define SPU_LS_GATE_WATCH   8   /* SPU_LS_WATCH: [spu-watch]             */
SPU_GATE int g_spu_ls_gate    = -1;  /* the probe gate of the two accessors */
SPU_GATE int g_spu_lane_trace = -1;  /* SPU_LANE_TRACE, then 0/1 */
SPU_GATE int g_spu_ls_probe   = -1;  /* spu_ls_read_probe (SPU_LS_LOWREAD)      */
SPU_GATE int g_spu_smc_watch  = -1;  /* spu_ls_write_probe_smc (SPU_SMC_WATCH)  */
SPU_GATE int g_wws_code_probe = 0;   /* WWS code-buffer resolution, capped      */
SPU_GATE int g_wws_read_probe = 0;
static SPU_NOINLINE_COLD int spu_lane_trace_init(void)
{
    const char* e = getenv("SPU_LANE_TRACE");
    g_spu_lane_trace = (e && *e && strcmp(e, "0")) ? 1 : 0;
    return g_spu_lane_trace;
}
static inline int spu_lane_trace(void) {
    return __builtin_expect(g_spu_lane_trace >= 0, 1) ? g_spu_lane_trace : spu_lane_trace_init();
}
/* Compile-time gate for the local-store diagnostic probes in spu_ls_read128
 * and spu_ls_write128 (upstream PR #841). Defaults to 1 so runtime code,
 * interpreter, and observer builds keep every probe intact. Lifted SPU
 * translation units set -DSPU_LS_PROBES=0 to remove the g_spu_ls_gate check
 * on every quadword load/store while retaining the M42 PM commit bridge. */
#ifndef SPU_LS_PROBES
#define SPU_LS_PROBES 1
#endif
#if SPU_LS_PROBES
static SPU_NOINLINE_COLD void spu_ls_gate_init(void)
{
    const char* watch = getenv("SPU_LS_WATCH");
    g_spu_ls_probe  = getenv("SPU_LS_LOWREAD") ? 1 : 0;
    g_spu_smc_watch = getenv("SPU_SMC_WATCH") ? 1 : 0;
    g_spu_ls_gate = (g_spu_ls_probe ? SPU_LS_GATE_LOWREAD : 0)
                  | (g_spu_smc_watch ? SPU_LS_GATE_SMC : 0)
                  | (spu_lane_trace() ? SPU_LS_GATE_TRACE : 0)
                  | (watch ? SPU_LS_GATE_WATCH : 0);
    /* The armed path reaches spu_ls_watch_slow, which makes the owner of the
     * list (spu_ls_watch_list) read SPU_LS_WATCH. With the variable not set,
     * no path of the accessors reaches it any more, and the admission tests
     * of the interpreter and of native jobs read 0 as "no watch": publish
     * the empty list here, as that first use would have. */
    if (!watch && g_spu_ls_watch_n < 0) g_spu_ls_watch_n = 0;
}
#endif
/* Host byte i of a quadword of the local store is SPU byte i ^ 3. The same
 * control vector swaps a load and a store. */
#if SPU_LS_SSSE3
SPU_ALWAYS_INLINE __m128i spu__ls_swap(void) {
    static const SPU_ALIGN16 unsigned char mask[16] = {
        3, 2, 1, 0, 7, 6, 5, 4, 11, 10, 9, 8, 15, 14, 13, 12};
    return _mm_load_si128((const __m128i*)mask);
}
#endif
SPU_ALWAYS_INLINE u128 spu_ls_load16(const uint8_t* p)
{
    u128 v;
#if SPU_LS_SSSE3
    _mm_storeu_si128((__m128i*)v._u8, _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)p), spu__ls_swap()));
#elif SPU_LS_FAST
    uint32_t w0, w1, w2, w3;
    memcpy(&w0, p,      4); memcpy(&w1, p + 4,  4);
    memcpy(&w2, p + 8,  4); memcpy(&w3, p + 12, 4);
    v._u32[0] = SPU_BSWAP32(w0); v._u32[1] = SPU_BSWAP32(w1);
    v._u32[2] = SPU_BSWAP32(w2); v._u32[3] = SPU_BSWAP32(w3);
#else
    for (int i = 0; i < 4; i++) {
        v._u32[i] = ((uint32_t)p[i*4]     << 24) |
                    ((uint32_t)p[i*4 + 1] << 16) |
                    ((uint32_t)p[i*4 + 2] <<  8) |
                    (uint32_t)p[i*4 + 3];
    }
#endif
    return v;
}
#if SPU_LS_PROBES
/* The armed path of spu_ls_read128: the probes, then the load and the watch. */
static SPU_NOINLINE_COLD u128 spu_ls_read_probes(const spu_context* ctx, uint32_t lsa)
{
    if (g_spu_ls_gate < 0) spu_ls_gate_init();
    /* Both probes use the RAW lsa, before the 16-byte alignment masking. */
    /* SPU_LS_LOWREAD=1: a job that reads its OWN first bytes as data is
     * dereferencing a null base -- the job binary loads at LS 0, so [NULL+off]
     * returns its own instruction words. Report each distinct low address once,
     * with the pc, to find which pointer was never filled in. */
    if (g_spu_ls_gate & SPU_LS_GATE_LOWREAD) {
        if (lsa < 0x200u && ctx->image_id > 0 && !ctx->policy_mode) {
            static uint32_t seen[24]; static int n = 0; int known = 0;
            uint32_t key = (uint32_t)ctx->image_id << 24 | (lsa & 0x1F0);
            for (int i = 0; i < n; i++) if (seen[i] == key) { known = 1; break; }
            if (!known && n < 24) {
                seen[n++] = key;
                fprintf(stderr, "[spu-lowread] img=%d read LS 0x%03X at pc=0x%05X "
                        "ctx=%p r1=0x%05X r2=0x%08X r3=0x%08X r4=0x%08X\n",
                        ctx->image_id, lsa, (uint32_t)ctx->pc & SPU_LS_MASK,
                        (const void*)ctx,                      ctx->gpr[1]._u32[0], ctx->gpr[2]._u32[0],
                        ctx->gpr[3]._u32[0], ctx->gpr[4]._u32[0]);
                fflush(stderr);
            }
        }
    }
    /* WWS buffer-resolution probe: GetLogicalBuffer reads bufferSetArray at
     * 0xDF0 + (jobNum<<6) + (logBufSet<<2), so the raw address encodes both.
     * Log them (capped) to see which set each command -- especially RunJob --
     * resolves to. */
    if (g_spu_ls_gate & SPU_LS_GATE_TRACE) {
        if (ctx->image_id == 2 && ctx->policy_mode && lsa >= 0xDF0 && lsa < 0xEB0) {
            extern int g_wws_read_probe;
            if (g_wws_read_probe < 48) {
                g_wws_read_probe++;
                uint32_t off = lsa - 0xDF0;
                fprintf(stderr, "[wws-res] bufferSetArray read jobNum=%u logBufSet=%u off=0x%X\n",
                        off >> 6, (off >> 2) & 0xF, off);
            }
        }
    }
    lsa &= SPU_LS_MASK & ~0xFu;
    const uint8_t* p = &ctx->ls[lsa];
    u128 v = spu_ls_load16(p);
    if (g_spu_ls_gate & SPU_LS_GATE_WATCH)
        spu_ls_watch_hit2(lsa, 0, p, (uint32_t)ctx->pc & SPU_LS_MASK,
                          ctx->gpr[0]._u32[0] & SPU_LS_MASK);
    return v;
}
#endif

SPU_ALWAYS_INLINE u128 spu_ls_read128(const spu_context* ctx, uint32_t lsa)
{
#if SPU_LS_PROBES
    if (__builtin_expect(g_spu_ls_gate != 0, 0))
        return spu_ls_read_probes(ctx, lsa);
#endif
    return spu_ls_load16(&ctx->ls[lsa & SPU_LS_MASK & ~0xFu]);
}

#if SPU_LS_PROBES
/* WWS code-buffer probe: LBP's ChangeLoadToRunJob dispatches to LS[0x1320]
 * (= lsaJobCodeBuffer in LBP's layout) + entryOffset. When TecRunJob writes
 * that code-buffer LS address, dump the RunJob decision inputs so we can see
 * why it resolves to an empty buffer: the resolved address, the whole
 * bufferSetArray (0xDF0), and the live loadCommands (0xC00) whose RunJob
 * command (commandNum==5) names the code buffer set. */
static SPU_NOINLINE_COLD void spu_ls_write_probe_pre(spu_context* ctx, uint32_t lsa, u128 val)
{
    if (lsa == 0x1320 && ctx->image_id == 2 && ctx->policy_mode) {
        extern int g_wws_code_probe;   /* defined in spu_channels.c, capped */
        if (g_wws_code_probe < 6) {
            g_wws_code_probe++;
            uint32_t codeLsa = val._u32[0];
            #define _RD32(o) (((uint32_t)ctx->ls[o]<<24)|((uint32_t)ctx->ls[(o)+1]<<16)| \
                              ((uint32_t)ctx->ls[(o)+2]<<8)|ctx->ls[(o)+3])
            uint32_t loadJob = _RD32(0x12D0), nextLoad = _RD32(0x12C0), runJob = _RD32(0x12E0);
            /* GetLogicalBuffer keys the bufferSet on jobNum(=loadJobNum): row at
             * 0xDF0 + jobNum*64. Dump THAT row (and job0's) so we see which set
             * the code resolves from. codeLsa>>10 = the resolved page. */
            fprintf(stderr, "[wws-code] codeLS=0x%05X (page 0x%X) loadJobNum=0x%X nextLoad=0x%X runJobNum=0x%X\n",
                    codeLsa & 0x3FFFF, (codeLsa>>10)&0xFF, loadJob, nextLoad, runJob);
            uint32_t row = (loadJob <= 3) ? (0xDF0 + loadJob*64) : 0xDF0;
            const uint8_t* bs = &ctx->ls[row];
            fprintf(stderr, "  bufferSetArray[job=0x%X @0x%X]:", loadJob, row);
            for (int i = 0; i < 32; i += 4)
                fprintf(stderr, " %02X%02X%02X%02X", bs[i],bs[i+1],bs[i+2],bs[i+3]);
            const uint8_t* lc = &ctx->ls[0xC00];
            fprintf(stderr, "\n  loadCommands[0xC00]:");
            for (int i = 0; i < 0x80; i += 4)
                fprintf(stderr, " %02X%02X%02X%02X", lc[i],lc[i+1],lc[i+2],lc[i+3]);
            fprintf(stderr, "\n");
            #undef _RD32
        }
    }
}
/* SPU_SMC_WATCH, out of line: g_spu_smc_watch is -1 until read, then 0/1. */
extern int g_spu_smc_watch;
static SPU_NOINLINE_COLD void spu_ls_write_probe_smc(spu_context* ctx, uint32_t lsa, const uint8_t* p)
{
    /* SPU_SMC_WATCH=<img>: self-modification detector. Log any store whose
     * target LS line falls inside that image's CODE segment (the segment
     * bounds come from SPU_SMC_LO/HI, default the pm_wwsjob range 0xA00..
     * 0x3700). A hit proves the guest rewrites its own instructions -- which
     * a static recompiler cannot follow. */
    { static int s = -2; static uint32_t lo, hi, img;
      if (s == -2) { const char* e = getenv("SPU_SMC_WATCH");
        s = e ? atoi(e) : -1; img = (uint32_t)s;
        const char* l = getenv("SPU_SMC_LO"); lo = l ? (uint32_t)strtoul(l,0,0) : 0xA00;
        const char* h = getenv("SPU_SMC_HI"); hi = h ? (uint32_t)strtoul(h,0,0) : 0x3700; }
      if (s >= 0 && (uint32_t)ctx->image_id == img && lsa >= lo && lsa < hi) {
          static int _n = 0;
          if (_n++ < 48)
              fprintf(stderr, "[spu-SMC] img=%d WROTE CODE @0x%05X (pc=0x%05X) = %02X%02X%02X%02X\n",
                      ctx->image_id, lsa, (uint32_t)ctx->pc & SPU_LS_MASK,
                      p[0], p[1], p[2], p[3]);
      } }
}
#endif

/* Round 17 (see spu_channels.c): policy-context launch-window fill watch. */
void spu_pm_fill_note(spu_context* ctx, uint32_t lsa, const void* bytes16, const char* src);

SPU_ALWAYS_INLINE void spu_ls_store16(uint8_t* p, u128 val)
{
#if SPU_LS_SSSE3
    __m128i v; memcpy(&v, &val, 16);
    _mm_storeu_si128((__m128i*)p, _mm_shuffle_epi8(v, spu__ls_swap()));
#elif SPU_LS_FAST
    uint32_t w0 = SPU_BSWAP32(val._u32[0]), w1 = SPU_BSWAP32(val._u32[1]);
    uint32_t w2 = SPU_BSWAP32(val._u32[2]), w3 = SPU_BSWAP32(val._u32[3]);
    memcpy(p,      &w0, 4); memcpy(p + 4,  &w1, 4);
    memcpy(p + 8,  &w2, 4); memcpy(p + 12, &w3, 4);
#else
    for (int i = 0; i < 4; i++) {
        uint32_t w = val._u32[i];
        p[i*4]     = (uint8_t)(w >> 24);
        p[i*4 + 1] = (uint8_t)(w >> 16);
        p[i*4 + 2] = (uint8_t)(w >>  8);
        p[i*4 + 3] = (uint8_t)w;
    }
#endif
}
#if SPU_LS_PROBES
/* The armed path of spu_ls_write128: the probes before the store, the store,
 * then the watch and the probe after it. */
static SPU_NOINLINE_COLD void spu_ls_write_probes(spu_context* ctx, uint32_t lsa, u128 val, uint8_t* p)
{
    if (g_spu_ls_gate < 0) spu_ls_gate_init();
    if (g_spu_ls_gate & SPU_LS_GATE_TRACE) {
        if (lsa == 0x1320 && ctx->image_id == 2 && ctx->policy_mode)
            spu_ls_write_probe_pre(ctx, lsa, val);
        /* Round 17: launch-window fill watch -- every policy-context store into
         * LS [0xEB0,0x12B0) logs the stored quadword. spu_pm_fill_note is
         * declared above this helper; implemented in spu_channels.c. */
        if (ctx->policy_mode && lsa >= 0xEB0u && lsa < 0x12B0u)
            spu_pm_fill_note(ctx, lsa, &val, "store");
    }
    /* M14: claim-param watchpoint. The wwsjob PM's poller claims byte
     * (LS[0x1400]-3)&0xF of the spurs instance line; observed params equal
     * the wid (byte off by 3 from wklReadyCount1[wid]). LS[0x1400] is
     * written once per 0x2098 pass with func_00002998's return =
     * rotqbyi(LS[0x1D0],12) -> byte 0x1DC. This watchpoint names every
     * writer of 0x1400 and 0x1DC (image 200 lanes only) so the wrong-value
     * source is attributable: lifted fn (trampoline), pc, old/new bytes. */
    if (g_spu_ls_gate & SPU_LS_GATE_WATCH
        && ctx->image_id == 200 && (lsa == 0x1400 || lsa == 0x1D0 || lsa == 0x1DC)) {
        static int s_n = 0;
        if (s_n++ < 200) {
            fprintf(stderr, "[ls-watch] wr lsa=0x%03X pc=0x%05X "
                    "val=%08X.%08X.%08X.%08X (BE %02X%02X%02X%02X | %02X%02X%02X%02X)\n",
                    lsa, ctx->pc & SPU_LS_MASK,
                    val._u32[0], val._u32[1], val._u32[2], val._u32[3],
                    p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
            if (lsa == 0x1400)
                fprintf(stderr, "[ls-watch] ctx1D0=%02X%02X%02X%02X 1DC=%02X%02X%02X%02X "
                        "1E0=%02X%02X%02X%02X\n",
                        ctx->ls[0x1D0], ctx->ls[0x1D1], ctx->ls[0x1D2], ctx->ls[0x1D3],
                        ctx->ls[0x1DC], ctx->ls[0x1DD], ctx->ls[0x1DE], ctx->ls[0x1DF],
                        ctx->ls[0x1E0], ctx->ls[0x1E1], ctx->ls[0x1E2], ctx->ls[0x1E3]);
        }
    }
    spu_ls_store16(p, val);
    if (g_spu_ls_gate & SPU_LS_GATE_WATCH)
        spu_ls_watch_hit2(lsa, 1, p, (uint32_t)ctx->pc & SPU_LS_MASK,
                          ctx->gpr[0]._u32[0] & SPU_LS_MASK);
    if (g_spu_ls_gate & SPU_LS_GATE_SMC)
        spu_ls_write_probe_smc(ctx, lsa, p);
}
#endif

/* M42: PM store-commit completion bridge, kept out of line so spu_ls_write128
 * stays small enough to inline at every lifted SPU store site.
 *
 * On hardware the PM's store phase (commit setter, image 0x26D8) advances the
 * joblist consume state the PPU poster polls: popped u16 @joblist+0x12 and the
 * lane hwords @+0x14..+0x1E go from the kick-armed sentinels (0xFFFF) to the
 * consumed sequence numbers -- that conversion is what makes the poster's spin
 * block until the SPU has drained the batch (PpuConsumer decode). Our pipeline
 * commits in LS only, so the guest joblist stays armed with FF and the poster
 * hammer-loops. Bridge: when the commit setter writes a non-reset value to LS
 * 0x12F0, bump the consumed seq and write it (big-endian, like every other
 * guest word) into this context's own queue EA (LS 0x13F0, wid1's = the
 * joblist 0x40244380). The executor's 0x28A4 reset writes 0xFFFFFFFF and is
 * skipped. */
#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Wattributes"
#endif
static inline SPU_NOINLINE_COLD void spu_ls_write_pm_commit(spu_context* ctx, const uint8_t* p)
{
    uint32_t commit = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
                      ((uint32_t)p[2] << 8) | (uint32_t)p[3];
    if (commit != 0xFFFFFFFFu) {
        extern uint8_t* vm_base;
        uint32_t qea = ((uint32_t)ctx->ls[0x13F0] << 24) |
                       ((uint32_t)ctx->ls[0x13F1] << 16) |
                       ((uint32_t)ctx->ls[0x13F2] << 8) |
                       (uint32_t)ctx->ls[0x13F3];
        if (vm_base && qea > 0x10000u && qea < 0xF0000000u) {
            /* M48: the consumed count is the QUEUE's own state, not a
             * global counter -- five PM contexts round-robin the queues,
             * so a shared seq corrupted each joblist's popped past its
             * pushed count (popped=0x23 vs pushed=2), and AllocateJob,
             * which scans from popped, skipped the real entries at
             * +0x20 forever. Advance popped one claimed job at a time,
             * capped at the poster's pushed count, and mirror it into
             * the lanes so the poster's drain test completes. */
            uint8_t* q = vm_base + qea;
            /* Serialize the consume-state advance against every other
             * agent on that 128-byte guest line: PPU plain stores and
             * stwcx (VM_WRITE_COH / ppu_stwcx32), other PM lanes'
             * GETLLAR / PUTLLC, and DMA PUTs all hold the lock-line
             * lock around their guest writes. This bridge did not, and
             * two commits racing read the same popped, both wrote
             * cur+1, and one consumption silently vanished -- the
             * poster's drain test then never completes, the next batch
             * is never kicked, and the boot parks in the PM idle poll
             * loop (the m48 "live jobs unclaimed while pushed=2"
             * shape, but timing-gated: only fast boots interleaved).
             * Take the same lock and break peers' reservations, exactly
             * as the PUTLLC commit this bridge stands in for would.
             * No lockline holder ever reaches this hook: GETLLAR and
             * the DMA paths write local store with raw memcpy, only
             * the interpreter's stqd lands here. */
            extern void spu_lockline_lock(void);
            extern void spu_lockline_unlock(void);
            extern void spu_coh_notify_write(uint32_t);
            spu_lockline_lock();
            uint16_t pushed = ((uint16_t)q[0x10] << 8) | q[0x11];
            if (pushed != 0) {             /* 0: drained/re-armed, no job */
                uint16_t cur    = ((uint16_t)q[0x12] << 8) | q[0x13];
                if (cur == 0xFFFFu) cur = 0;      /* kick-armed sentinel */
                uint16_t seq = (uint16_t)(cur + 1);
                if (seq > pushed) seq = pushed;
                q[0x12] = (uint8_t)(seq >> 8); q[0x13] = (uint8_t)seq;  /* popped */
                for (unsigned o = 0x14; o < 0x20; o += 2) {            /* lanes */
                    q[o] = (uint8_t)(seq >> 8); q[o + 1] = (uint8_t)seq;
                }
                spu_coh_notify_write(qea);  /* peers' line snapshots are stale */
                { static int s_n = 0;
                  if (s_n++ < 24)
                    fprintf(stderr, "[pm-lane] commit=0x%08X seq=%u -> qEA=0x%08X "
                                    "lanes+0x14..0x1E\n", commit, seq, qea); }
            }
            spu_lockline_unlock();
        }
    }
}
#if defined(__GNUC__) && !defined(__clang__)
#  pragma GCC diagnostic pop
#endif

SPU_ALWAYS_INLINE void spu_ls_write128(spu_context* ctx, uint32_t lsa, u128 val)
{
    lsa &= SPU_LS_MASK & ~0xFu;
    uint8_t* p = &ctx->ls[lsa];
#if SPU_LS_PROBES
    if (__builtin_expect(g_spu_ls_gate != 0, 0))
        spu_ls_write_probes(ctx, lsa, val, p);
    else
#endif
        spu_ls_store16(p, val);
    if (__builtin_expect(lsa == 0x12F0u && ctx->policy_mode &&
                         ctx->image_id == 200, 0))
        spu_ls_write_pm_commit(ctx, p);
}

/* ---------------------------------------------------------------------------
 * Preferred slot extraction
 *
 * SPU instructions operate on the "preferred slot" of a 128-bit register,
 * which is the leftmost (highest-address in big-endian) element.
 * For word operations, preferred slot = element 0 of the _u32 array
 * (since our u128 stores big-endian element order).
 * -----------------------------------------------------------------------*/
static inline uint32_t spu_preferred_u32(const u128* reg)
{
    return reg->_u32[0];
}

static inline int32_t spu_preferred_s32(const u128* reg)
{
    return reg->_s32[0];
}

static inline float spu_preferred_f32(const u128* reg)
{
    return reg->_f32[0];
}

static inline uint64_t spu_preferred_u64(const u128* reg)
{
    return reg->_u64[0];
}

/* Create a register with a value splatted to the preferred word slot */
static inline u128 spu_make_preferred_u32(uint32_t val)
{
    u128 r;
    memset(&r, 0, sizeof(r));
    r._u32[0] = val;
    return r;
}

/* ---------------------------------------------------------------------------
 * Channel read/write helpers
 * -----------------------------------------------------------------------*/
/* `value` stays the head, and `count` the number of entries, so the many places
 * that read those two fields directly keep working unchanged.
 *
 * Write and read are serialised by a per-channel spinlock. A mailbox has its
 * producer and consumer on different host threads (PPU MMIO store vs the SPU's
 * rdch), and unlocked `count++` / `count--` lose updates: Tornado Outbreak's
 * raw SPU consumed one mailbox word while the PPU queued the next, count landed
 * on 0 with a word still queued, and the PPU waited forever for a reply to a
 * command the SPU never saw. The reader could also see the new count before
 * the new value. Plain reads of `count` elsewhere stay lock-free. */
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#define SPU_CH_LOCK(ch)   while (_InterlockedExchange(&(ch)->lock, 1)) _mm_pause()
#define SPU_CH_UNLOCK(ch) _InterlockedExchange(&(ch)->lock, 0)
#else
#define SPU_CH_LOCK(ch)   while (__atomic_exchange_n(&(ch)->lock, 1, __ATOMIC_ACQUIRE)) {}
#define SPU_CH_UNLOCK(ch) __atomic_store_n(&(ch)->lock, 0, __ATOMIC_RELEASE)
#endif

static inline void spu_channel_write(spu_channel* ch, uint32_t val)
{
    SPU_CH_LOCK(ch);
    if (ch->count >= SPU_CHANNEL_CAP) {
        /* Full. Hardware does not accept the write at all -- the sender polls
         * the free-slot count first -- so the NEW word is what is lost.
         *
         * Dropping the oldest instead silently REORDERS the queue, which is
         * worse than losing a word: a reader taking a fixed-length message off
         * the mailbox then gets a prefix of one message spliced to the tail of
         * the next, and every field after the splice is garbage that still
         * looks plausible. The Orange Box sends CB.SPU a five-word descriptor
         * from five consecutive call sites -- one more than the mailbox is
         * deep -- so it meets this on every send. */
        SPU_CH_UNLOCK(ch);
        return;
    }
    ch->q[(ch->head + ch->count) % SPU_CHANNEL_CAP] = val;
    ch->value = ch->q[ch->head];
    ch->count++;
    SPU_CH_UNLOCK(ch);
}

static inline uint32_t spu_channel_read(spu_channel* ch)
{
    SPU_CH_LOCK(ch);
    uint32_t val = ch->value;
    if (ch->count) {
        ch->head = (ch->head + 1u) % SPU_CHANNEL_CAP;
        if (ch->count > 1) ch->value = ch->q[ch->head];
        ch->count--;
    }
    SPU_CH_UNLOCK(ch);
    return val;
}

static inline int spu_channel_has_data(const spu_channel* ch)
{
    return ch->count > 0;
}

/* ---------------------------------------------------------------------------
 * SPU_DRAIN trampoline execution model (faithful-adopt, from canersaka's fork).
 *
 * Replaces the musttail SPU_TAILCALL chain: a cross-function transfer sets
 * ctx->pc + g_spu_trampoline_fn and RETURNS (unwinds the host stack); the
 * enclosing SPU_DRAIN loop re-enters. This keeps the host stack bounded and
 * gives ONE central per-transfer hook (lockstep tick, later flight recorder).
 * The lifter (tools/spu_lifter.py) emits: calls as a bracketed nested host call
 * + SPU_DRAIN; tail/indirect branches as trampoline-set + return; `bi $r0` as
 * SPU_RET. Hooks below are STUBS for now (spu_drain.c) -- lockstep/fltrec land
 * in later milestones.
 * -----------------------------------------------------------------------*/
#if defined(_MSC_VER)
#  define SPU_THREAD_LOCAL __declspec(thread)
#else
#  define SPU_THREAD_LOCAL __thread
#endif

/* Indirect-branch dispatcher (spu_channels.c): resolves ctx->pc to a lifted
 * function in the active image and runs it. Referenced by SPU_RET/SPU_DRAIN. */
void spu_indirect_branch(spu_context* ctx);

/* Pending cross-function transfer target; NULL when none. Thread-local: each
 * spu_context is pinned to one host thread for its lifetime. */
extern SPU_THREAD_LOCAL void (*g_spu_trampoline_fn)(spu_context*);

/* Ring of the last PCs this SPU thread executed, for the unlifted-branch
 * report. The dispatcher records indirect branches; SPU_DRAIN records every
 * trampoline hop, which is the one that actually precedes a bad branch. */
extern SPU_THREAD_LOCAL uint32_t g_spu_pch[8];
extern SPU_THREAD_LOCAL unsigned g_spu_pch_n;

/* Central per-transfer hooks (stubbed in spu_drain.c until their milestones). */
void yz_lockstep_tick(spu_context* ctx);             /* round-robin token gate */
void spu_task_launch_check(spu_context* ctx, void* fn); /* SPURS task-launch    */
/* Restore image_id after a call-bracket (adopt-on-serve); re-applies the
 * persistent LS-0xA00 workload module if one is set. */
void spu_img_restore(spu_context* ctx, int32_t saved_img);
/* Wake a host thread blocked in a channel wait (channel-stall milestone). */
void spu_ch_wake(spu_context* ctx);
/* Runaway lifted-call recursion guard. A lifted brsl/bisl nests a real host
 * call frame, so an SPU loop the lifter lowered as a CALL rather than a
 * transfer recurses until the host stack dies -- surfacing as a bare
 * STACKOVERFLOW backtrace of unsymbolised RVAs that says nothing about which
 * SPU code is looping. Report the SPU pc/image once and halt instead.
 * SPU_HOST_DEPTH_MAX overrides the limit. */
void spu_depth_guard(spu_context* ctx);
int  spu_tailret_enabled(void);
/* Take a pending SPU interrupt (spu_drain.c): srr0 <- ctx->pc, int_enable <- 0,
 * decode the guest-planted branch at LS 0 into ctx->pc, and return the
 * dispatcher to run instead of the interrupted transfer. Returns `tf`
 * unchanged (interrupt not taken) if LS 0 holds no branch instruction. */
void (*spu_take_interrupt(spu_context* ctx,
                          void (*tf)(spu_context*)))(spu_context*);

/* Drain a translated call up to its explicit architectural return PC. */
void spu_drain_call(spu_context* ctx, uint32_t return_pc);
/* SPU_PCHIST=1: bucket SPU execution by the GPU module's own symbols.
 *
 * SPU_VRAMPC showed 3.7M VRAM writes from Host2Local_Body and ZERO from
 * DrawRect/DrawEdge, i.e. the rasteriser never writes a pixel. That leaves two
 * possibilities -- the draw commands never arrive, or they arrive and main
 * never dispatches them -- and the difference is whether DrawRect/DrawEdge are
 * ENTERED at all. This counts entries rather than writes, one increment per
 * trampoline hop, which is the cheapest place that sees every transfer of
 * control.
 *
 * Extents from the .symtab embedded in ps1_netemu (firmware file offset
 * 0x171100), so they are exact rather than guessed. */
static inline void spu_pchist_tick(const spu_context* ctx)
{
    static int en = -1;
    if (en < 0) en = getenv("SPU_PCHIST") ? 1 : 0;
    if (!en) return;
    static unsigned long long b[8][8], n;
    const unsigned sp = (unsigned)(ctx->spu_id & 7u);
    const uint32_t pc = (uint32_t)ctx->pc & SPU_LS_MASK;
    const int k = pc < 0x00188u ? 0
                : pc < 0x00350u ? 1     /* BlockClear */
                : pc < 0x00758u ? 2     /* Host2Local_Body */
                : pc < 0x00928u ? 3     /* Host2Local */
                : pc < 0x010F8u ? 4     /* Local2Local */
                : pc < 0x051E8u ? 5     /* main */
                : pc < 0x08700u ? 6     /* DrawRect */
                : pc < 0x1493Cu ? 7     /* DrawEdge */
                : 0;
    b[sp][k]++;
    if ((++n % 4000000ull) == 0) {
        static const char* nm[8] = { "other", "BlockClear", "H2L_Body",
            "Host2Local", "Local2Local", "main", "DrawRect", "DrawEdge" };
        fprintf(stderr, "[pchist] %llu hops\n", n);
        for (unsigned q = 0; q < 8; q++) {
            int any = 0;
            for (int j = 0; j < 8; j++) if (b[q][j]) any = 1;
            if (!any) continue;
            fprintf(stderr, "   spu%u", q);
            for (int j = 0; j < 8; j++)
                if (b[q][j]) fprintf(stderr, " %s=%llu", nm[j], b[q][j]);
            fprintf(stderr, "\n");
        }
        fflush(stderr);
    }
}

/* Options of the SPURS task-launch check. spu_drain.c reads them one time per
 * process and stores them here for the admission word. 0 until then. */
#define SPU_LAUNCH_INIT       1   /* the options are read */
#define SPU_LAUNCH_EXITTRACE  2   /* SPU_EXITTRACE selects an image */
#define SPU_LAUNCH_NO_LS0_END 4   /* SPU_NO_LS0_END: no LS-0 job completion */
#define SPU_LAUNCH_STEPTRACE  8   /* SPU_STEPTRACE selects an image */
#define SPU_LAUNCH_JOBDRAIN  16   /* SPU_JOBDRAIN */
#define SPU_LAUNCH_QUIET_IMAGES 32 /* SPU_LAUNCH_QUIET_IMAGES names one image or more */
SPU_GATE int g_spu_launch_options = 0;
/* Stack-reset entries that spu_register_stack_reset_entry (spu_channels.c)
 * has registered. A title registers them before its SPU work starts. */
SPU_GATE int g_spu_stack_reset_n = 0;
/* SPU_LOCKSTEP: -1 not read, 0 off, 1 on. spu_lockstep.c reads it. */
SPU_GATE volatile int g_yz_lockstep_on = -1;
/* The policy run that records its trampoline PCs: SPURS_PM_FLOW (spurs_policy.c). */
SPU_GATE void* volatile g_pm_flow_ctx = 0;

/* The admission word. The SPU admission checks read switches that have one
 * value for the whole process: environment options and registrations. The
 * word holds the decisions that these switches permit, so that a check reads
 * one word instead of its switches on each call. spu_native_owned.h takes the
 * word (spu_admission_read). The word is 0 until then. A set bit permits one
 * check to skip its per-call test. Without the bit, the check makes the test
 * on each call, as it does without the word. The state of a context (interrupt
 * registers, image, owner, steps) is tested on each call and is not in the word. */
enum {
    SPU_ADM_NO_LOCKSTEP         = 1u<<0,  /* SPU_LOCKSTEP is off */
    SPU_ADM_PROBE               = 1u<<1,  /* the job dump is on: the probe runs on each call */
    SPU_ADM_STOP                = 1u<<2,  /* an observation option keeps lifted code out */
    SPU_ADM_IMAGE               = 1u<<3,  /* SPU_NATIVE_OWNED_IMAGE limits the owner image */
    SPU_ADM_SVC                 = 1u<<4,  /* native policy services are on */
    SPU_ADM_NO_STACK_RESET      = 1u<<5,  /* no stack-reset entry is registered */
    SPU_ADM_NO_LS0_END          = 1u<<6,  /* SPU_NO_LS0_END is set */
    SPU_ADM_LAUNCH_QUIET_POLICY = 1u<<7,  /* policy context: the launch check only counts steps */
    SPU_ADM_LAUNCH_QUIET_JOB    = 1u<<8,  /* job context: the launch check has nothing to do */
    SPU_ADM_GATE                = 1u<<9,  /* PROBE, STOP, IMAGE and SVC are taken */
    SPU_ADM_LAUNCH_JOB_STEPS    = 1u<<10, /* job context: the launch check has only the step count and the LS-0 job end */
    SPU_ADM_LAUNCH_QUIET_IMAGE  = 1u<<11, /* job context: SPU_LAUNCH_QUIET_IMAGES is read, the image decides */
    SPU_ADM_UNRESOLVED          = 1u<<31  /* returned by spu_admission_read, never stored */
};
SPU_GATE int g_spu_admission = 0;

/* SPU_LAUNCH_QUIET_IMAGES=<id>[,<id>...]: the job images whose lifted entries
 * skip the LS-0 job end of spu_task_launch_check (spu_hop_launch). One bit per
 * image id, 0 to SPU_LAUNCH_QUIET_MAX - 1. spu_launch_flags_init of spu_drain.c
 * reads the list one time per process. It writes the list before it publishes
 * the flag SPU_LAUNCH_QUIET_IMAGES. A lane that sees the flag and not yet the
 * list makes the call, as without the list. The words are relaxed atomics, as
 * the option words (spu_owned_word_load of spu_native_owned.h). */
#define SPU_LAUNCH_QUIET_MAX 256
SPU_GATE uint64_t g_spu_launch_quiet[SPU_LAUNCH_QUIET_MAX / 64] = {0, 0, 0, 0};
static inline uint64_t spu_launch_quiet_load(const uint64_t* word) {
#if defined(_MSC_VER) && !defined(__clang__)
    return *(const volatile uint64_t*)word;
#else
    return __atomic_load_n(word, __ATOMIC_RELAXED);
#endif
}
static inline void spu_launch_quiet_store(uint64_t* word, uint64_t value) {
#if defined(_MSC_VER) && !defined(__clang__)
    _InterlockedExchange64((volatile __int64*)word, (__int64)value);
#else
    __atomic_exchange_n(word, value, __ATOMIC_RELAXED);
#endif
}
/* 1 when the list names the image. */
static inline int spu_launch_image_quiet(int image_id) {
    const unsigned id = (unsigned)image_id;
    return id < SPU_LAUNCH_QUIET_MAX && ((spu_launch_quiet_load(&g_spu_launch_quiet[id >> 6]) >> (id & 63)) & 1u);
}

/* The two hooks of one trampoline hop, inline in each translation unit that
 * includes this header. Each hook reads the admission word. With its bit set,
 * the hook has no work and makes no call. The order of the two hooks is the
 * order of the two calls that they replace. */
static inline void spu_hop_lockstep(spu_context* ctx) {
    if (__builtin_expect(g_spu_admission & SPU_ADM_NO_LOCKSTEP, 1)) return;
    yz_lockstep_tick(ctx);
}
/* spu_task_launch_check counts the steps of a job and holds the trace options.
 * Without a trace option, a policy context has only the step count. A job
 * context (policy_mode 0) has also the stack-reset entries and the LS-0 job
 * end, so the word permits the skip only without both. A job context without
 * a stack-reset entry holds the step count and the LS-0 job end in the hook,
 * and makes the call only at the step where that end can hold: the call
 * counts that step. The list of SPU_LAUNCH_QUIET_IMAGES permits the skip for a
 * named job image while no entry is registered and no trace option is on: the
 * step is counted, and the LS-0 job end is not tested. The flow record of the
 * policy module is armed per run, so it is read on each hop. */
static inline void spu_hop_launch(spu_context* ctx, void* fn) {
    const int admission = g_spu_admission;
    /* The word permits the skip for the context kind, or for a job image that
     * SPU_LAUNCH_QUIET_IMAGES names. */
    int quiet = admission & (ctx->policy_mode ? SPU_ADM_LAUNCH_QUIET_POLICY : SPU_ADM_LAUNCH_QUIET_JOB);
    if (__builtin_expect(!quiet && (admission & SPU_ADM_LAUNCH_QUIET_IMAGE) && !ctx->policy_mode, 0))
        quiet = spu_launch_image_quiet(ctx->image_id);
    if (__builtin_expect(quiet && g_pm_flow_ctx != (void*)ctx, 1)) {
        if (!(admission & SPU_ADM_NO_LS0_END)) ++ctx->steps;
        return;
    }
    if (__builtin_expect((admission & SPU_ADM_LAUNCH_JOB_STEPS) && !ctx->policy_mode &&
                         g_pm_flow_ctx != (void*)ctx, 1)) {
        if (__builtin_expect(ctx->steps && !((uint32_t)ctx->pc & SPU_LS_MASK) && ctx->image_id > 0, 0))
            spu_task_launch_check(ctx, fn);
        else
            ++ctx->steps;
        return;
    }
    spu_task_launch_check(ctx, fn);
}

/* Drain the pending trampoline chain: run each queued transfer target until
 * none remain. The one central hook site for the faithful execution model. */
#define SPU_DRAIN(ctx) do {                                    \
        spu_depth_guard(ctx);                                  \
        while (g_spu_trampoline_fn) {                           \
            /* SPU_TAILRET=1: a pending transfer whose target equals the   \
             * link register IS a return. SPU_RET only recognises `bi $r0`;\
             * code returning through another register (`bi $r6`, r6 = the \
             * link) lowers as a transfer, so the host frame opened by the \
             * matching brsl/bisl never pops and a poll loop nests a frame \
             * per iteration until the host stack dies. Off by default --  \
             * this changes core dispatch for every title. */              \
            if (spu_tailret_enabled() && (ctx)->host_depth > 0 &&          \
                (((uint32_t)(ctx)->pc & SPU_LS_MASK) ==                    \
                 ((ctx)->gpr[0]._u32[0] & SPU_LS_MASK))) {                 \
                g_spu_trampoline_fn = 0;                                   \
                break;                                                     \
            }                                                              \
            void (*_tf)(spu_context*) = g_spu_trampoline_fn;    \
            g_spu_trampoline_fn = 0;                            \
            PS3_SPU_DISPATCH_BASE(_tf); \
            spu_hop_lockstep(ctx);                              \
            spu_hop_launch((ctx), (void*)_tf);                   \
            if ((ctx)->int_enable &&                            \
                ((ctx)->event_status & (ctx)->event_mask))      \
                _tf = spu_take_interrupt((ctx), _tf);          \
            spu_pchist_tick(ctx);                              \
            g_spu_pch[g_spu_pch_n++ & 7u] =                    \
                (uint32_t)((ctx)->pc & SPU_LS_MASK);           \
            PS3_SPU_DISPATCH((ctx), _tf); \
            _tf(ctx);                                          \
        }                                                      \
    } while (0)

/* Depth-aware SPU link return (`bi $r0`): host `return` while a matched
 * brsl/bisl frame is live (host_depth>0); at 0 the frame was destroyed (task
 * resume / restack unwind) so dispatch to the link register instead -- faithful
 * to CBEA `bi` (branch to word 0 of RA). pc set unconditionally. */
#define SPU_RET(ctx) do { \
    (ctx)->pc = (ctx)->gpr[0]._u32[0]; \
    if ((ctx)->host_depth == 0) g_spu_trampoline_fn = spu_indirect_branch; \
    PS3_SPU_EXECUTION(PS3_SPU_COMPILED_RETURN, (ctx), 0, (ctx)->pc, 0, \
        PS3_SPU_SOURCE_UNAVAILABLE | PS3_SPU_TARGET_CONTEXT_PC, 0); \
    return; \
} while (0)

/* Host return through a NON-r0 link register. Sony's SPU compiler links
 * leaf/helper calls through r4/r5/r6/r8/r78 (`brsl $r4, helper` ...
 * `bi $r4`); SPU_RET would publish r0 as the return PC, which is not where
 * the guest is going, and spu_drain_call's return-address check can then
 * never match -- it restarts dispatch from r0's stale value instead. Same
 * host-frame return as SPU_RET, publishing the register actually branched. */
#define SPU_RET_REG(ctx, n) do { \
    const unsigned _ps3_return_register = (n); \
    (ctx)->pc = (ctx)->gpr[_ps3_return_register]._u32[0]; \
    if ((ctx)->host_depth == 0) g_spu_trampoline_fn = spu_indirect_branch; \
    PS3_SPU_EXECUTION(PS3_SPU_COMPILED_RETURN, (ctx), 0, (ctx)->pc, _ps3_return_register, \
        PS3_SPU_SOURCE_UNAVAILABLE | PS3_SPU_TARGET_CONTEXT_PC, 0); \
    return; \
} while (0)

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* SPU_CONTEXT_H */
