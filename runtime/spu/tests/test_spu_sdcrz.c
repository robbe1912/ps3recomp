/* Synthetic storage-control commands, real channels/interpreter and reservations. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static uint8_t guest[1u << 20];
uint8_t* vm_base = guest;
uint32_t ppu_vm_size;
#include "../spu_channels.c"
#include "../spu_interp.h"
static spu_context writer, peer, first_peer;
static uint8_t expected_ls[SPU_LS_SIZE];
static void be32(uint8_t* p, uint32_t v) {p[0]=v>>24;p[1]=v>>16;p[2]=v>>8;p[3]=v;}
static void prepare(uint32_t ea, uint32_t n) {
    memset(guest+ea-128,0x77,n+256);
    memset(writer.ls,0xA5,SPU_LS_SIZE);
    memcpy(expected_ls,writer.ls,SPU_LS_SIZE);
    writer.mfc_lsa=SPU_LS_SIZE-1; /* No valid DMA span; SDCRZ does not use LSA. */
    writer.mfc_eah=0;writer.mfc_eal=ea;writer.mfc_size=n;writer.mfc_tag=11;
    mfc_for(&writer)->tag_completed &= ~(1u<<11);
}
static void cleared(uint32_t ea,uint32_t n) {
    for(uint32_t i=0;i<n;i++)assert(guest[ea+i]==0);
    assert(guest[ea-1]==0x77 && guest[ea+n]==0x77);
    assert(!memcmp(writer.ls,expected_ls,SPU_LS_SIZE));
    spu_wrch(&writer,MFC_WrTagMask,spu_splat_u32(1u<<11));
    spu_wrch(&writer,MFC_WrTagUpdate,spu_splat_u32(2));
    assert(spu_rdch(&writer,MFC_RdTagStat)._u32[0]==(1u<<11));
}
static void reserve(uint32_t ea) {
    peer.mfc_eal=ea;peer.mfc_eah=0;peer.mfc_lsa=0x2000;
    assert(spu_mfc_atomic(&peer,MFC_GETLLAR_CMD));assert(peer.resv_valid);
    peer.event_status=0;
}
static int issue_repeat_get(spu_context* ctx, uint32_t size) {
    ctx->mfc_eal = 0x20000;
    ctx->mfc_eah = 0;
    ctx->mfc_lsa = 0x1000;
    ctx->mfc_size = size;
    ctx->mfc_tag = 5;
    if (setjmp(s_spu_halt_env)) return 1;
    s_spu_halt_armed = 1;
    mfc_engine* engine = mfc_for(ctx);
    assert(mfc_submit(engine, ctx, 0x40) == 0);
    s_spu_halt_armed = 0;
    assert(!memcmp(ctx->ls + 0x1000, guest + 0x20000, size));
    assert(engine->tag_completed & (1u << 5));
    return 0;
}

static void check_repeat_ownership(void) {
    /* Limit is four repetitions after the initial issue. */
    spu_context_init(&writer, 0);
    spu_context_init(&peer, 1);
    memset(guest + 0x20000, 0x5a, 128);
    for (unsigned i = 0; i < 4; ++i) {
        assert(!issue_repeat_get(&writer, 128));
        assert(!issue_repeat_get(&peer, 128));
    }
    assert(issue_repeat_get(&writer, 128));
    assert(issue_repeat_get(&peer, 128));

    for (unsigned i = 0; i < 8; ++i)
        assert(!issue_repeat_get(&writer, i & 1 ? 64 : 128));
    /* Bring the old engine one issue short of halting, then recycle it. */
    for (unsigned i = 0; i < 4; ++i)
        assert(!issue_repeat_get(&writer, 128));
    spu_mfc_release(&writer);
    assert(!issue_repeat_get(&writer, 128));
    spu_mfc_release(&writer);
    spu_mfc_release(&peer);
}

static void issue_ipm_dma(uint32_t cmd, uint32_t lsa, uint32_t ea, uint32_t size) {
    spu_wrch(&writer, MFC_LSA, spu_splat_u32(lsa));
    spu_wrch(&writer, MFC_EAH, spu_splat_u32(0));
    spu_wrch(&writer, MFC_EAL, spu_splat_u32(ea));
    spu_wrch(&writer, MFC_Size, spu_splat_u32(size));
    spu_wrch(&writer, MFC_TagID, spu_splat_u32(11));
    spu_wrch(&writer, MFC_Cmd, spu_splat_u32(cmd));
}

