/* Fragment and vertex programs that the title loads can be compiled before their first
 * draw. The title-side hook calls rsx_shader_prepare_fragment() or
 * rsx_shader_prepare_vertex() with the raw microcode; low-priority workers translate it, compile it and store the
 * bytecode in the checked disk cache. The renderer still owns the bytecode
 * cache, every PSO and every device object: it finds the result as an ordinary
 * disk hit. The caller names the cube and 3D units and, if the program reads a
 * shadow map, the depth view that the renderer will use. A program whose draw
 * state gives another HLSL text (alpha test, texel-space coordinates, aliases,
 * another depth view) compiles as before.
 * Each program then goes to the driver, too (rsx_shader_prepare_driver.h).
 * RSX_SHADER_PREPARE=1 enables it; it needs the disk cache. */
#ifndef RSX_SHADER_PREPARE_BACKEND_H
#define RSX_SHADER_PREPARE_BACKEND_H
#include "rsx_shader_disk_backend.h"
#include "rsx_fp_decompiler.h"
#include "rsx_vp_decompiler.h"
#include "rsx_fxc_pool.h"
#include "rsx_depth_sample.h"
#include "rsx_fp_text_store.h"
#define RSX_SHADER_PREPARE_THREADS_MAX 16
#define RSX_SHADER_PREPARE_UCODE 16384u        /* the decompiler limit of the renderer */
#define RSX_SHADER_PREPARE_SEEN 8192u          /* power of two */
#define RSX_SHADER_PREPARE_HLSL (256u*1024u)
#define RSX_SHADER_PREPARE_WAIT_MS 2000u
/* A depth texture read with a comparison sampler. width 0 = none. */
typedef struct {u32 unit,width,height,resource_width,resource_height;} rsx_shader_prepare_depth;
typedef struct shader_prepare_job {
    struct shader_prepare_job* next;uint64_t id;u32 ctrl,cube_mask,bytes;
    u32 vertex,slot; /* a vertex program and the store slot it is linked for */
    rsx_shader_prepare_depth depth;unsigned char ucode[1];
} shader_prepare_job;
/* The kept texts (rsx_fp_text_store.h). Workers and the renderer use them. */
static SRWLOCK s_fp_text_lock=SRWLOCK_INIT;
static rsx_fp_text_store s_fp_text;
static unsigned long long s_fp_text_compared,s_fp_text_mismatches; /* renderer only */
static unsigned long long s_fp_text_submits,s_fp_text_code_compared;
/* The renderer advances this after disk removal or a text repair. A worker
 * records it before translation and checks it under the store lock. */
