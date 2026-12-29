/* RSX_HEAP_POOL=1: textures, colour targets and their upload and readback
 * buffers get a place in a heap that exists already.
 *
 * A committed resource brings its own memory. The driver then maps that memory
 * for the graphics card, and CreateCommittedResource waits for it: 0.15 to
 * 0.85 ms for a texture, 0.10 to 0.22 ms for its upload buffer (RTX 4070
 * SUPER), and up to 50 ms for the 64 MiB of a mud map. A race starts with many
 * new textures and targets in a few frames, and the mud maps come while the
 * race runs. A resource that is placed in an existing heap needs 0.003 to
 * 0.011 ms.
 *
 * heap_pool_create takes the arguments of CreateCommittedResource. The caller
 * owns the resource as before and releases it with Release, when the card does
 * not use it any more. The range of the heap goes back to the pool when the
 * resource is destroyed: a private data interface of the resource carries it.
 *
 * What the pool does not take, gets a committed resource: a depth target, a
 * multisampled texture, and everything that is larger than a heap.
 *
 * A worker keeps one unused heap ready for each class, so that the render
 * thread waits for no heap, also for a resource as large as one. Heaps stay for
 * the whole run: the next track uses the ranges again.
 *
 * A placed resource can hold bytes of an earlier resource, a committed one
 * holds zeros. So the caller marks the change of the owner for the card
 * (heap_pool_first_use) and then writes every texel before the first use: it
 * copies the guest bytes or clears the target.
 *
 * Reference: sp00nznet/ps3recomp pull request #931 by xuxinsss pools small
 * block-compressed textures in eight heaps, and #579 by rigaz29 stages textures
 * in one shared upload ring. This file shares the idea, not the code. */
#include "rsx_heap_map.h"

#define HEAP_POOL_HEAPS 128u         /* for each class: 4 GiB or more */
enum { HEAP_POOL_TEXTURE, HEAP_POOL_TARGET, HEAP_POOL_UPLOAD, HEAP_POOL_READBACK, HEAP_POOL_CLASSES };
/* The units of one heap: 64 MiB of video memory, 32 MiB of system memory. */
static const u32 s_heap_pool_units[HEAP_POOL_CLASSES] = { RSX_HEAP_UNITS, RSX_HEAP_UNITS, RSX_HEAP_UNITS / 2u, RSX_HEAP_UNITS / 2u };

typedef struct HeapPoolHeap { ID3D12Heap* heap; rsx_heap_map map; } HeapPoolHeap;
typedef struct HeapPoolRange {       /* the private data of one placed resource */
    IUnknownVtbl* lpVtbl;
    LONG references;
    HeapPoolHeap* heap;
    u32 first, units;
} HeapPoolRange;
static struct {
    SRWLOCK lock;                    /* the maps and the counts */
    HeapPoolHeap* heaps[HEAP_POOL_CLASSES][HEAP_POOL_HEAPS];
    u32 count[HEAP_POOL_CLASSES];
    ID3D12Heap* volatile spare[HEAP_POOL_CLASSES];   /* the next heap, from the worker */
    volatile LONG refused[HEAP_POOL_CLASSES];        /* the worker got no heap */
    HANDLE worker, wake;
    volatile LONG stop;
    int on;
    u64 placed, committed, waited;   /* for the [HEAPPOOL] lines; waited: no unused heap was ready */
} s_heap_pool;
/* {1C1F6B3E-4C0D-4B7E-9C1B-6B7A6A0D5E21} */
static const GUID s_heap_pool_key = { 0x1c1f6b3e, 0x4c0d, 0x4b7e, { 0x9c, 0x1b, 0x6b, 0x7a, 0x6a, 0x0d, 0x5e, 0x21 } };

static HRESULT STDMETHODCALLTYPE heap_pool_range_query(IUnknown* self, REFIID id, void** out)
{
    if (!out) return E_POINTER;
    *out = NULL;
    if (!IsEqualGUID(id, &IID_IUnknown)) return E_NOINTERFACE;
    *out = self; self->lpVtbl->AddRef(self);
    return S_OK;
}
static ULONG STDMETHODCALLTYPE heap_pool_range_add(IUnknown* self)
{
    return (ULONG)InterlockedIncrement(&((HeapPoolRange*)self)->references);
}
static ULONG STDMETHODCALLTYPE heap_pool_range_release(IUnknown* self)
{
    HeapPoolRange* range = (HeapPoolRange*)self;
    const LONG left = InterlockedDecrement(&range->references);
    if (left) return (ULONG)left;
    AcquireSRWLockExclusive(&s_heap_pool.lock);
    const int given = rsx_heap_map_give(&range->heap->map, range->first, range->units);
    ReleaseSRWLockExclusive(&s_heap_pool.lock);
    if (!given) { fprintf(stderr, "[HEAPPOOL] a range came back twice: unit %u, %u units\n", range->first, range->units); abort(); }
    free(range);
    return 0;
}
static IUnknownVtbl s_heap_pool_range_vtbl = { heap_pool_range_query, heap_pool_range_add, heap_pool_range_release };

