/* RSX_PIPELINE_PRELOAD=1: the graphics pipelines of earlier sessions are made
 * at the start, by a thread of low priority.
 *
 * The render thread creates a pipeline when a draw needs it for the first time.
 * CreateGraphicsPipelineState waits for the driver, also when the driver has the
 * program in its own cache, and the first frames of a race need many pipelines
 * at once.
 *
 * What a pipeline needs is known from the session before: the bytecode of its
 * shaders is in the shader disk cache, and the state is a recipe of plain words
 * (rsx_pipeline_recipe.h). This store appends the recipe of every pipeline that
 * a draw asked for to the file "pipelines.rsx" beside the shaders. At the next
 * start its thread reads the list and makes the pipelines. A draw then finds its
 * pipeline by the recipe, that is by its content and not by a guest address.
 *
 * The render thread never waits for this thread: a pipeline that is not ready
 * yet is created as before. The store takes the recipes that draws asked for
 * last, at most three quarters of its places, so that new ones find room. A
 * recipe that no draw asked for in the last PIPELINE_STORE_SESSIONS sessions is
 * not made and leaves the file.
 *
 * The switch turns on the preload of the shader files too (RSX_SHADER_PRELOAD).
 *
 * Related work: sp00nznet/ps3recomp#932 by xuxinsss saves the cached blob of
 * each pipeline and gives it to the driver on demand. */
#include "rsx_pipeline_recipe.h"
#include "rsx_texture_fingerprint.h"   /* xxHash */

#ifndef PIPELINE_STORE_MAX
#define PIPELINE_STORE_MAX 4096u     /* pipelines, a power of two; the table has twice the places */
#endif
#ifndef PIPELINE_STORE_SESSIONS
#define PIPELINE_STORE_SESSIONS 64u
#endif
#ifndef PIPELINE_STORE_REPEATS
#define PIPELINE_STORE_REPEATS 256u     /* spare records before the file is written anew */
#endif
#ifndef PIPELINE_STORE_PROGRAMS
#define PIPELINE_STORE_PROGRAMS 1024u   /* programs with a known SHA-256, a power of two */
#endif
#define PIPELINE_STORE_FILE_MAX (64u * 1024u * 1024u)

typedef struct PipelineRecord {      /* one entry of the file */
    u32 session;                     /* the session in which a draw asked for it */
    rsx_pipeline_recipe recipe;
    u32 check;                       /* of the words before: the end of a file can be torn */
} PipelineRecord;
typedef struct PipelineHead {
    char magic[8];
    u32 words, reserved;
    unsigned char root[32];          /* SHA-256 of the serialized root signature */
} PipelineHead;
typedef struct PipelineEntry {
    rsx_pipeline_recipe recipe;
    ID3D12PipelineState* pso;        /* one reference of the store, or NULL: not made */
    u32 session;                     /* the last session in the file, 0: none */
    int asked, written;              /* by a draw of this session; its record is in the file */
} PipelineEntry;
static struct {
    SRWLOCK lock;
    int on;
    ID3D12RootSignature* root;
    PipelineHead head;
    wchar_t path[1200];
    PipelineEntry* entries;          /* PIPELINE_STORE_MAX: of the file, the last record first, then new ones */
    u32 count, session;              /* session 0: the file is not read yet */
    u32* place;                      /* twice as many: entry number + 1, 0 is empty */
    HANDLE thread, stop;
    u64 taken, created;              /* pipelines for draws: from the store, by the render thread */
} s_pipelines;