static uint64_t s_fp_text_generation;
static int fp_text_mode(void) /* 0 off, 1 on, 2 verify */
{
    static __declspec(thread) int mode=-1;
    if(mode<0){const char* e=getenv("RSX_FP_TEXT_STORE");mode=e && !strcmp(e,"verify")?2:e && !strcmp(e,"1");}
    return mode;
}
static void fp_text_reject(const char* text,size_t length)
{
    if(!fp_text_mode())return;
    AcquireSRWLockExclusive(&s_fp_text_lock);
    ++s_fp_text_generation;
    rsx_fp_text_remove_code(&s_fp_text,text,length);
    ReleaseSRWLockExclusive(&s_fp_text_lock);
}
static void fp_text_repair(const rsx_fp_text_key* key,const u8* program,u32 bytes,const char* text,
                           int instructions,u32 sampler_mask)
{
    AcquireSRWLockExclusive(&s_fp_text_lock);
    ++s_fp_text_generation;
    rsx_fp_text_put(&s_fp_text,key,program,bytes,text,instructions,sampler_mask,NULL,0,1);
    ReleaseSRWLockExclusive(&s_fp_text_lock);
}
static void fp_text_keep(const rsx_fp_text_key* key,const u8* program,u32 bytes,const char* text,
                         int instructions,u32 sampler_mask,const void* code,size_t code_bytes,
                         const uint64_t* worker_generation)
{
    if(!fp_text_mode())return;
    AcquireSRWLockExclusive(&s_fp_text_lock);
    /* In verify mode the translation itself may have changed during the job. */
    if(worker_generation && *worker_generation!=s_fp_text_generation){
        if(fp_text_mode()==2){ReleaseSRWLockExclusive(&s_fp_text_lock);return;}
        code=NULL;
    }
    rsx_fp_text_put(&s_fp_text,key,program,bytes,text,instructions,sampler_mask,code,code_bytes,0);
    static int reported_limit;
    if(!reported_limit && (s_fp_text.count==RSX_FP_TEXT_ENTRIES || s_fp_text.bytes==RSX_FP_TEXT_BYTES ||
                           s_fp_text.evicted || s_fp_text.refused)){
        reported_limit=1;
        fprintf(stderr,"[FPTEXT] limits programs=%u bytes=%llu evicted=%llu refused=%llu\n",
            (unsigned)RSX_FP_TEXT_ENTRIES,(unsigned long long)RSX_FP_TEXT_BYTES,s_fp_text.evicted,s_fp_text.refused);
    }
    ReleaseSRWLockExclusive(&s_fp_text_lock);
}
static int fp_text_load(const rsx_fp_text_key* key,const u8* program,u32 bytes,char* text,size_t capacity,
                        u32* sampler_mask,void** code,size_t* code_bytes)
{
    if(!fp_text_mode())return 0;
    AcquireSRWLockExclusive(&s_fp_text_lock);
    int n=rsx_fp_text_get(&s_fp_text,key,program,bytes,text,capacity,sampler_mask,code,code_bytes);
    ReleaseSRWLockExclusive(&s_fp_text_lock);
    return n;
}
/* RSX_SHADER_CACHE_STATS=1: a program without a kept text, and what is kept of it. */
static void fp_text_miss(const rsx_fp_text_key* key,u32 fp,u32 used,u32 depth_units)
{
    unsigned same=0;const rsx_fp_text_key* other=NULL;
    if(!fp_text_mode() || !shader_cache_stats())return;
    AcquireSRWLockExclusive(&s_fp_text_lock);
    for(unsigned i=0;i<s_fp_text.count;i++)
        if(s_fp_text.entries[i]->key.structural==key->structural){same++;other=&s_fp_text.entries[i]->key;}
    fprintf(stderr,"[FPTEXT] miss fp=0x%08X hash=%016llX units=0x%X ctrl=0x%X cube=0x%X depth=0x%X; kept %u",fp,
        (unsigned long long)key->structural,used,rsx_fp_text_control(key->ctrl),key->cube_mask,depth_units,same);
    if(other)fprintf(stderr," (ctrl=0x%X cube=0x%X depth view %s)",other->ctrl,other->cube_mask,
        other->depth_key==key->depth_key?"equal":other->depth_key?"differs":"none");
    fputc(10,stderr);
    ReleaseSRWLockExclusive(&s_fp_text_lock);
}
static void fp_text_report(void)
{
    if(!fp_text_mode())return;
    AcquireSRWLockExclusive(&s_fp_text_lock);
    fprintf(stderr,"[FPTEXT] programs=%u bytes=%llu hits=%llu code_hits=%llu misses=%llu evicted=%llu refused=%llu"
        " compared=%llu mismatches=%llu code_compared=%llu\n",s_fp_text.count,(unsigned long long)s_fp_text.bytes,
        s_fp_text.hits,s_fp_text_submits,s_fp_text.misses,s_fp_text.evicted,s_fp_text.refused,
        s_fp_text_compared,s_fp_text_mismatches,s_fp_text_code_compared);
    ReleaseSRWLockExclusive(&s_fp_text_lock);
}
static struct {
    CRITICAL_SECTION lock;CONDITION_VARIABLE work,done;
    HANDLE threads[RSX_SHADER_PREPARE_THREADS_MAX];
    _Atomic unsigned count; /* Publish the worker handles and lock together. */
    unsigned stopping,busy;
    struct {shader_prepare_job *head,*tail;} list[2]; /* 1: found ahead of time, waits for all of 0 */
    uint64_t compiling[RSX_SHADER_PREPARE_THREADS_MAX]; /* key hash, 0 = none */
    uint64_t seen[RSX_SHADER_PREPARE_SEEN];unsigned seen_count;
    unsigned queued,cached,compiled,failed,waits;
    int (*driver)(const void* code,size_t bytes,int vertex,u32 inputs);unsigned driver_programs,driver_failed;
} s_shader_prepare;
static int s_shader_prepare_ended; /* no worker is left */
static INIT_ONCE s_shader_prepare_once=INIT_ONCE_STATIC_INIT;
static _Thread_local int s_shader_prepare_ahead;

