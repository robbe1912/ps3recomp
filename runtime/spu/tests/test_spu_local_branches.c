/* --local-branches: one guest program lifted as drain hops and as local gotos.
 * Both lifts must end in the state the interpreter reaches from the same start.
 * No game data, DMA, service, GPU, or runtime dispatcher mocks are involved. */
#define main existing_handoff_main
#include "test_spu_interpreter_handoff.c"
#undef main
#include "local_branches_programs.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <crtdbg.h>
#endif

extern void spu_begin_image(int);
extern void spu_register_function(uint32_t, void (*)(spu_context*));
extern int spu_run_with_halt(void (*)(spu_context*), spu_context*);

static spu_context reference;
static int ends;

/* The sentinel behind the link register. It ends a lifted run. */
static void end(spu_context* c) { assert(c->pc == STOP_PC); ends++; }

static void load(spu_context* c) {
    spu_context_init(c, 0);
    c->status = SPU_STATUS_RUNNING;
    /* A pattern in every register and in local store exposes a stray write. */
    for (unsigned r = 0; r < 128; r++)
        for (unsigned lane = 0; lane < 4; lane++)
            c->gpr[r]._u32[lane] = 0x12340000 + r * 16 + lane;
    memset(c->ls, 0x5A, SPU_LS_SIZE);
    c->gpr[0] = spu_link(STOP_PC);
    for (unsigned i = 0; i < PROGRAM_WORDS; i++) {
        uint32_t w = program[i];
        for (unsigned b = 0; b < 4; b++) c->ls[ENTRY + i * 4 + b] = w >> (24 - b * 8);
    }
}

static void check_result(const spu_context* c) {
    /* Three loop turns add 13, 12 and 11. The tail adds 1 in local store. */
    assert(c->gpr[3]._u32[0] == 36 && c->gpr[4]._u32[0] == 0 && c->gpr[5]._u32[0] == 11);
    assert(c->ls[0x2000] == 0 && c->ls[0x2001] == 0 && c->ls[0x2002] == 0
           && c->ls[0x2003] == 37);
    assert(c->pc == STOP_PC && c->status == SPU_STATUS_RUNNING);
}

static void same_state(const spu_context* c, const spu_context* r, const char* how) {
    assert(memcmp(c->gpr, r->gpr, sizeof c->gpr) == 0);
    assert(memcmp(c->ls, r->ls, SPU_LS_SIZE) == 0);
    assert(c->pc == r->pc && c->status == r->status);
    printf("PASS %s: GPR, local store, PC and status equal the interpreter\n", how);
}

int main(void) {
#ifdef _WIN32
    /* Report assertion failures to the captured stream, without a modal UI. */
    _set_error_mode(_OUT_TO_STDERR);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    load(&reference);
    reference.image_id = 997;
    assert(spu_interp_run_until_budget(&reference, ENTRY, STOP_PC, 512) == STOP_PC);
    check_result(&reference);
    for (int v = 0; v < VARIANTS; v++) {
        load(&ctx);
        ctx.image_id = 900 + v;
        spu_begin_image(ctx.image_id);
        registrations[v]();
        spu_register_function(STOP_PC, end);
        ends = 0;
        assert(spu_run_with_halt(entries[v], &ctx) == 0);
        assert(ends == 1);
        check_result(&ctx);
        same_state(&ctx, &reference, names[v]);
    }
    printf("PASS %d lifts of one guest program reach the interpreter state: drain hops and local gotos\n",
           VARIANTS);
    return 0;
}