static void arm_ipm_range(uint32_t lsa, uint32_t ea, uint32_t size) {
    memset(guest + ea, 0x5a, size);
    issue_ipm_dma(MFC_GET_CMD, lsa, ea, size);
    issue_ipm_dma(MFC_PUT_CMD, lsa, ea, size);
    assert(spu_ipm_learned(((uint64_t)ea << 32) | size, 211, 0));
    issue_ipm_dma(MFC_GET_CMD, lsa, ea, size);
    /* Prove that the enabled merge preserves consumer bytes before SDCRZ. */
    memset(guest + ea, 0x71, size);
    issue_ipm_dma(MFC_PUT_CMD, lsa, ea, size);
    for (uint32_t i = 0; i < size; ++i) assert(guest[ea + i] == 0x71);
    memset(guest + ea, 0x5a, size);
    issue_ipm_dma(MFC_GET_CMD, lsa, ea, size);
}

static void check_ipm_sdcrz(void) {
    assert(spu_ipm_on());
    spu_context_init(&writer, 0);
    writer.image_id = 211;
    const struct { uint32_t ea, size, zero_ea, cmd; } cases[] = {
        {0x20000, 128, 0x20000, MFC_SDCRZ_CMD},
        {0x21000, 256, 0x21080, 0x01020089u},
        {0x22040, 128, 0x22000, MFC_SDCRZ_CMD}
    };
    for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]); ++c) {
        arm_ipm_range(0x3000, cases[c].ea, cases[c].size);
        /* SDCRZ has no LS operand, including an out-of-range DMA LSA. */
        issue_ipm_dma(cases[c].cmd, SPU_LS_SIZE - 1, cases[c].zero_ea, 128);
        for (unsigned i = 0; i < 128; ++i) assert(guest[cases[c].zero_ea + i] == 0);
        for (uint32_t i = 0; i < cases[c].size; ++i) assert(writer.ls[0x3000 + i] == 0x5a);
        issue_ipm_dma(MFC_PUT_CMD, 0x3000, cases[c].ea, cases[c].size);
        for (uint32_t i = 0; i < cases[c].size; ++i) assert(guest[cases[c].ea + i] == 0x5a);
    }
    arm_ipm_range(0x5000, 0x24000, 128);
    /* An unrelated EA must not consume eligibility through the ignored LSA. */
    issue_ipm_dma(MFC_SDCRZ_CMD, 0x5000, 0x25000, 128);
    memset(guest + 0x24000, 0x71, 128);
    issue_ipm_dma(MFC_PUT_CMD, 0x5000, 0x24000, 128);
    for (unsigned i = 0; i < 128; ++i) assert(guest[0x24000 + i] == 0x71);
    spu_coh_unregister(&writer);
    spu_mfc_release(&writer);
}

static void assert_bytes(const uint8_t* buf, uint32_t size, uint8_t val) {
    for (uint32_t i = 0; i < size; ++i) assert(buf[i] == val);
}

static uint32_t issue_ipm_atomic(spu_context* ctx, uint32_t cmd, uint32_t lsa, uint32_t ea) {
    spu_wrch(ctx, MFC_LSA, spu_splat_u32(lsa));
    spu_wrch(ctx, MFC_EAH, spu_splat_u32(0));
    spu_wrch(ctx, MFC_EAL, spu_splat_u32(ea));
    spu_wrch(ctx, MFC_Cmd, spu_splat_u32(cmd));
    return spu_rdch(ctx, MFC_RdAtomicStat)._u32[0];
}