static uint64_t shader_prepare_nonzero(uint64_t v){ return v?v:1u; }
/* 1 = the program was not seen before. A full table refuses new programs. */
static int shader_prepare_remember(uint64_t id)
{
    id=shader_prepare_nonzero(id);
    for(unsigned i=(unsigned)(id^(id>>32)),n=0;n<RSX_SHADER_PREPARE_SEEN;i++,n++){
        uint64_t* slot=&s_shader_prepare.seen[i&(RSX_SHADER_PREPARE_SEEN-1u)];
        if(*slot==id)return 0;
        if(!*slot){
            const unsigned limit=RSX_SHADER_PREPARE_SEEN*3u/4u;
            if(s_shader_prepare.seen_count>=limit)return 0;
            *slot=id;
            if(++s_shader_prepare.seen_count==limit)
                fprintf(stderr,"[SHADERPREP] program limit=%u; new programs compile at draw\n",limit);
            return 1;
        }
    }
    return 0;
}
static uint64_t shader_prepare_id(uint64_t structural,u32 ctrl,u32 cube_mask,int depth)
{
    const u32 control=fp_text_mode()?rsx_fp_text_control(ctrl):(ctrl&0x4Eu);
    return structural^(depth?0x165667B19E3779F9ull:0u)^((uint64_t)control*0x9E3779B97F4A7C15ull)^((uint64_t)cube_mask*0xC2B2AE3D27D4EB4Full);
}

static int vp_compact_on(void);
/* The HLSL text of a vertex program, for the renderer and the workers.
 * Branch targets are absolute store slots; `slot` is where the program starts.
 * *input_mask gets the inputs that the text declares. Returns the number of
 * instructions, or <= 0. */
static int vp_renderer_text(const u8* ucode,u32 bytes,u32 slot,char* hlsl,u32 capacity,u32* input_mask)
{
    rsx_vp_set_branch_base(slot);
    *input_mask=0xFFFFu;
    /* Declare only the inputs the program reads when that set is exact; the
     * input layout and the uploads carry the same slots (vp_layout_begin). */
    rsx_vp_input_analysis an;
    if(vp_compact_on() && rsx_vp_analyze_inputs(ucode,bytes,&an)>0 && an.exact)*input_mask=an.input_mask&0xFFFFu;
    return *input_mask==0xFFFFu ? rsx_vp_decompile(ucode,bytes,hlsl,capacity)
                                : rsx_vp_decompile_compact_ex(ucode,bytes,0u,*input_mask,hlsl,capacity);
}
static int shader_prepare_fragment_text(const shader_prepare_job* job,char* hlsl,rsx_fp_constant_block* block,
                                        uint64_t* depth_key)
{
    u32 constants=0;
    rsx_depth_sample_view view[16];memset(view,0,sizeof(view));
    if(job->depth.width){
        rsx_depth_sample_view* v=&view[job->depth.unit];v->enabled=v->compare=1;
        v->width=job->depth.width;v->height=job->depth.height;
        v->resource_width=job->depth.resource_width;v->resource_height=job->depth.resource_height;
    }
    *depth_key=rsx_fp_text_depth_key(view);
    return job->depth.width
        ? rsx_fp_decompile_buffered_native_depth(job->ucode,job->bytes,job->ctrl,job->cube_mask,view,
                                                 hlsl,RSX_SHADER_PREPARE_HLSL,&constants,block)
        : rsx_fp_decompile_buffered_ex(job->ucode,job->bytes,job->ctrl,job->cube_mask,
                                       hlsl,RSX_SHADER_PREPARE_HLSL,&constants,block);
}

