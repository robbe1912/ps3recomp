/* Use the mapping fixture's memory and coherency definitions. */
#define main mapping_fixture_main
#include "test_gcm_map_flags.c"
#undef main

int main(int argc, char **argv)
{
    assert(argc == 2);
    const int on = !strcmp(argv[1], "on");
    cellGcm_put_kick();
    HANDLE event = cellGcm_fifo_kick_event();
    assert(event && cellGcm_fifo_kick_event() == event);
    assert(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);
    cellGcm_put_kick();
    assert(WaitForSingleObject(event, 0) == (on ? WAIT_OBJECT_0 : WAIT_TIMEOUT));
    assert(WaitForSingleObject(event, 0) == WAIT_TIMEOUT);

    /* No control block exists before GCM setup. */
    assert(!cellGcm_fifo_ready());
    ppu_hle_inject_base = 0x1000;
    vm_base = calloc(1, 0x10000);
    assert(vm_base);
    s_gcm_syscall_mode = 1;
    assert(!cellGcm_fifo_ready());
    vm_write32(GCM_CONTROL_GUEST_ADDR, 0x4000);
    assert(cellGcm_fifo_ready() == on);
    assert(!cellGcm_fifo_ready());
    vm_write32(GCM_CONTROL_GUEST_ADDR + 4, 0x2000);
    s_flip_pending = 1;
    assert(!cellGcm_fifo_ready());
    s_flip_pending = 0;
    assert(cellGcm_fifo_ready() == on);
    vm_write32(GCM_CONTROL_GUEST_ADDR, 0x2000);
    assert(!cellGcm_fifo_ready());
    s_gcm_syscall_mode = 0;
    s_gcm_context_ea = 0x800;
    vm_write32(GCM_CONTROL_GUEST_ADDR, 0x4000);
    assert(cellGcm_fifo_ready() == on);
    free(vm_base);
    CloseHandle(event);
    return 0;
}