static void check_ipm_atomic(void) {
    assert(spu_ipm_on());
    spu_context_init(&writer, 0);
    writer.image_id = 211;
    spu_context_init(&peer, 1);
    peer.image_id = -1;

    /* GETLLAR invalidates an armed LS range even when loaded bytes match. */
    arm_ipm_range(0x3000, 0x20000, 128);
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x3000, 0x20000) == 4);
    assert(writer.resv_valid && writer.resv_ea == 0x20000);
    assert_bytes(writer.ls + 0x3000, 128, 0x5a);
    memset(guest + 0x20000, 0x71, 128);
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x20000, 128);
    assert_bytes(guest + 0x20000, 128, 0x5a);

    /* GETLLAR does not establish a new merge baseline on a learned EA. */
    memset(guest + 0x20000, 0x33, 128);
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x3000, 0x20000) == 4);
    assert_bytes(writer.ls + 0x3000, 128, 0x33);
    memset(guest + 0x20000, 0x71, 128);
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x20000, 128);
    assert_bytes(guest + 0x20000, 128, 0x33);

    /* GETLLAR invalidates an armed range on partial tail or head LS overlap. */
    arm_ipm_range(0x3000, 0x21000, 256);
    memset(guest + 0x21800, 0x33, 128);
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x3080, 0x21800) == 4);
    assert_bytes(writer.ls + 0x3000, 128, 0x5a);
    assert_bytes(writer.ls + 0x3080, 128, 0x33);
    memset(guest + 0x21000, 0x71, 256);
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x21000, 256);
    assert_bytes(guest + 0x21000, 128, 0x5a);
    assert_bytes(guest + 0x21080, 128, 0x33);

    arm_ipm_range(0x3040, 0x22040, 128);
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x3000, 0x21800) == 4);
    assert_bytes(writer.ls + 0x3040, 64, 0x33);
    assert_bytes(writer.ls + 0x3080, 64, 0x5a);
    memset(guest + 0x22040, 0x71, 128);
    issue_ipm_dma(MFC_PUT_CMD, 0x3040, 0x22040, 128);
    assert_bytes(guest + 0x22040, 64, 0x33);
    assert_bytes(guest + 0x22080, 64, 0x5a);

    /* Uncommitted-EA GETLLAR zero-fills LS and invalidates overlapping merge state. */
    arm_ipm_range(0x3000, 0x23000, 256);
    uint8_t* real_vm = vm_base;
    vm_base = NULL;
    uint32_t stat = issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x3080, 0);
    vm_base = real_vm;
    assert(stat == 4 && !writer.resv_valid);
    assert_bytes(writer.ls + 0x3000, 128, 0x5a);
    assert_bytes(writer.ls + 0x3080, 128, 0x00);
    memset(guest + 0x23000, 0x71, 256);
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x23000, 256);
    assert_bytes(guest + 0x23000, 128, 0x5a);
    assert_bytes(guest + 0x23080, 128, 0x00);

    /* Disjoint-LS GETLLAR retains merge eligibility, even for the same EA. */
    arm_ipm_range(0x5000, 0x24000, 128);
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x6000, 0x24000) == 4);
    assert(writer.resv_valid && writer.resv_ea == 0x24000);
    assert_bytes(writer.ls + 0x6000, 128, 0x5a);
    memset(guest + 0x24000, 0x71, 128);
    issue_ipm_dma(MFC_PUT_CMD, 0x5000, 0x24000, 128);
    assert_bytes(guest + 0x24000, 128, 0x71);

    /* Committed PUTLLC consumes exact merge eligibility. */
    arm_ipm_range(0x3000, 0x25000, 128);
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x6000, 0x25000) == 4);
    assert(issue_ipm_atomic(&writer, MFC_PUTLLC_CMD, 0x3000, 0x25000) == 0);
    assert(!writer.resv_valid);
    memset(guest + 0x25000, 0x71, 128);
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x25000, 128);
    assert_bytes(guest + 0x25000, 128, 0x5a);

    /* Committed PUTLLC consumes only its 128-byte subrange within an armed range. */
    arm_ipm_range(0x3000, 0x26000, 256);
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x6000, 0x26080) == 4);
    assert(issue_ipm_atomic(&writer, MFC_PUTLLC_CMD, 0x3080, 0x26080) == 0);
    memset(guest + 0x26000, 0x71, 256);
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x26000, 128);
    assert_bytes(guest + 0x26000, 128, 0x71);
    issue_ipm_dma(MFC_PUT_CMD, 0x3080, 0x26080, 128);
    assert_bytes(guest + 0x26080, 128, 0x5a);

    /* Committed PUTLLC invalidates EA and LS aliases. */
    arm_ipm_range(0x3000, 0x27040, 128);
    memset(guest + 0x27000, 0x44, 64);
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x6000, 0x27040) == 4);
    assert(writer.resv_valid && writer.resv_ea == 0x27000);
    assert(issue_ipm_atomic(&writer, MFC_PUTLLC_CMD, 0x6000, 0x27040) == 0);
    memset(guest + 0x27040, 0x71, 128);
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x27040, 128);
    assert_bytes(guest + 0x27040, 128, 0x5a);

    arm_ipm_range(0x3000, 0x28000, 128);
    memset(guest + 0x28800, 0x44, 128);
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x6000, 0x28800) == 4);
    assert(issue_ipm_atomic(&writer, MFC_PUTLLC_CMD, 0x3000, 0x28800) == 0);
    assert_bytes(guest + 0x28800, 128, 0x5a);
    memset(guest + 0x28000, 0x71, 128);
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x28000, 128);
    assert_bytes(guest + 0x28000, 128, 0x5a);

    /* Committed PUTLLC clears an unlearned GET record without learning it. */
    memset(guest + 0x29000, 0x5a, 128);
    issue_ipm_dma(MFC_GET_CMD, 0x3000, 0x29000, 128);
    assert(!spu_ipm_learned(((uint64_t)0x29000 << 32) | 128, 211, 0));
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x6000, 0x29000) == 4);
    assert(issue_ipm_atomic(&writer, MFC_PUTLLC_CMD, 0x3000, 0x29000) == 0);
    assert(!spu_ipm_learned(((uint64_t)0x29000 << 32) | 128, 211, 0));
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x29000, 128);
    assert(!spu_ipm_learned(((uint64_t)0x29000 << 32) | 128, 211, 0));

    /* Disjoint committed PUTLLC retains unrelated merge eligibility. */
    arm_ipm_range(0x5000, 0x2F000, 128);
    memset(guest + 0x2F800, 0x44, 128);
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x6000, 0x2F800) == 4);
    assert(issue_ipm_atomic(&writer, MFC_PUTLLC_CMD, 0x6000, 0x2F800) == 0);
    memset(guest + 0x2F000, 0x71, 128);
    issue_ipm_dma(MFC_PUT_CMD, 0x5000, 0x2F000, 128);
    assert_bytes(guest + 0x2F000, 128, 0x71);

    /* Failed PUTLLC writes nothing and does not consume merge eligibility. */
    arm_ipm_range(0x3000, 0x2A000, 128);
    assert(!writer.resv_valid);
    memset(guest + 0x2A000, 0x71, 128);
    assert(issue_ipm_atomic(&writer, MFC_PUTLLC_CMD, 0x3000, 0x2A000) == 1);
    assert_bytes(guest + 0x2A000, 128, 0x71);
    vm_base = NULL;
    stat = issue_ipm_atomic(&writer, MFC_PUTLLC_CMD, 0x3000, 0);
    vm_base = real_vm;
    assert(stat == 1);
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x2A000, 128);
    assert_bytes(guest + 0x2A000, 128, 0x71);

    /* Failed PUTLLC with EA mismatch retains merge eligibility. */
    arm_ipm_range(0x3000, 0x2B000, 128);
    memset(guest + 0x2B800, 0x44, 128);
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x6000, 0x2B800) == 4);
    assert(writer.resv_valid && writer.resv_ea == 0x2B800);
    memset(guest + 0x2B000, 0x71, 128);
    assert(issue_ipm_atomic(&writer, MFC_PUTLLC_CMD, 0x3000, 0x2B000) == 1);
    assert(!writer.resv_valid);
    assert_bytes(guest + 0x2B000, 128, 0x71);
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x2B000, 128);
    assert_bytes(guest + 0x2B000, 128, 0x71);

    /* Failed PUTLLC after line modification retains merge eligibility. */
    arm_ipm_range(0x3000, 0x2C000, 128);
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x6000, 0x2C000) == 4);
    assert(writer.resv_valid && writer.resv_ea == 0x2C000);
    memset(guest + 0x2C000, 0x71, 128);
    assert(issue_ipm_atomic(&writer, MFC_PUTLLC_CMD, 0x3000, 0x2C000) == 1);
    assert(!writer.resv_valid);
    assert_bytes(guest + 0x2C000, 128, 0x71);
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x2C000, 128);
    assert_bytes(guest + 0x2C000, 128, 0x71);

    /* Failed PUTLLC after peer reservation loss retains merge eligibility. */
    arm_ipm_range(0x3000, 0x2D000, 128);
    assert(issue_ipm_atomic(&writer, MFC_GETLLAR_CMD, 0x6000, 0x2D000) == 4);
    writer.event_status = 0;
    memset(peer.ls + 0x2000, 0x5a, 128);
    assert(issue_ipm_atomic(&peer, MFC_PUTLLUC_CMD, 0x2000, 0x2D000) == 2);
    assert(!writer.resv_valid && (writer.event_status & SPU_EVENT_LR));
    assert(issue_ipm_atomic(&writer, MFC_PUTLLC_CMD, 0x3000, 0x2D000) == 1);
    memset(guest + 0x2D000, 0x71, 128);
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x2D000, 128);
    assert_bytes(guest + 0x2D000, 128, 0x71);

    /* Failed PUTLLC leaves an unlearned GET record intact and does not learn. */
    memset(guest + 0x2E000, 0x5a, 128);
    issue_ipm_dma(MFC_GET_CMD, 0x3000, 0x2E000, 128);
    assert(issue_ipm_atomic(&writer, MFC_PUTLLC_CMD, 0x3000, 0x2E000) == 1);
    assert(!spu_ipm_learned(((uint64_t)0x2E000 << 32) | 128, 211, 0));
    issue_ipm_dma(MFC_PUT_CMD, 0x3000, 0x2E000, 128);
    assert(spu_ipm_learned(((uint64_t)0x2E000 << 32) | 128, 211, 0));

    /* PUTLLUC and PUTQLLUC write unconditionally and consume eligibility. */
    const uint32_t uncond_cmds[] = { MFC_PUTLLUC_CMD, MFC_PUTQLLUC_CMD };
    for (unsigned u = 0; u < sizeof(uncond_cmds) / sizeof(uncond_cmds[0]); ++u) {
        const uint32_t cmd = uncond_cmds[u];
        const uint32_t base = 0x30000u + u * 0x10000u;

        arm_ipm_range(0x3000, base + 0x0000u, 128);
        memset(guest + base + 0x0000u, 0x71, 128);
        assert(issue_ipm_atomic(&writer, cmd, 0x3000, base + 0x0000u) == 2);
        assert_bytes(guest + base + 0x0000u, 128, 0x5a);
        memset(guest + base + 0x0000u, 0x71, 128);
        issue_ipm_dma(MFC_PUT_CMD, 0x3000, base + 0x0000u, 128);
        assert_bytes(guest + base + 0x0000u, 128, 0x5a);

        arm_ipm_range(0x3000, base + 0x1000u, 256);
        memset(guest + base + 0x1000u, 0x71, 256);
        assert(issue_ipm_atomic(&writer, cmd, 0x3080, base + 0x1080u) == 2);
        assert_bytes(guest + base + 0x1000u, 128, 0x71);
        assert_bytes(guest + base + 0x1080u, 128, 0x5a);
        memset(guest + base + 0x1080u, 0x71, 128);
        issue_ipm_dma(MFC_PUT_CMD, 0x3000, base + 0x1000u, 128);
        assert_bytes(guest + base + 0x1000u, 128, 0x71);
        issue_ipm_dma(MFC_PUT_CMD, 0x3080, base + 0x1080u, 128);
        assert_bytes(guest + base + 0x1080u, 128, 0x5a);

        arm_ipm_range(0x3000, base + 0x2040u, 128);
        memset(writer.ls + 0x6000, 0x33, 128);
        assert(issue_ipm_atomic(&writer, cmd, 0x6000, base + 0x2040u) == 2);
        assert_bytes(guest + base + 0x2000u, 128, 0x33);
        memset(guest + base + 0x2040u, 0x71, 128);
        issue_ipm_dma(MFC_PUT_CMD, 0x3000, base + 0x2040u, 128);
        assert_bytes(guest + base + 0x2040u, 128, 0x5a);

        arm_ipm_range(0x3000, base + 0x3000u, 128);
        memset(guest + base + 0x3800u, 0x44, 128);
        assert(issue_ipm_atomic(&writer, cmd, 0x3000, base + 0x3800u) == 2);
        assert_bytes(guest + base + 0x3800u, 128, 0x5a);
        memset(guest + base + 0x3000u, 0x71, 128);
        issue_ipm_dma(MFC_PUT_CMD, 0x3000, base + 0x3000u, 128);
        assert_bytes(guest + base + 0x3000u, 128, 0x5a);

        memset(guest + base + 0x4000u, 0x5a, 128);
        issue_ipm_dma(MFC_GET_CMD, 0x3000, base + 0x4000u, 128);
        assert(!spu_ipm_learned(((uint64_t)(base + 0x4000u) << 32) | 128, 211, 0));
        assert(issue_ipm_atomic(&writer, cmd, 0x3000, base + 0x4000u) == 2);
        assert(!spu_ipm_learned(((uint64_t)(base + 0x4000u) << 32) | 128, 211, 0));
        issue_ipm_dma(MFC_PUT_CMD, 0x3000, base + 0x4000u, 128);
        assert(!spu_ipm_learned(((uint64_t)(base + 0x4000u) << 32) | 128, 211, 0));

        arm_ipm_range(0x5000, base + 0x5000u, 128);
        memset(writer.ls + 0x6000, 0x33, 128);
        assert(issue_ipm_atomic(&writer, cmd, 0x6000, base + 0x5800u) == 2);
        assert_bytes(guest + base + 0x5800u, 128, 0x33);
        memset(guest + base + 0x5000u, 0x71, 128);
        issue_ipm_dma(MFC_PUT_CMD, 0x5000, base + 0x5000u, 128);
        assert_bytes(guest + base + 0x5000u, 128, 0x71);
    }

    spu_coh_unregister(&peer);
    spu_coh_unregister(&writer);
    spu_mfc_release(&peer);
    spu_mfc_release(&writer);
}