static u32 pipeline_store_sum(const void* bytes, size_t size, u32 h)
{
    const unsigned char* p = (const unsigned char*)bytes;
    for (size_t i = 0; i < size; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}
static u32 pipeline_record_check(const PipelineRecord* r) { return pipeline_store_sum(r, offsetof(PipelineRecord, check), 2166136261u); }
/* With the lock. The entry of a recipe; with add a new one when there is none.
 * NULL: not there, or the store is full. */
static PipelineEntry* pipeline_store_entry(const rsx_pipeline_recipe* recipe, int add)
{
    u32 at = pipeline_store_sum(recipe, sizeof *recipe, 2166136261u) & (2u * PIPELINE_STORE_MAX - 1u);
    for (; s_pipelines.place[at]; at = (at + 1u) & (2u * PIPELINE_STORE_MAX - 1u)) {
        PipelineEntry* e = &s_pipelines.entries[s_pipelines.place[at] - 1u];
        if (!memcmp(&e->recipe, recipe, sizeof *recipe)) return e;
    }
    if (!add || s_pipelines.count == PIPELINE_STORE_MAX) return NULL;
    PipelineEntry* e = &s_pipelines.entries[s_pipelines.count++];
    memset(e, 0, sizeof *e); e->recipe = *recipe;
    s_pipelines.place[at] = s_pipelines.count;
    return e;
}
/* Render thread. The SHA-256 of a program. Many pipelines share a program, and
 * for one that was here before only a fast hash is computed. */
static int pipeline_store_digest(const void* code, size_t bytes, unsigned char out[32])
{
    static struct { u64 hash; size_t bytes; unsigned char digest[32]; } known[PIPELINE_STORE_PROGRAMS];
    if (!code || !bytes) return 0;
    const u64 hash = XXH3_64bits(code, bytes);
    const u32 i = (u32)hash & (PIPELINE_STORE_PROGRAMS - 1u);
    if (known[i].hash != hash || known[i].bytes != bytes) {
        known[i].bytes = 0;
        if (!rsx_shader_digest(code, bytes, known[i].digest)) return 0;
        known[i].hash = hash; known[i].bytes = bytes;
    }
    memcpy(out, known[i].digest, 32);
    return 1;
}
/* Render thread. The recipe of a description; 0 when the store is off or does
 * not know such a pipeline. */
static int pipeline_store_recipe(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, rsx_pipeline_recipe* recipe)
{
    unsigned char vs[32], ps[32];
    return s_pipelines.on && d->pRootSignature == s_pipelines.root &&
        pipeline_store_digest(d->VS.pShaderBytecode, d->VS.BytecodeLength, vs) &&
        pipeline_store_digest(d->PS.pShaderBytecode, d->PS.BytecodeLength, ps) && rsx_pipeline_recipe_of(d, vs, ps, recipe);
}
/* Render thread. A pipeline that is ready, with a reference for the caller, or NULL. */
static ID3D12PipelineState* pipeline_store_take(const rsx_pipeline_recipe* recipe)
{
    ID3D12PipelineState* pso = NULL;
    AcquireSRWLockExclusive(&s_pipelines.lock);
    PipelineEntry* e = pipeline_store_entry(recipe, 0);
    if (e && e->pso) { pso = e->pso; pso->lpVtbl->AddRef(pso); e->asked = 1; s_pipelines.taken++; }
    ReleaseSRWLockExclusive(&s_pipelines.lock);
    return pso;
}
/* Render thread, after it created a pipeline for a draw. */
static void pipeline_store_keep(const rsx_pipeline_recipe* recipe, ID3D12PipelineState* pso)
{
    AcquireSRWLockExclusive(&s_pipelines.lock);
    s_pipelines.created++;
    PipelineEntry* e = pipeline_store_entry(recipe, 1);
    if (e) { e->asked = 1; if (!e->pso) { pso->lpVtbl->AddRef(pso); e->pso = pso; } }
    ReleaseSRWLockExclusive(&s_pipelines.lock);
}

static int pipeline_store_write_all(HANDLE file, const void* bytes, size_t size)
{
    DWORD done = 0;
    return size <= MAXDWORD && WriteFile(file, bytes, (DWORD)size, &done, NULL) && done == (DWORD)size;
}
/* The thread. Appends the recipes that draws asked for since the last call. */
static void pipeline_store_append(void)
{
    enum { CHUNK = 32 };
    PipelineRecord* out = (PipelineRecord*)malloc(CHUNK * sizeof *out);
    HANDLE file = INVALID_HANDLE_VALUE;
    for (u32 at = 0; out;) {
        u32 n = 0;
        AcquireSRWLockExclusive(&s_pipelines.lock);
        for (; at < s_pipelines.count && n < CHUNK; at++) {
            PipelineEntry* e = &s_pipelines.entries[at];
            if (!e->asked || e->written) continue;
            e->written = 1; out[n].session = s_pipelines.session; out[n].recipe = e->recipe; n++;
        }
        ReleaseSRWLockExclusive(&s_pipelines.lock);
        if (!n) break;
        for (u32 i = 0; i < n; i++) out[i].check = pipeline_record_check(&out[i]);
        if (file == INVALID_HANDLE_VALUE)
            file = CreateFileW(s_pipelines.path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (file == INVALID_HANDLE_VALUE || !pipeline_store_write_all(file, out, n * sizeof *out)) break;   /* no file: the next session makes them on demand */
    }
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    free(out);
}
/* The thread. Writes the file anew: the recipes that stay, each once, in the
 * order of the old file. */
static void pipeline_store_rewrite(void)
{
    wchar_t temporary[1210]; _snwprintf(temporary, 1210, L"%ls.tmp", s_pipelines.path);
    HANDLE file = CreateFileW(temporary, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file == INVALID_HANDLE_VALUE) return;
    int ok = pipeline_store_write_all(file, &s_pipelines.head, sizeof s_pipelines.head);
    AcquireSRWLockShared(&s_pipelines.lock);
    u32 i = s_pipelines.count;
    ReleaseSRWLockShared(&s_pipelines.lock);
    while (ok && i-- > 0) {
        PipelineRecord r;
        AcquireSRWLockShared(&s_pipelines.lock);
        r.session = s_pipelines.entries[i].session; r.recipe = s_pipelines.entries[i].recipe;
        ReleaseSRWLockShared(&s_pipelines.lock);
        if (!r.session) continue;        /* new in this session: append writes it */
        r.check = pipeline_record_check(&r);
        ok = pipeline_store_write_all(file, &r, sizeof r);
    }
    CloseHandle(file);
    if (!ok || !MoveFileExW(temporary, s_pipelines.path, MOVEFILE_REPLACE_EXISTING)) DeleteFileW(temporary);
}
/* The thread. Reads the list and gives the number of recipes to make. */
static u32 pipeline_store_read(void)
{
    unsigned char* bytes = NULL; size_t size = 0; u32 newest = 0, records = 0, kept = 0;
    HANDLE file = CreateFileW(s_pipelines.path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER length; DWORD got = 0;
        if (GetFileSizeEx(file, &length) && length.QuadPart > (LONGLONG)sizeof(PipelineHead) && length.QuadPart <= PIPELINE_STORE_FILE_MAX &&
            (bytes = (unsigned char*)malloc((size_t)length.QuadPart)) != NULL &&
            ReadFile(file, bytes, (DWORD)length.QuadPart, &got, NULL) && !memcmp(bytes, &s_pipelines.head, sizeof s_pipelines.head))
            size = got;
        CloseHandle(file);
    }
    PipelineRecord r;
    const u32 count = size > sizeof(PipelineHead) ? (u32)((size - sizeof(PipelineHead)) / sizeof r) : 0u;
    for (u32 i = 0; i < count; i++) {
        memcpy(&r, bytes + sizeof(PipelineHead) + (size_t)i * sizeof r, sizeof r);
        if (r.check != pipeline_record_check(&r)) continue;
        records++; if (r.session > newest) newest = r.session;
    }
    AcquireSRWLockExclusive(&s_pipelines.lock);
    s_pipelines.session = newest + 1u;
    for (u32 i = count; i-- > 0 && s_pipelines.count < PIPELINE_STORE_MAX - PIPELINE_STORE_MAX / 4u;) {
        memcpy(&r, bytes + sizeof(PipelineHead) + (size_t)i * sizeof r, sizeof r);
        if (r.check != pipeline_record_check(&r) || r.session + PIPELINE_STORE_SESSIONS < s_pipelines.session) continue;
        PipelineEntry* e = pipeline_store_entry(&r.recipe, 1);
        if (!e) break;
        if (!e->session) kept++;
        if (r.session > e->session) e->session = r.session;
    }
    ReleaseSRWLockExclusive(&s_pipelines.lock);
    free(bytes);
    /* A new list, one for another root signature, a torn end, or mostly repeats: */
    if (!count || records != count || (size - sizeof(PipelineHead)) % sizeof r || records > 2u * kept + PIPELINE_STORE_REPEATS) pipeline_store_rewrite();
    return kept;
}
/* The thread. Makes the pipeline of a recipe, or returns NULL. */
static ID3D12PipelineState* pipeline_store_make(const rsx_pipeline_recipe* recipe)
{
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d; D3D12_INPUT_ELEMENT_DESC elements[RSX_PIPELINE_ELEMENTS];
    void *vs = NULL, *ps = NULL; ID3D12PipelineState* pso = NULL;
    if (rsx_pipeline_recipe_desc(recipe, &d, elements) &&
        rsx_shader_disk_payload(&s_shader_disk, (const unsigned char*)recipe->word, &vs, &d.VS.BytecodeLength) &&
        rsx_shader_disk_payload(&s_shader_disk, (const unsigned char*)(recipe->word + 8), &ps, &d.PS.BytecodeLength)) {
        d.pRootSignature = s_pipelines.root; d.VS.pShaderBytecode = vs; d.PS.pShaderBytecode = ps;
        if (FAILED(s_d3d.device->lpVtbl->CreateGraphicsPipelineState(s_d3d.device, &d, &IID_ID3D12PipelineState, (void**)&pso))) pso = NULL;
    }
    free(vs); free(ps);
    return pso;
}
/* The thread. One pass over the recipes of the file: those of the last session,
 * or the older ones. They are in the table from the end of the file, so the pass
 * goes in the order in which draws asked for them. */
static void pipeline_store_pass(int older, u32* made, u32* left)
{
    AcquireSRWLockShared(&s_pipelines.lock);
    u32 i = s_pipelines.count;
    ReleaseSRWLockShared(&s_pipelines.lock);
    while (i-- > 0 && WaitForSingleObject(s_pipelines.stop, 0) == WAIT_TIMEOUT) {
        rsx_pipeline_recipe recipe;
        AcquireSRWLockShared(&s_pipelines.lock);
        const PipelineEntry* e = &s_pipelines.entries[i];
        const int wanted = e->session && !e->pso && (e->session + 1u != s_pipelines.session) == older;
        recipe = e->recipe;
        ReleaseSRWLockShared(&s_pipelines.lock);
        if (!wanted) continue;
        ID3D12PipelineState* pso = pipeline_store_make(&recipe);
        if (!pso) { ++*left; continue; }
        ++*made;
        AcquireSRWLockExclusive(&s_pipelines.lock);
        if (!s_pipelines.entries[i].pso) { s_pipelines.entries[i].pso = pso; pso = NULL; }
        ReleaseSRWLockExclusive(&s_pipelines.lock);
        if (pso) pso->lpVtbl->Release(pso);      /* a draw was faster */
    }
}
static DWORD WINAPI pipeline_store_main(LPVOID unused)
{
    (void)unused;
    const double begin = perf_now();
    const HANDLE files[2] = { s_pipelines.stop, s_shader_preloaded };
    if (WaitForMultipleObjects(2, files, FALSE, INFINITE) != WAIT_OBJECT_0 + 1u) return 0;
    const u32 recipes = pipeline_store_read();
    u32 made = 0, left = 0;
    pipeline_store_pass(0, &made, &left);
    pipeline_store_pass(1, &made, &left);
    fprintf(stderr, "[PIPELINEPRELOAD] recipes=%u made=%u left=%u ms=%.0f\n", recipes, made, left, (perf_now() - begin) * 1000.0);
    while (WaitForSingleObject(s_pipelines.stop, 1000) == WAIT_TIMEOUT) pipeline_store_append();
    pipeline_store_append();
    return 0;
}
/* After the root signature exists. */
static void pipeline_store_start(ID3D12RootSignature* root, const void* serialized, size_t bytes)
{
    const char* e = getenv("RSX_PIPELINE_PRELOAD");
    if (!e || strcmp(e, "1") != 0 || s_pipelines.on || !root) return;
    shader_disk_ready();
    if (!s_shader_disk.enabled || !s_shader_preloaded || !rsx_shader_digest(serialized, bytes, s_pipelines.head.root)) return;
    memcpy(s_pipelines.head.magic, "RSXPIPE1", 8); s_pipelines.head.words = RSX_PIPELINE_WORDS;
    _snwprintf(s_pipelines.path, 1200, L"%ls\\pipelines.rsx", s_shader_disk.directory);
    s_pipelines.entries = (PipelineEntry*)calloc(PIPELINE_STORE_MAX, sizeof *s_pipelines.entries);
    s_pipelines.place = (u32*)calloc(2u * PIPELINE_STORE_MAX, sizeof *s_pipelines.place);
    s_pipelines.stop = CreateEventA(NULL, TRUE, FALSE, NULL);
    InitializeSRWLock(&s_pipelines.lock);
    s_pipelines.root = root;
    if (!s_pipelines.entries || !s_pipelines.place || !s_pipelines.stop) return;
    s_pipelines.on = 1;
    s_pipelines.thread = CreateThread(NULL, 0, pipeline_store_main, NULL, 0, NULL);
    if (s_pipelines.thread) SetThreadPriority(s_pipelines.thread, THREAD_PRIORITY_BELOW_NORMAL);
}
/* Before the device goes. */
static void pipeline_store_shutdown(void)
{
    if (!s_pipelines.on) return;
    if (s_pipelines.thread) { SetEvent(s_pipelines.stop); WaitForSingleObject(s_pipelines.thread, INFINITE); CloseHandle(s_pipelines.thread); }
    for (u32 i = 0; i < s_pipelines.count; i++)
        if (s_pipelines.entries[i].pso) s_pipelines.entries[i].pso->lpVtbl->Release(s_pipelines.entries[i].pso);
    fprintf(stderr, "[PIPELINEPRELOAD] for draws: %llu ready, %llu created\n", (unsigned long long)s_pipelines.taken, (unsigned long long)s_pipelines.created);
    CloseHandle(s_pipelines.stop); free(s_pipelines.entries); free(s_pipelines.place);
    memset(&s_pipelines, 0, sizeof s_pipelines);
}