static void shader_prepare_compile(unsigned slot,const shader_prepare_job* job,char* hlsl,
                                   rsx_fp_constant_block* block)
{
    unsigned* result=&s_shader_prepare.failed;u32 inputs=0;uint64_t depth_key=0;
    void* bytes=NULL;size_t count=0;ID3DBlob* blob=NULL;
    const int keep=!job->vertex && fp_text_mode();
    uint64_t generation=0;
    if(keep){
        AcquireSRWLockShared(&s_fp_text_lock);
        generation=s_fp_text_generation;
        ReleaseSRWLockShared(&s_fp_text_lock);
    }
    int n=job->vertex ? vp_renderer_text(job->ucode,job->bytes,job->slot,hlsl,RSX_SHADER_PREPARE_HLSL,&inputs)
                      : shader_prepare_fragment_text(job,hlsl,block,&depth_key);
    if(n>0){
        /* The names and targets of fp_compile_cached and shader_compile_vs. */
        rsx_shader_key key={hlsl,strlen(hlsl),job->vertex?"guest_vp2":"guest_fp","main",
                            job->vertex?"vs_5_0":"ps_5_0",0,0};
        uint64_t hash=shader_prepare_nonzero(rsx_shader_key_hash(&key));
        rsx_fp_text_key text={0};u32 extent=0,mask=0;
        if(keep){
            text.structural=rsx_fp_structural_hash_sized(job->ucode,job->bytes,0,&extent);
            text.depth_key=depth_key;text.ctrl=job->ctrl;text.cube_mask=job->cube_mask;
            mask=rsx_guest_sampler_mask(hlsl);
        }
        EnterCriticalSection(&s_shader_prepare.lock);
        s_shader_prepare.compiling[slot]=hash;
        LeaveCriticalSection(&s_shader_prepare.lock);
        if(rsx_shader_disk_load(&s_shader_disk,&key,&bytes,&count)){
            if(keep)fp_text_keep(&text,job->ucode,extent,hlsl,n,mask,bytes,count,&generation);
            result=&s_shader_prepare.cached;
        }
        else{
            ID3DBlob* error=NULL;
            HRESULT hr=D3DCompile(key.source,key.bytes,key.name,NULL,NULL,key.entry,key.target,
                                  key.flags1,key.flags2,&blob,&error);
            if(error)error->lpVtbl->Release(error);
            if(keep && SUCCEEDED(hr) && blob)
                fp_text_keep(&text,job->ucode,extent,hlsl,n,mask,blob->lpVtbl->GetBufferPointer(blob),
                             blob->lpVtbl->GetBufferSize(blob),fp_text_mode()==2?&generation:NULL);
            if(FAILED(hr) && blob){blob->lpVtbl->Release(blob);blob=NULL;}
            if(blob && rsx_shader_disk_store(&s_shader_disk,&key,blob->lpVtbl->GetBufferPointer(blob),
                                             blob->lpVtbl->GetBufferSize(blob)))result=&s_shader_prepare.compiled;
        }
    }
    EnterCriticalSection(&s_shader_prepare.lock);
    s_shader_prepare.compiling[slot]=0;++*result;
    int (*driver)(const void*,size_t,int,u32)=s_shader_prepare.driver;
    WakeAllConditionVariable(&s_shader_prepare.done);
    LeaveCriticalSection(&s_shader_prepare.lock);
    /* The renderer does not wait for this part (rsx_shader_prepare_driver.h). */
    if(driver && (blob || bytes)){
        const int good=blob?driver(blob->lpVtbl->GetBufferPointer(blob),blob->lpVtbl->GetBufferSize(blob),job->vertex!=0,inputs)
                           :driver(bytes,count,job->vertex!=0,inputs);
        EnterCriticalSection(&s_shader_prepare.lock);
        if(good)s_shader_prepare.driver_programs++;else s_shader_prepare.driver_failed++;
        LeaveCriticalSection(&s_shader_prepare.lock);
    }
    free(bytes);if(blob)blob->lpVtbl->Release(blob);
}
static DWORD WINAPI shader_prepare_worker(LPVOID context)
{
    unsigned slot=(unsigned)(uintptr_t)context;
    char* hlsl=(char*)malloc(RSX_SHADER_PREPARE_HLSL);
    rsx_fp_constant_block* block=(rsx_fp_constant_block*)malloc(sizeof(*block));
    if(!hlsl || !block){free(hlsl);free(block);return 0;}
    for(;;){
        EnterCriticalSection(&s_shader_prepare.lock);
        while(!s_shader_prepare.list[0].head && !s_shader_prepare.list[1].head && !s_shader_prepare.stopping)
            SleepConditionVariableCS(&s_shader_prepare.work,&s_shader_prepare.lock,INFINITE);
        const int late=!s_shader_prepare.list[0].head;
        shader_prepare_job* job=s_shader_prepare.list[late].head;
        if(s_shader_prepare.stopping){LeaveCriticalSection(&s_shader_prepare.lock);break;}
        s_shader_prepare.list[late].head=job->next;if(!job->next)s_shader_prepare.list[late].tail=NULL;
        s_shader_prepare.busy++;
        LeaveCriticalSection(&s_shader_prepare.lock);
        shader_prepare_compile(slot,job,hlsl,block);free(job);
        EnterCriticalSection(&s_shader_prepare.lock);
        int drained=!--s_shader_prepare.busy && !s_shader_prepare.list[0].head && !s_shader_prepare.list[1].head;
        unsigned q=s_shader_prepare.queued,h=s_shader_prepare.cached,c=s_shader_prepare.compiled,
                 f=s_shader_prepare.failed,w=s_shader_prepare.waits,d=s_shader_prepare.driver_programs,
                 r=s_shader_prepare.driver_failed;
        LeaveCriticalSection(&s_shader_prepare.lock);
        if(drained)fprintf(stderr,"[SHADERPREP] queue empty: programs=%u cached=%u compiled=%u failed=%u renderer_waits=%u"
                " driver=%u driver_failed=%u\n",q,h,c,f,w,d,r);
    }
    free(hlsl);free(block);return 0;
}
static BOOL CALLBACK shader_prepare_initialize(PINIT_ONCE once,PVOID arg,PVOID* result)
{
    (void)once;(void)arg;(void)result;
    const char* mode=getenv("RSX_SHADER_PREPARE");
    if(!mode || strcmp(mode,"1"))return TRUE;
    shader_disk_ready();vp_compact_on();
    if(!s_shader_disk.enabled){fprintf(stderr,"[SHADERPREP] off: no disk cache\n");return TRUE;}
    SYSTEM_INFO info;GetSystemInfo(&info);
    unsigned count=rsx_fxc_default_threads(info.dwNumberOfProcessors);
    InitializeCriticalSection(&s_shader_prepare.lock);
    InitializeConditionVariable(&s_shader_prepare.work);InitializeConditionVariable(&s_shader_prepare.done);
    unsigned started=0;
    for(;started<count;started++){
        HANDLE t=CreateThread(NULL,0,shader_prepare_worker,(LPVOID)(uintptr_t)started,0,NULL);
        if(!t)break;
        SetThreadPriority(t,THREAD_PRIORITY_LOWEST);s_shader_prepare.threads[started]=t;
    }
    s_shader_prepare.count=started;
    fprintf(stderr,"[SHADERPREP] on: threads=%u\n",s_shader_prepare.count);
    return TRUE;
}
static int shader_prepare_on(void)
{ InitOnceExecuteOnce(&s_shader_prepare_once,shader_prepare_initialize,NULL,NULL);return s_shader_prepare.count!=0; }