static void check_ipm_list(void) {
    assert(spu_ipm_on());
    spu_context_init(&writer, 0);
    writer.image_id = 211;
    const uint32_t ea = 0x50000, lsa = 0x3000, list = 0x1000;
    const uint32_t tag = 11;
    arm_ipm_range(lsa, ea, 256);

    /* A zero-size notification parks before the only data element. */
    be32(writer.ls + list, 0x80000000u);
    be32(writer.ls + list + 4, 0);
    be32(writer.ls + list + 8, 256);
    be32(writer.ls + list + 12, ea);
    writer.image_id = 214;
    issue_ipm_dma(MFC_GETL_CMD, lsa, list, 16);
    assert(writer.list_stall_mask & (1u << tag));
    assert(!(mfc_for(&writer)->tag_completed & (1u << tag)));
    writer.image_id = 211;
    spu_wrch(&writer, MFC_WrListStallAck, spu_splat_u32(tag));
    assert(!(writer.list_stall_mask & (1u << tag)));
    assert(mfc_for(&writer)->tag_completed & (1u << tag));
    assert_bytes(writer.ls + lsa, 256, 0x5a);
    memset(guest + ea, 0x71, 256);
    issue_ipm_dma(MFC_PUT_CMD, lsa, ea, 256);
    assert_bytes(guest + ea, 256, 0x5a);

    /* A resumed GET of a new range must not teach the acknowledging image. */
    be32(writer.ls + list + 12, ea + 0x1000);
    memset(guest + ea + 0x1000, 0x33, 256);
    writer.image_id = 214;
    issue_ipm_dma(MFC_GETL_CMD, lsa, list, 16);
    writer.image_id = 211;
    spu_wrch(&writer, MFC_WrListStallAck, spu_splat_u32(tag));
    issue_ipm_dma(MFC_PUT_CMD, lsa, ea + 0x1000, 256);
    assert_bytes(guest + ea + 0x1000, 256, 0x33);
    assert(!spu_ipm_learned(((uint64_t)(ea + 0x1000) << 32) | 256, 211, 0));

    /* A resumed partial PUT writes normally and consumes only its bytes. */
    arm_ipm_range(lsa, ea, 256);
    be32(writer.ls + list + 8, 128);
    be32(writer.ls + list + 12, ea);
    writer.image_id = 214;
    issue_ipm_dma(MFC_PUTL_CMD, lsa, list, 16);
    memset(guest + ea, 0x71, 256);
    writer.image_id = 211;
    spu_wrch(&writer, MFC_WrListStallAck, spu_splat_u32(tag));
    assert_bytes(guest + ea, 128, 0x5a);
    assert_bytes(guest + ea + 128, 128, 0x71);
    memset(guest + ea, 0x33, 128);
    issue_ipm_dma(MFC_PUT_CMD, lsa, ea, 128);
    assert_bytes(guest + ea, 128, 0x5a);
    issue_ipm_dma(MFC_PUT_CMD, lsa + 128, ea + 128, 128);
    assert_bytes(guest + ea + 128, 128, 0x71);
    spu_coh_unregister(&writer);
    spu_mfc_release(&writer);
}

