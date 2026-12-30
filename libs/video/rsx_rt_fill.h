/* The first fill of a large render target from guest memory, on several threads.
 *
 * rsx_surface_upload_rows writes the first picture of a new target into its
 * upload buffer. A mud map of MotorStorm (4096 x 4096, one guest byte a texel)
 * grows from 16 MiB to 64 MiB there: 5.3 ms on one thread of an i7-12700K and
 * 1.6 ms on four. The first vehicle that touches the ground makes that target
 * while the race runs, so its frame was late.
 *
 * The rows go in parts of 64 to threads of the Windows thread pool and to the
 * caller, which returns when all of them are done. Other systems start their own
 * threads: only the check uses that. */
#ifndef PS3RECOMP_RSX_RT_FILL_H
#define PS3RECOMP_RSX_RT_FILL_H
#include "rsx_surface_readback.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

#define RSX_RT_FILL_ROWS    64u
#define RSX_RT_FILL_THREADS_MAX 8

typedef struct {
    unsigned char *gpu; const unsigned char *guest;
    size_t gpu_bytes, guest_bytes;
    unsigned gpu_pitch, guest_pitch, width, height, format;
#ifdef _WIN32
    volatile LONG next, failed;
#else
    long next, failed;
#endif
} rsx_rt_fill;

static inline unsigned rsx_rt_fill_take(rsx_rt_fill *f) {
#ifdef _WIN32
    return (unsigned)(InterlockedIncrement(&f->next)-1)*RSX_RT_FILL_ROWS;
#else
    return (unsigned)__atomic_fetch_add(&f->next,1,__ATOMIC_SEQ_CST)*RSX_RT_FILL_ROWS;
#endif
}
static inline void rsx_rt_fill_parts(rsx_rt_fill *f) {
    for(unsigned y;(y=rsx_rt_fill_take(f))<f->height;) {
        const size_t gpu_at=(size_t)y*f->gpu_pitch,guest_at=(size_t)y*f->guest_pitch;
        const unsigned rows=f->height-y<RSX_RT_FILL_ROWS?f->height-y:RSX_RT_FILL_ROWS;
        if(gpu_at>f->gpu_bytes||guest_at>f->guest_bytes||
           rsx_surface_upload_rows(f->gpu+gpu_at,f->gpu_bytes-gpu_at,f->gpu_pitch,f->guest+guest_at,
               f->guest_bytes-guest_at,f->guest_pitch,f->width,rows,f->format)) {
#ifdef _WIN32
            InterlockedExchange(&f->failed,1);
#else
            __atomic_store_n(&f->failed,1,__ATOMIC_SEQ_CST);
#endif
        }
    }
}
#ifdef _WIN32
static void CALLBACK rsx_rt_fill_work(PTP_CALLBACK_INSTANCE instance,PVOID context,PTP_WORK work) {
    (void)instance;(void)work;
    rsx_rt_fill_parts((rsx_rt_fill *)context);
}
#else
static void *rsx_rt_fill_work(void *context) { rsx_rt_fill_parts((rsx_rt_fill *)context);return NULL; }
#endif

/* As rsx_surface_upload_rows, with up to `threads` threads. -1 when it refuses its arguments. */
static inline int rsx_rt_fill_rows(void *gpu,size_t gpu_bytes,unsigned gpu_pitch,const void *guest,size_t guest_bytes,
    unsigned guest_pitch,unsigned width,unsigned height,unsigned format,int threads) {
    if(!gpu||!guest||!height)return -1;
    rsx_rt_fill f={(unsigned char *)gpu,(const unsigned char *)guest,gpu_bytes,guest_bytes,gpu_pitch,guest_pitch,width,height,format,0,0};
    if(threads>RSX_RT_FILL_THREADS_MAX)threads=RSX_RT_FILL_THREADS_MAX;
#ifdef _WIN32
    PTP_WORK work=threads>1?CreateThreadpoolWork(rsx_rt_fill_work,&f,NULL):NULL;
    for(int i=1;work&&i<threads;i++)SubmitThreadpoolWork(work);
    rsx_rt_fill_parts(&f);
    if(work){WaitForThreadpoolWorkCallbacks(work,TRUE);CloseThreadpoolWork(work);}   /* TRUE: nobody starts late */
#else
    pthread_t started[RSX_RT_FILL_THREADS_MAX];int count=0;
    for(int i=1;i<threads;i++)if(!pthread_create(&started[count],NULL,rsx_rt_fill_work,&f))count++;
    rsx_rt_fill_parts(&f);
    while(count)pthread_join(started[--count],NULL);
#endif
    return f.failed?-1:0;
}
#endif