/* The programs that this thread hands over from now on: 0 = the title loads
 * them now, 1 = the host found them ahead of time. The second kind waits until
 * no program of the first kind does. Returns the mode before. */
int rsx_shader_prepare_ahead(int on){ const int before=s_shader_prepare_ahead;s_shader_prepare_ahead=on!=0;return before; }
/* The directory of the disk cache, for lists that belong to it. 0 = no
 * program is prepared, or no room. */
int rsx_shader_prepare_directory(wchar_t* out,unsigned capacity)
{
    if(!shader_prepare_on() || wcslen(s_shader_disk.directory)>=capacity)return 0;
    wcscpy(out,s_shader_disk.directory);return 1;
}
/* With the lock. */
static void shader_prepare_append(shader_prepare_job* job,int late)
{
    job->next=NULL;
    if(s_shader_prepare.list[late].tail)s_shader_prepare.list[late].tail->next=job;else s_shader_prepare.list[late].head=job;
    s_shader_prepare.list[late].tail=job;
}
/* With the lock. The title loads a program that was found ahead of time and
 * still waits: it goes to the first list. */
static void shader_prepare_hurry(uint64_t id)
{
    shader_prepare_job* before=NULL;
    for(shader_prepare_job* job=s_shader_prepare.list[1].head;job;before=job,job=job->next){
        if(job->id!=id)continue;
        if(before)before->next=job->next;else s_shader_prepare.list[1].head=job->next;
        if(!job->next)s_shader_prepare.list[1].tail=before;
        shader_prepare_append(job,0);return;
    }
}
/* Takes the job: queues it, or frees it if the program was seen before. */
static int shader_prepare_queue(shader_prepare_job* job,uint64_t id)
{
    job->id=id;
    EnterCriticalSection(&s_shader_prepare.lock);
    int fresh=!s_shader_prepare.stopping && shader_prepare_remember(id);
    if(fresh){
        shader_prepare_append(job,s_shader_prepare_ahead);
        s_shader_prepare.queued++;WakeConditionVariable(&s_shader_prepare.work);
    }else if(!s_shader_prepare_ahead)shader_prepare_hurry(id);
    LeaveCriticalSection(&s_shader_prepare.lock);
    if(!fresh)free(job);
    return fresh;
}
/* Any thread. The bytes are copied before the call returns. */
int rsx_shader_prepare_fragment(const void* ucode,u32 max_bytes,u32 ctrl,u32 cube_mask,
                                const rsx_shader_prepare_depth* depth)
{
    if(!ucode || !max_bytes || (depth && depth->unit>=16u) || !shader_prepare_on())return 0;
    if(max_bytes>RSX_SHADER_PREPARE_UCODE)max_bytes=RSX_SHADER_PREPARE_UCODE;
    u32 bytes=0;u64 structural=rsx_fp_structural_hash_sized((const u8*)ucode,max_bytes,0,&bytes);
    if(!structural || !bytes || bytes>max_bytes)return 0;
    /* Like the renderer: a unit that the program does not sample is no input. */
    const u32 units=rsx_fp_texture_units((const u8*)ucode,bytes);
    cube_mask&=units|units<<16;
    if(depth && (!depth->width || !((units>>depth->unit)&1u)))depth=NULL;
    shader_prepare_job* job=(shader_prepare_job*)malloc(sizeof(*job)+bytes);if(!job)return 0;
    memset(job,0,sizeof(*job));if(depth)job->depth=*depth;
    job->ctrl=ctrl;job->cube_mask=cube_mask;job->bytes=bytes;memcpy(job->ucode,ucode,bytes);
    return shader_prepare_queue(job,shader_prepare_id(structural,ctrl,cube_mask,depth!=NULL));
}
/* Any thread. Guest (big-endian) words; slot = the store slot the program is
 * linked for. The program ends where the renderer ends it. */