int main(int argc, char** argv) {
    if (argc == 2 && strcmp(argv[1], "ipm-sdcrz") == 0) {
        check_ipm_sdcrz();
        puts("PASS: learned merge ranges restore EA after SDCRZ and retain disjoint eligibility");
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "ipm-atomic") == 0) {
        check_ipm_atomic();
        puts("PASS: atomic GETLLAR invalidates LS and committed PUTLLC/PUTLLUC/PUTQLLUC consume merge eligibility");
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "ipm-list") == 0) {
        check_ipm_list();
        puts("PASS: resumed lists neither merge nor train the acknowledging image");
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "repeat-ownership") == 0) {
        check_repeat_ownership();
        puts("PASS: MFC repeat counts follow engine ownership and transfer size");
        return 0;
    }
    const uint32_t ea=0x20000;
    spu_context_init(&writer,0);writer.image_id=-1;
    spu_context_init(&peer,0);peer.image_id=-1;
    spu_context_init(&first_peer,0);first_peer.image_id=-1;
    prepare(ea,2048);
    spu_wrch(&writer,MFC_EAL,spu_splat_u32(ea));
    spu_wrch(&writer,MFC_Size,spu_splat_u32(2048));
    spu_wrch(&writer,MFC_TagID,spu_splat_u32(11));
    spu_wrch(&writer,MFC_Cmd,spu_splat_u32(0x89));
    cleared(ea,2048);
    prepare(ea,2048);
    /* Upper halfword is replacement/transfer class; lower16 is opcode. */
    spu_wrch(&writer,MFC_Cmd,spu_splat_u32(0x01020089u));cleared(ea,2048);
    /* Independently encode synthetic wrch instructions with preloaded registers. */
    prepare(ea,16384);
    const unsigned channels[]={MFC_EAL,MFC_Size,MFC_TagID,MFC_Cmd};
    const uint32_t values[]={ea,16384,11,0x89};
    for(unsigned i=0;i<4;i++) {
        writer.gpr[10+i]=spu_splat_u32(values[i]);
        be32(writer.ls+0x1000+4*i,0x21A00000u|(channels[i]<<7)|(10+i));
    }
    be32(writer.ls+0x1010,0);memcpy(expected_ls,writer.ls,SPU_LS_SIZE);
    spu_interp_run(&writer,0x1000);
    cleared(ea,16384);
    /* Zero-to-zero writes must notify peers on every touched line. Master
     * tracks SPU reservations; it does not expose PPU reservation epochs. */
    prepare(ea,2048);memset(guest+ea,0,2048);reserve(ea+1920);
    first_peer.mfc_eal=ea;first_peer.mfc_eah=0;first_peer.mfc_lsa=0x2000;
    assert(spu_mfc_atomic(&first_peer,MFC_GETLLAR_CMD));
    assert(first_peer.resv_valid);first_peer.event_status=0;
    unsigned long notifications=g_spu_lr_raise;
    assert(mfc_submit(mfc_for(&writer),&writer,0x89)==0);
    assert(g_spu_lr_raise==notifications+2);
    assert(!first_peer.resv_valid && (first_peer.event_status&SPU_EVENT_LR));
    assert(!peer.resv_valid && (peer.event_status&SPU_EVENT_LR));
    be32(peer.ls+0x2000,0xABCDEF01);assert(spu_mfc_atomic(&peer,MFC_PUTLLC_CMD));
    assert(peer.atomic_stat==1 && guest[ea+1920]==0);
    reserve(ea+2048);assert(mfc_submit(mfc_for(&writer),&writer,0x89)==0);
    assert(peer.resv_valid && !(peer.event_status&SPU_EVENT_LR));
    /* Unsupported storage-control forms fail without guest writes or a
     * successful tag receipt, including high EA bits instead of truncation. */
    const struct {uint64_t ea; uint32_t size;} invalid[]={
        {ea,0},{ea,16512},{ea+1,2048},{ea,16},
        {0x100020000ull,2048},{0xFFFFFF80ull,256}
    };
    for(unsigned i=0;i<sizeof(invalid)/sizeof(invalid[0]);i++) {
        prepare(ea,2048);writer.mfc_eah=(uint32_t)(invalid[i].ea>>32);
        writer.mfc_eal=(uint32_t)invalid[i].ea;writer.mfc_size=invalid[i].size;
        assert(mfc_submit(mfc_for(&writer),&writer,0x89)==-1);
        for(unsigned j=0;j<2048;j++)assert(guest[ea+j]==0x77);
        assert(!(mfc_for(&writer)->tag_completed&(1u<<11)));
        assert(mfc_submit(mfc_for(&writer),&writer,0x01020089u)==-1);
        assert(!(mfc_for(&writer)->tag_completed&(1u<<11)));
    }
    prepare(ea,2048);uint8_t* real_vm=vm_base;vm_base=NULL;
    assert(mfc_submit(mfc_for(&writer),&writer,0x89)==-1);vm_base=real_vm;
    assert(guest[ea]==0x77 && !(mfc_for(&writer)->tag_completed&(1u<<11)));
    /* An earlier stall in the same tag must prevent zeroing/completion. An
     * unrelated stalled tag must not block this tag's synchronous command. */
    prepare(ea,2048);writer.list_stall_mask=(1u<<11);
    assert(mfc_submit(mfc_for(&writer),&writer,0x89)==-1);
    assert(guest[ea]==0x77 && !(mfc_for(&writer)->tag_completed&(1u<<11)));
    writer.list_stall_mask=(1u<<12);
    assert(mfc_submit(mfc_for(&writer),&writer,0x89)==0);cleared(ea,2048);
    writer.list_stall_mask=0;
    spu_coh_unregister(&first_peer);spu_coh_unregister(&peer);
    spu_mfc_release(&first_peer);spu_mfc_release(&peer);spu_mfc_release(&writer);
    puts("PASS: SDCRZ real channels/encoded interpreter, full zero range, no LS operand, peer reservation invalidation and zero-to-zero notifications, unaffected neighbor");
    return 0;
}