static ID3D12Heap* heap_pool_new_heap(int kind)
{
    D3D12_HEAP_DESC hd = {0};
    hd.SizeInBytes = (u64)s_heap_pool_units[kind] * RSX_HEAP_UNIT;
    hd.Properties.Type = kind == HEAP_POOL_UPLOAD ? D3D12_HEAP_TYPE_UPLOAD
                       : kind == HEAP_POOL_READBACK ? D3D12_HEAP_TYPE_READBACK : D3D12_HEAP_TYPE_DEFAULT;
    hd.Flags = kind == HEAP_POOL_TEXTURE ? D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES
             : kind == HEAP_POOL_TARGET ? D3D12_HEAP_FLAG_ALLOW_ONLY_RT_DS_TEXTURES
                                        : D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS;
    ID3D12Heap* heap = NULL;
    const HRESULT hr = s_d3d.device->lpVtbl->CreateHeap(s_d3d.device, &hd, &IID_ID3D12Heap, (void**)&heap);
    if (SUCCEEDED(hr) && heap) return heap;
    { static LONG told; if (InterlockedIncrement(&told) <= 4)
        fprintf(stderr, "[HEAPPOOL] no heap of class %d: 0x%08lX\n", kind, (unsigned long)hr); }
    return NULL;
}
static DWORD WINAPI heap_pool_worker(LPVOID unused)
{
    (void)unused;
    while (WaitForSingleObject(s_heap_pool.wake, INFINITE) == WAIT_OBJECT_0 && !s_heap_pool.stop) {
        for (int kind = 0; kind < HEAP_POOL_CLASSES; kind++) {
            if (s_heap_pool.spare[kind] || s_heap_pool.refused[kind]) continue;
            ID3D12Heap* heap = heap_pool_new_heap(kind);
            if (heap) InterlockedExchangePointer((void* volatile*)&s_heap_pool.spare[kind], heap);
            else InterlockedExchange(&s_heap_pool.refused[kind], 1);     /* no memory: only a new resource asks again */
        }
    }
    return 0;
}
/* Called with the lock. Adds a heap to the class: 1 when it did. */
static int heap_pool_grow(int kind)
{
    if (s_heap_pool.count[kind] == HEAP_POOL_HEAPS) return 0;
    ID3D12Heap* heap = (ID3D12Heap*)InterlockedExchangePointer((void* volatile*)&s_heap_pool.spare[kind], NULL);
    if (!heap) { heap = heap_pool_new_heap(kind); s_heap_pool.waited++; }
    HeapPoolHeap* h = heap ? (HeapPoolHeap*)malloc(sizeof *h) : NULL;
    if (!h) { if (heap) heap->lpVtbl->Release(heap); return 0; }
    h->heap = heap; rsx_heap_map_init(&h->map, s_heap_pool_units[kind]);
    s_heap_pool.heaps[kind][s_heap_pool.count[kind]++] = h;
    InterlockedExchange(&s_heap_pool.refused[kind], 0);
    if (s_heap_pool.wake) SetEvent(s_heap_pool.wake);                    /* the next unused heap */
    return 1;
}
static void heap_pool_init(void)
{
    const char* e = getenv("RSX_HEAP_POOL");
    if (!e || strcmp(e, "1") != 0 || s_heap_pool.on) return;
    InitializeSRWLock(&s_heap_pool.lock);
    s_heap_pool.on = 1;
    s_heap_pool.wake = CreateEventA(NULL, FALSE, TRUE, NULL);           /* set: the first heaps */
    s_heap_pool.worker = s_heap_pool.wake ? CreateThread(NULL, 0, heap_pool_worker, NULL, 0, NULL) : NULL;
    fprintf(stderr, "[HEAPPOOL] RSX_HEAP_POOL=1: heaps of %u MiB, of %u MiB for buffers%s\n",
            s_heap_pool_units[HEAP_POOL_TEXTURE] / 16u, s_heap_pool_units[HEAP_POOL_UPLOAD] / 16u,
            s_heap_pool.worker ? "" : ", no worker");
}
static int heap_pool_class(const D3D12_HEAP_PROPERTIES* hp, const D3D12_RESOURCE_DESC* d)
{
    if (d->SampleDesc.Count != 1) return -1;
    if (d->Dimension == D3D12_RESOURCE_DIMENSION_BUFFER)
        return hp->Type == D3D12_HEAP_TYPE_UPLOAD ? HEAP_POOL_UPLOAD : hp->Type == D3D12_HEAP_TYPE_READBACK ? HEAP_POOL_READBACK : -1;
    if (hp->Type != D3D12_HEAP_TYPE_DEFAULT || (d->Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) return -1;
    return d->Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET ? HEAP_POOL_TARGET : HEAP_POOL_TEXTURE;
}
/* As CreateCommittedResource. *placed, when not NULL, tells whether the
 * resource shares a heap: the caller then records heap_pool_first_use. */
static HRESULT heap_pool_create(const D3D12_HEAP_PROPERTIES* hp, const D3D12_RESOURCE_DESC* d,
        D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear, ID3D12Resource** out, int* placed)
{
    if (placed) *placed = 0;
    const int kind = s_heap_pool.on ? heap_pool_class(hp, d) : -1;
    if (kind >= 0) {
        D3D12_RESOURCE_ALLOCATION_INFO need;
        s_d3d.device->lpVtbl->GetResourceAllocationInfo(s_d3d.device, &need, 0, 1, d);
        const u32 units = need.Alignment <= RSX_HEAP_UNIT ? rsx_heap_map_units(need.SizeInBytes, s_heap_pool_units[kind]) : 0u;
        HeapPoolRange* range = units ? (HeapPoolRange*)malloc(sizeof *range) : NULL;
        int first = -1;
        if (range) {
            AcquireSRWLockExclusive(&s_heap_pool.lock);
            const u32 before = s_heap_pool.count[kind];
            for (int tries = 0; first < 0 && tries < 2; tries++) {
                for (u32 i = 0; first < 0 && i < s_heap_pool.count[kind]; i++) {
                    range->heap = s_heap_pool.heaps[kind][i];
                    first = rsx_heap_map_take(&range->heap->map, units);
                }
                if (first < 0 && !heap_pool_grow(kind)) break;
            }
            const u32 count = s_heap_pool.count[kind];
            ReleaseSRWLockExclusive(&s_heap_pool.lock);
            if (count != before)
                fprintf(stderr, "[HEAPPOOL] class=%d heaps=%u placed=%llu committed=%llu waited=%llu\n", kind, count,
                        (unsigned long long)s_heap_pool.placed, (unsigned long long)s_heap_pool.committed,
                        (unsigned long long)s_heap_pool.waited);
        }
        if (first >= 0) {
            range->lpVtbl = &s_heap_pool_range_vtbl; range->references = 1;
            range->first = (u32)first; range->units = units;
            HRESULT hr = s_d3d.device->lpVtbl->CreatePlacedResource(s_d3d.device, range->heap->heap,
                    (u64)range->first * RSX_HEAP_UNIT, d, state, clear, &IID_ID3D12Resource, (void**)out);
            if (SUCCEEDED(hr) && *out) {
                /* The resource holds the range from here on. */
                hr = (*out)->lpVtbl->SetPrivateDataInterface(*out, &s_heap_pool_key, (IUnknown*)range);
                if (SUCCEEDED(hr)) {
                    heap_pool_range_release((IUnknown*)range);
                    s_heap_pool.placed++;
                    if (placed) *placed = 1;
                    return S_OK;
                }
                (*out)->lpVtbl->Release(*out);
            }
            *out = NULL;
            heap_pool_range_release((IUnknown*)range);       /* gives the range back */
        } else free(range);
    }
    s_heap_pool.committed++;
    return s_d3d.device->lpVtbl->CreateCommittedResource(s_d3d.device, hp, D3D12_HEAP_FLAG_NONE, d, state, clear,
                                                         &IID_ID3D12Resource, (void**)out);
}
/* Records on the command list that the bytes belong to this resource now. */
static void heap_pool_first_use(ID3D12Resource* resource)
{
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    b.Aliasing.pResourceAfter = resource;
    s_d3d.cmd_list->lpVtbl->ResourceBarrier(s_d3d.cmd_list, 1, &b);
}
/* After every resource is released, before the device is. */
static void heap_pool_shutdown(void)
{
    if (!s_heap_pool.on) return;
    s_heap_pool.on = 0;
    if (s_heap_pool.worker) {
        InterlockedExchange(&s_heap_pool.stop, 1);
        SetEvent(s_heap_pool.wake);
        WaitForSingleObject(s_heap_pool.worker, INFINITE);
        CloseHandle(s_heap_pool.worker); s_heap_pool.worker = NULL;
    }
    if (s_heap_pool.wake) { CloseHandle(s_heap_pool.wake); s_heap_pool.wake = NULL; }
    for (int kind = 0; kind < HEAP_POOL_CLASSES; kind++) {
        ID3D12Heap* spare = (ID3D12Heap*)InterlockedExchangePointer((void* volatile*)&s_heap_pool.spare[kind], NULL);
        if (spare) spare->lpVtbl->Release(spare);
        /* The map stays: a resource that outlives the backend still gives its range back. */
        for (u32 i = 0; i < s_heap_pool.count[kind]; i++) { ID3D12Heap* heap = s_heap_pool.heaps[kind][i]->heap; heap->lpVtbl->Release(heap); }
        s_heap_pool.count[kind] = 0; s_heap_pool.refused[kind] = 0;
    }
    s_heap_pool.stop = 0;
}