int rsx_shader_prepare_vertex(const void* ucode,u32 max_bytes,u32 slot)
{
    if(!ucode || max_bytes<16u || slot>=512u || !shader_prepare_on())return 0;
    if(max_bytes>(512u-slot)*16u)max_bytes=(512u-slot)*16u;
    max_bytes&=~15u;
    shader_prepare_job* job=(shader_prepare_job*)malloc(sizeof(*job)+max_bytes);if(!job)return 0;
    memset(job,0,sizeof(*job));job->vertex=1;job->slot=slot;
    const u8* in=(const u8*)ucode;
    for(u32 i=0;i<max_bytes;i+=4){ /* the renderer's store holds little-endian words */
        job->ucode[i]=in[i+3];job->ucode[i+1]=in[i+2];job->ucode[i+2]=in[i+1];job->ucode[i+3]=in[i];
    }
    job->bytes=rsx_vp_program_extent_instrs(job->ucode,max_bytes,slot)*16u;
    if(!job->bytes || !(job->ucode[job->bytes-4u]&1u)){free(job);return 0;} /* no end instruction */
    uint64_t id=14695981039346656037ull^((uint64_t)slot<<32);
    for(u32 i=0;i<job->bytes;i++){id^=job->ucode[i];id*=1099511628211ull;}
    return shader_prepare_queue(job,id);
}
/* A wake for a different program must not restart the renderer timeout. */
static int shader_prepare_wait(const rsx_shader_key* key)
{
    if(!s_shader_prepare.count)return 0;
    uint64_t hash=shader_prepare_nonzero(rsx_shader_key_hash(key));int waited=0;
    ULONGLONG deadline=0;
    EnterCriticalSection(&s_shader_prepare.lock);
    for(;;){
        unsigned i=0;while(i<s_shader_prepare.count && s_shader_prepare.compiling[i]!=hash)i++;
        if(i==s_shader_prepare.count)break;
        const ULONGLONG now=GetTickCount64();
        if(!waited){waited=1;s_shader_prepare.waits++;deadline=now+RSX_SHADER_PREPARE_WAIT_MS;}
        if(now>=deadline || !SleepConditionVariableCS(&s_shader_prepare.done,&s_shader_prepare.lock,(DWORD)(deadline-now)))break;
    }
    LeaveCriticalSection(&s_shader_prepare.lock);
    return waited;
}
/* Diagnostics: was this program (with these inputs) handed over earlier? */
static int shader_prepare_was_seen(uint64_t structural,u32 ctrl,u32 cube_mask,int depth)
{
    if(!s_shader_prepare.count)return 0;
    uint64_t id=shader_prepare_nonzero(shader_prepare_id(structural,ctrl,cube_mask,depth));int found=0;
    EnterCriticalSection(&s_shader_prepare.lock);
    for(unsigned i=(unsigned)(id^(id>>32)),n=0;n<RSX_SHADER_PREPARE_SEEN;i++,n++){
        uint64_t v=s_shader_prepare.seen[i&(RSX_SHADER_PREPARE_SEEN-1u)];
        if(v==id)found=1;
        if(v==id || !v)break;
    }
    LeaveCriticalSection(&s_shader_prepare.lock);return found;
}
/* Render thread: from now on each program goes to the driver too. */
static void shader_prepare_set_driver(int (*driver)(const void* code,size_t bytes,int vertex,u32 inputs))
{
    if(!shader_prepare_on())return;
    EnterCriticalSection(&s_shader_prepare.lock);
    s_shader_prepare.driver=driver;
    LeaveCriticalSection(&s_shader_prepare.lock);
}
/* Called once, before the process ends. A worker inside D3DCompile that does
 * not return in time keeps the storage; it touches no renderer state. */
static void shader_prepare_finish(void)
{
    fp_text_report();
    if(!s_shader_prepare.count){s_shader_prepare_ended=1;return;}
    EnterCriticalSection(&s_shader_prepare.lock);
    s_shader_prepare.stopping=1;
    for(int late=0;late<2;late++){
        while(s_shader_prepare.list[late].head){
            shader_prepare_job* j=s_shader_prepare.list[late].head;s_shader_prepare.list[late].head=j->next;free(j);
        }
        s_shader_prepare.list[late].tail=NULL;
    }
    WakeAllConditionVariable(&s_shader_prepare.work);
    LeaveCriticalSection(&s_shader_prepare.lock);
    s_shader_prepare_ended=WaitForMultipleObjects(s_shader_prepare.count,s_shader_prepare.threads,TRUE,5000)==WAIT_OBJECT_0;
    if(!s_shader_prepare_ended)fprintf(stderr,"[SHADERPREP] worker exit not confirmed after stop\n");
    for(unsigned i=0;i<s_shader_prepare.count;i++)CloseHandle(s_shader_prepare.threads[i]);
}
#endif