void ppu_resv_break_store(uint64_t ea)                 { (void)ea; }
void ps3_ww_report_inline(uint32_t a, uint64_t v, int w)
{
    (void)a; (void)v; (void)w;
}
unsigned long long ps3_ms_now(void)                    { return 0; }
uint32_t g_ww_lo = 0xFFFFFFFFu, g_ww_hi = 0;
int      g_resv_store_active = 0;
uint32_t g_barrier_sync_watch = 0;

void (*g_spurs_kernel_hook)(uint32_t) = 0;
uint32_t g_ydkj_spurs_ctx_ea = 0;
uint32_t g_ydkj_real_spurs_ea = 0;
uint32_t g_ydkj_real_taskset_ea = 0;
uint32_t g_ydkj_real_taskid = 0;
void spurs_ef_set_from_spu(uint32_t ea, uint16_t bits) { (void)ea; (void)bits; }
void ydkj_wake_all_event_flags(void)                   { }
void spurs_pm_build_context(spu_context* c, uint32_t a, uint32_t b, uint32_t d)
{
    (void)c; (void)a; (void)b; (void)d;
}

/* Loader diagnostics and worker publication are outside this fixture. */
uint32_t g_spu_image_src_ea, g_spu_image_ls_start, g_spu_image_span;
void spu_thread_publish_ctx(uint32_t tid, void* ctx) { (void)tid; (void)ctx; }
