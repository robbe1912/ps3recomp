/* Fake D3D12 GPU timeline for the CPU surface read path, shared by the CPU
 * surface fixtures: include it before the production code. Only the
 * D3D12/Win32 calls are modelled; the production coherent path, fence
 * helper and surface prefetch are injected unchanged. */
#ifndef CPU_SURFACE_FAKE_GPU_H
#define CPU_SURFACE_FAKE_GPU_H
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <crtdbg.h>
#endif
typedef struct VmReadSnapshotRange VmReadSnapshotRange;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t HRESULT;
typedef int32_t LONG;
typedef uint32_t DWORD;
typedef size_t SIZE_T;
typedef int DXGI_FORMAT;
typedef void *HANDLE;
#define FAILED(h) ((HRESULT)(h) < 0)
#define E_FAIL ((HRESULT)0x80004005L)
#define E_INVALIDARG ((HRESULT)0x80070057L)
#define DEVICE_REMOVED ((HRESULT)0x887A0005L)
#define FALSE 0
#define WAIT_OBJECT_0 0u
#define WAIT_TIMEOUT 0x102u
typedef struct {
  void *p;
} SRWLOCK;
#define SRWLOCK_INIT {0}
typedef union {
  long long QuadPart;
} LARGE_INTEGER;
static int QueryPerformanceCounter(LARGE_INTEGER *t) {
  static long long c;
  t->QuadPart = ++c;
  return 1;
}
#define REQUIRE(x, message)                                                    \
  do {                                                                         \
    if (!(x)) {                                                                \
      fprintf(stderr, "FAIL: %s (line %d)\n", message, __LINE__);              \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

/* ---- D3D12 subset ---- */
typedef struct {
  SIZE_T Begin, End;
} D3D12_RANGE;
enum {
  D3D12_HEAP_TYPE_READBACK = 3,
  D3D12_RESOURCE_DIMENSION_BUFFER = 1,
  D3D12_TEXTURE_LAYOUT_ROW_MAJOR = 1,
  D3D12_HEAP_FLAG_NONE = 0,
  D3D12_RESOURCE_STATE_COPY_DEST = 0x400,
  D3D12_RESOURCE_STATE_COPY_SOURCE = 0x800,
  D3D12_RESOURCE_STATE_RENDER_TARGET = 4,
  D3D12_COMMAND_LIST_TYPE_DIRECT = 0,
  D3D12_FENCE_FLAG_NONE = 0,
  D3D12_RESOURCE_BARRIER_TYPE_TRANSITION = 0,
  D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES = 0xffffffff,
  D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX = 0,
  D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT = 1,
  D3D12_TEXTURE_DATA_PITCH_ALIGNMENT = 256
};
typedef struct {
  int Type;
} D3D12_HEAP_PROPERTIES;
typedef struct {
  int Dimension;
  u64 Width;
  u32 Height;
  unsigned short DepthOrArraySize, MipLevels;
  struct {
    u32 Count;
  } SampleDesc;
  int Layout;
} D3D12_RESOURCE_DESC;
typedef struct ID3D12Resource ID3D12Resource;
typedef struct {
  int Type;
  struct {
    ID3D12Resource *pResource;
    u32 Subresource;
    int StateBefore, StateAfter;
  } Transition;
} D3D12_RESOURCE_BARRIER;
typedef struct {
  ID3D12Resource *pResource;
  int Type;
  struct {
    u64 Offset;
    struct {
      DXGI_FORMAT Format;
      u32 Width, Height, Depth, RowPitch;
    } Footprint;
  } PlacedFootprint;
} D3D12_TEXTURE_COPY_LOCATION;
typedef struct {
  int unused;
} GUID;
static const GUID IID_ID3D12Resource, IID_ID3D12CommandAllocator,
    IID_ID3D12GraphicsCommandList, IID_ID3D12Fence;

/* Resources: a surface holds one byte value everywhere; a readback buffer holds
 * bytes. */
typedef struct ResourceVtbl {
  HRESULT (*Map)(ID3D12Resource *, u32, const D3D12_RANGE *, void **);
  void (*Unmap)(ID3D12Resource *, u32, const D3D12_RANGE *);
  unsigned (*Release)(ID3D12Resource *);
} ResourceVtbl;
struct ID3D12Resource {
  const ResourceVtbl *lpVtbl;
  int surface;
  unsigned char value;
  u32 w, h, host_bpp;
  unsigned char *data;
  u64 bytes;
  int released;
};
static HRESULT res_map(ID3D12Resource *r, u32 s, const D3D12_RANGE *range,
                       void **out);
static void res_unmap(ID3D12Resource *r, u32 s, const D3D12_RANGE *range) {
  (void)r;
  (void)s;
  (void)range;
}
static unsigned res_release(ID3D12Resource *r) {
  REQUIRE(!r->released, "resource released twice");
  r->released = 1;
  return 0;
}
static const ResourceVtbl s_res_vtbl = {res_map, res_unmap, res_release};

/* GPU timeline: executed in submission order, only when the test lets it run.
 */
typedef struct ID3D12Fence ID3D12Fence;
enum { OP_WRITE, OP_COPY, OP_SIGNAL };
typedef struct {
  int kind;
  ID3D12Resource *src, *dst;
  u32 pitch;
  unsigned char value;
  ID3D12Fence *fence;
  u64 fence_value;
} Op;
static Op gpu_ops[4096];
static unsigned gpu_submitted, gpu_executed;
static int gpu_removed, remove_on_wait; /* remove_on_wait: the device is lost
                                           while the host waits */
static unsigned host_waits;

typedef struct FenceVtbl {
  u64 (*GetCompletedValue)(ID3D12Fence *);
  HRESULT (*SetEventOnCompletion)(ID3D12Fence *, u64, HANDLE);
  unsigned (*Release)(ID3D12Fence *);
} FenceVtbl;
struct ID3D12Fence {
  const FenceVtbl *lpVtbl;
  u64 completed;
};
typedef struct {
  ID3D12Fence *fence;
  u64 value;
  int armed;
} FakeEvent;
static u64 fence_completed(ID3D12Fence *f) {
  return gpu_removed ? UINT64_MAX : f->completed;
}
static HRESULT fence_set_event(ID3D12Fence *f, u64 v, HANDLE e) {
  FakeEvent *ev = (FakeEvent *)e;
  ev->fence = f;
  ev->value = v;
  ev->armed = 1;
  return 0;
}
static unsigned fence_release(ID3D12Fence *f) {
  (void)f;
  return 0;
}
static const FenceVtbl s_fence_vtbl = {fence_completed, fence_set_event,
                                       fence_release};

static void gpu_step(void) {
  Op *op = &gpu_ops[gpu_executed++];
  if (op->kind == OP_WRITE)
    op->dst->value = op->value;
  else if (op->kind == OP_SIGNAL)
    op->fence->completed = op->fence_value;
  else {
    ID3D12Resource *s = op->src, *d = op->dst;
    REQUIRE((u64)op->pitch * s->h <= d->bytes, "copy fits its readback");
    for (u32 y = 0; y < s->h; y++) {
      memset(d->data + (size_t)y * op->pitch, s->value,
             (size_t)s->w * s->host_bpp);
      memset(d->data + (size_t)y * op->pitch + (size_t)s->w * s->host_bpp, 0xCD,
             op->pitch - (size_t)s->w * s->host_bpp);
    }
  }
}
static void gpu_run(void) {
  while (gpu_executed < gpu_submitted)
    gpu_step();
}
static void gpu_push(Op op) {
  REQUIRE(gpu_submitted < 4096, "op space");
  gpu_ops[gpu_submitted++] = op;
}

static HANDLE CreateEventA(void *a, int b, int c, void *d) {
  (void)a;
  (void)b;
  (void)c;
  (void)d;
  return calloc(1, sizeof(FakeEvent));
}
static int CloseHandle(HANDLE h) {
  free(h);
  return 1;
}
/* Blocking: the host thread sleeps while the GPU runs forward. */
static DWORD WaitForSingleObject(HANDLE h, DWORD ms) {
  (void)ms;
  FakeEvent *ev = (FakeEvent *)h;
  host_waits++;
  REQUIRE(ev->armed, "wait on an unarmed event");
  ev->armed = 0;
  if (remove_on_wait)
    gpu_removed = 1;
  if (gpu_removed)
    return WAIT_OBJECT_0; /* removal signals every fence event */
  while (ev->fence->completed < ev->value && gpu_executed < gpu_submitted)
    gpu_step();
  return ev->fence->completed >= ev->value ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
}

/* Command lists record; the queue appends their commands to the timeline. */
typedef struct ID3D12CommandAllocator ID3D12CommandAllocator;
typedef struct AllocVtbl {
  HRESULT (*Reset)(ID3D12CommandAllocator *);
  unsigned (*Release)(ID3D12CommandAllocator *);
} AllocVtbl;
struct ID3D12CommandAllocator {
  const AllocVtbl *lpVtbl;
  unsigned busy_until;
};
static HRESULT alloc_reset(ID3D12CommandAllocator *a) {
  REQUIRE(gpu_executed >= a->busy_until,
          "allocator reset while the GPU still executes its commands");
  return 0;
}
static unsigned alloc_release(ID3D12CommandAllocator *a) {
  (void)a;
  return 0;
}
static const AllocVtbl s_alloc_vtbl = {alloc_reset, alloc_release};
typedef struct ID3D12CommandList ID3D12CommandList;
typedef struct ID3D12GraphicsCommandList ID3D12GraphicsCommandList;
typedef struct ListVtbl {
  HRESULT (*Reset)(ID3D12GraphicsCommandList *, ID3D12CommandAllocator *,
                   void *);
  HRESULT (*Close)(ID3D12GraphicsCommandList *);
  void (*ResourceBarrier)(ID3D12GraphicsCommandList *, u32,
                          const D3D12_RESOURCE_BARRIER *);
  void (*CopyTextureRegion)(ID3D12GraphicsCommandList *,
                            const D3D12_TEXTURE_COPY_LOCATION *, u32, u32, u32,
                            const D3D12_TEXTURE_COPY_LOCATION *, const void *);
  unsigned (*Release)(ID3D12GraphicsCommandList *);
} ListVtbl;
struct ID3D12GraphicsCommandList {
  const ListVtbl *lpVtbl;
  ID3D12CommandAllocator *alloc;
  Op ops[8];
  unsigned count;
  int open;
  unsigned copies;
  int barrier_state;
};
static HRESULT list_reset(ID3D12GraphicsCommandList *l,
                          ID3D12CommandAllocator *a, void *p) {
  (void)p;
  REQUIRE(!l->open, "list reset while open");
  l->alloc = a;
  l->count = 0;
  l->open = 1;
  return 0;
}
static HRESULT list_close(ID3D12GraphicsCommandList *l) {
  l->open = 0;
  return 0;
}
static void list_barrier(ID3D12GraphicsCommandList *l, u32 n,
                         const D3D12_RESOURCE_BARRIER *b) {
  REQUIRE(n == 1 && l->open, "one barrier in an open list");
  if (b->Transition.StateAfter == D3D12_RESOURCE_STATE_COPY_SOURCE)
    l->barrier_state = 1;
  else {
    REQUIRE(l->barrier_state, "barrier restored");
    l->barrier_state = 0;
  }
}
static void list_copy(ID3D12GraphicsCommandList *l,
                      const D3D12_TEXTURE_COPY_LOCATION *dst, u32 x, u32 y,
                      u32 z, const D3D12_TEXTURE_COPY_LOCATION *src,
                      const void *box) {
  (void)x;
  (void)y;
  (void)z;
  (void)box;
  REQUIRE(l->open && l->count < 8, "copy in an open list");
  REQUIRE(src->pResource->surface && !dst->pResource->surface,
          "surface to readback copy");
  REQUIRE(dst->PlacedFootprint.Footprint.Width == src->pResource->w &&
              dst->PlacedFootprint.Footprint.Height == src->pResource->h,
          "copy footprint");
  Op op = {OP_COPY,
           src->pResource,
           dst->pResource,
           dst->PlacedFootprint.Footprint.RowPitch,
           0,
           NULL,
           0};
  l->ops[l->count++] = op;
  l->copies++;
}
static unsigned list_release(ID3D12GraphicsCommandList *l) {
  (void)l;
  return 0;
}
static const ListVtbl s_list_vtbl = {list_reset, list_close, list_barrier,
                                     list_copy, list_release};

typedef struct ID3D12CommandQueue ID3D12CommandQueue;
typedef struct QueueVtbl {
  void (*ExecuteCommandLists)(ID3D12CommandQueue *, u32,
                              ID3D12CommandList *const *);
  HRESULT (*Signal)(ID3D12CommandQueue *, ID3D12Fence *, u64);
} QueueVtbl;
struct ID3D12CommandQueue {
  const QueueVtbl *lpVtbl;
};
static void queue_execute(ID3D12CommandQueue *q, u32 n,
                          ID3D12CommandList *const *lists) {
  (void)q;
  for (u32 i = 0; i < n; i++) {
    ID3D12GraphicsCommandList *l = (ID3D12GraphicsCommandList *)lists[i];
    REQUIRE(!l->open, "executed list is closed");
    for (unsigned j = 0; j < l->count; j++)
      gpu_push(l->ops[j]);
    l->alloc->busy_until = gpu_submitted;
  }
}
static HRESULT queue_signal(ID3D12CommandQueue *q, ID3D12Fence *f, u64 v) {
  (void)q;
  Op op = {OP_SIGNAL, NULL, NULL, 0, 0, f, v};
  gpu_push(op);
  return 0;
}
static const QueueVtbl s_queue_vtbl = {queue_execute, queue_signal};

typedef struct ID3D12Device ID3D12Device;
typedef struct DeviceVtbl {
  HRESULT (*CreateCommittedResource)(ID3D12Device *,
                                     const D3D12_HEAP_PROPERTIES *, int,
                                     const D3D12_RESOURCE_DESC *, int,
                                     const void *, const GUID *, void **);
  HRESULT (*CreateCommandAllocator)(ID3D12Device *, int, const GUID *, void **);
  HRESULT (*CreateCommandList)(ID3D12Device *, u32, int,
                               ID3D12CommandAllocator *, void *, const GUID *,
                               void **);
  HRESULT (*CreateFence)(ID3D12Device *, u64, int, const GUID *, void **);
  HRESULT (*GetDeviceRemovedReason)(ID3D12Device *);
} DeviceVtbl;
struct ID3D12Device {
  const DeviceVtbl *lpVtbl;
};
static unsigned readbacks_created;
static HRESULT dev_resource(ID3D12Device *d, const D3D12_HEAP_PROPERTIES *hp,
                            int flags, const D3D12_RESOURCE_DESC *desc,
                            int state, const void *clear, const GUID *iid,
                            void **out) {
  (void)d;
  (void)flags;
  (void)state;
  (void)clear;
  (void)iid;
  REQUIRE(hp->Type == D3D12_HEAP_TYPE_READBACK &&
              desc->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER,
          "readback buffer");
  ID3D12Resource *r = calloc(1, sizeof *r);
  r->lpVtbl = &s_res_vtbl;
  r->bytes = desc->Width;
  r->data = malloc((size_t)r->bytes);
  memset(r->data, 0xAB, (size_t)r->bytes);
  readbacks_created++;
  *out = r;
  return 0;
}
static HRESULT dev_alloc(ID3D12Device *d, int t, const GUID *iid, void **out) {
  (void)d;
  (void)t;
  (void)iid;
  ID3D12CommandAllocator *a = calloc(1, sizeof *a);
  a->lpVtbl = &s_alloc_vtbl;
  *out = a;
  return 0;
}
static HRESULT dev_list(ID3D12Device *d, u32 m, int t,
                        ID3D12CommandAllocator *a, void *p, const GUID *iid,
                        void **out) {
  (void)d;
  (void)m;
  (void)t;
  (void)p;
  (void)iid;
  ID3D12GraphicsCommandList *l = calloc(1, sizeof *l);
  l->lpVtbl = &s_list_vtbl;
  l->alloc = a;
  l->open = 1;
  *out = l;
  return 0;
}
static HRESULT dev_fence(ID3D12Device *d, u64 v, int f, const GUID *iid,
                         void **out) {
  (void)d;
  (void)f;
  (void)iid;
  ID3D12Fence *x = calloc(1, sizeof *x);
  x->lpVtbl = &s_fence_vtbl;
  x->completed = v;
  *out = x;
  return 0;
}
static HRESULT dev_removed(ID3D12Device *d) {
  (void)d;
  return gpu_removed ? DEVICE_REMOVED : 0;
}
static const DeviceVtbl s_dev_vtbl = {dev_resource, dev_alloc, dev_list,
                                      dev_fence, dev_removed};

static HRESULT res_map(ID3D12Resource *r, u32 s, const D3D12_RANGE *range,
                       void **out) {
  (void)s;
  (void)range;
  REQUIRE(!r->surface, "only readbacks are mapped");
  for (unsigned i = gpu_executed; i < gpu_submitted; i++)
    REQUIRE(!(gpu_ops[i].kind == OP_COPY && gpu_ops[i].dst == r),
            "mapped a readback the GPU is still copying into");
  *out = r->data;
  return 0;
}

typedef struct {
  ID3D12Resource *res;
  u32 off, w, h, dxgi;
  int st;
  u32 cpu_address, cpu_pitch, cpu_format;
  u64 gpu_generation, cpu_generation;
  ID3D12Resource *cpu_readback;
} OffRT;
#define CPU_SURFACE_CAPACITY 4
static struct {
  ID3D12Device *device;
  ID3D12CommandQueue *cmd_queue;
  OffRT off_rt[CPU_SURFACE_CAPACITY];
} s_d3d;
uint8_t *vm_base;
/* The lists a fixture boots with; NULL leaves a variable unset. */
static const char *fixture_prefetch_env, *fixture_stale_env;
static const char *fixture_getenv(const char *name) {
  return !strcmp(name, "RSX_CPU_SURFACE_PREFETCH") ? fixture_prefetch_env
         : !strcmp(name, "RSX_CPU_SURFACE_STALE") ? fixture_stale_env : NULL;
}
#define getenv fixture_getenv
#include "rsx_cpu_surface_profile.h"
#include "rsx_surface_readback.h"
static u64 GetTickCount64(void) {
  static u64 ticks;
  return ++ticks;
}
static void rsx_gpu_fault_report(ID3D12Device *device) { (void)device; }

#endif

