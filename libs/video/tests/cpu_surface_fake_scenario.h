/* Scenario helpers of the CPU surface fixtures: include this after the
 * production code, whose static state they use. */
#ifndef CPU_SURFACE_FAKE_SCENARIO_H
#define CPU_SURFACE_FAKE_SCENARIO_H

/* ---- Scenario helpers ---- */
static ID3D12Device s_device = {&s_dev_vtbl};
static ID3D12CommandQueue s_queue = {&s_queue_vtbl};
static void boot(const char *list,const char *stale) {
  s_d3d.device = &s_device;
  s_d3d.cmd_queue = &s_queue;
  s_d3d.device->lpVtbl->CreateCommandAllocator(s_d3d.device, 0,
                                               &IID_ID3D12CommandAllocator,
                                               (void **)&s_cpu_surface_alloc);
  s_d3d.device->lpVtbl->CreateCommandList(
      s_d3d.device, 0, 0, s_cpu_surface_alloc, NULL,
      &IID_ID3D12GraphicsCommandList, (void **)&s_cpu_surface_list);
  s_cpu_surface_list->lpVtbl->Close(s_cpu_surface_list);
  s_d3d.device->lpVtbl->CreateFence(s_d3d.device, 0, 0, &IID_ID3D12Fence,
                                    (void **)&s_cpu_surface_fence);
  s_cpu_surface_event = CreateEventA(NULL, FALSE, FALSE, NULL);
  fixture_prefetch_env = list;
  fixture_stale_env = stale;
  cpu_surface_prefetch_init();
}
static OffRT *surface(int slot, u32 off, u32 address) {
  OffRT *r = &s_d3d.off_rt[slot];
  memset(r, 0, sizeof *r);
  r->res = calloc(1, sizeof *r->res);
  r->res->lpVtbl = &s_res_vtbl;
  r->res->surface = 1;
  r->res->w = 4;
  r->res->h = 2;
  r->res->host_bpp = 8;
  r->off = off;
  r->w = 4;
  r->h = 2;
  r->st = D3D12_RESOURCE_STATE_RENDER_TARGET;
  r->cpu_address = address;
  r->cpu_pitch = 32;
  r->cpu_format = 11;
  return r;
}
/* One submitted batch that wrote r with value v, then the per-batch refresh. */
static void batch(OffRT *r, unsigned char v) {
  Op op = {OP_WRITE, NULL, r->res, 0, v, NULL, 0};
  gpu_push(op);
  r->gpu_generation++;
  cpu_surface_prefetch_refresh();
}
static void idle_batch(void) { cpu_surface_prefetch_refresh(); }
static unsigned coherent_copies(void) {
  return ((ID3D12GraphicsCommandList *)s_cpu_surface_list)->copies;
}
static unsigned prefetch_copies(void) {
  return ((ID3D12GraphicsCommandList *)s_cpu_surface_prefetch_list)->copies;
}
/* Guest memory keeps whatever the last copy packed; every generation has its
 * own value. */
static unsigned char read_byte(OffRT *r, u32 at) {
  cpu_surface_read(r->cpu_address + at, 1);
  return vm_base[r->cpu_address + at];
}
static CpuSurfacePrefetch *entry0(void) { return &s_cpu_surface_prefetch[0]; }
#endif

