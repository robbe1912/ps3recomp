/* spu_csflt: int32 * 2^(i8-155) as a single. The production header against
 * the current implementation, copied verbatim below.
 * Compared for each call: all 128 result bits and the MXCSR after the call
 * (control word and status flags). Four states: a held scope, a scope that
 * does not hold SPU mode, no scope, and no scope with a live SPU mode. Each
 * host rounding mode, with FTZ on and off and DAZ on and off. The held
 * scope must not call exp2 and must leave the MXCSR as it was.
 * Inputs:
 *  - every int32 value at the scales 155 and 255 in a held scope, with FTZ
 *    off, in each rounding mode; the complete denormal range of the scales
 *    0 and 5 and magnitudes below 2^25 at the scales 155 and 255 in every
 *    environment (see plan);
 *  - all 256 scales of the decoders, and scales outside 0..255, at the edge
 *    magnitudes and at the boundaries of each scale;
 *  - random pairs.
 * "quick" runs the four scales 0, 5, 155 and 255 at the given width in every
 * environment, and uses fewer random inputs.
 * No game input. Exit status 1 on any mismatch.
 * Usage: spu_csflt [quick] [width]   spu_csflt sweep <i8> <rc> <ftz> <daz> <width> */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include <emmintrin.h>

/* Count the exp2 calls of the production header. The reference below is
 * compiled after the undef and calls the library directly. */
static unsigned long long exp2_calls;
static double counted_exp2(double x) { ++exp2_calls; return (exp2)(x); }
#define exp2 counted_exp2
#include "spu_helpers.h"
#undef exp2

/* The current implementation, copied verbatim (spu_helpers.h, spu_csflt). */
SPU_SF_HOST_FN u128 spu_csflt_current(u128 a, int i8) { SPU_SF_HOST_ARITHMETIC u128 r; uint32_t env=spu_sf_host_begin(); double f=exp2((double)(i8-155));
    for(int i=0;i<4;i++) r._f32[i]=(float)((double)a._s32[i]*f); spu_sf_host_end(env); return r; }

static unsigned long long cases,lanes,value_fail,mxcsr_fail,harness_fail,failures,held_calls,held_exp2,prints;
static char phase[64];
static int held;              /* 1: the MXCSR must equal held_csr after each call */
static uint32_t held_csr;     /* the MXCSR the scope holds */
static void fail(const char *kind,u128 a,int i8,unsigned lane,uint32_t before,
                 uint32_t after_old,uint32_t after_new,u128 old,u128 new) {
    ++failures;
    if (++prints>24) return;
    fprintf(stderr,"FAIL %s %s i8=%d lane=%u n=%08x before=%04x after_old=%04x after_new=%04x old=%08x new=%08x\n",
            phase,kind,i8,lane,a._u32[lane&3],before,after_old,after_new,old._u32[lane&3],new._u32[lane&3]);
}
/* One call of each implementation from the same MXCSR. */
static void compare(u128 a,int i8) {
    uint32_t before=_mm_getcsr(),calls=exp2_calls;
    u128 old=spu_csflt_current(a,i8);
    uint32_t after_old=_mm_getcsr();
    if (!held) _mm_setcsr(before);   /* status flags are sticky: the second call starts from the same MXCSR */
    u128 new=spu_csflt(a,i8);
    uint32_t after_new=_mm_getcsr();
    ++cases;lanes+=4;
    if (held && (unsigned)i8<256u) { ++held_calls;held_exp2+=exp2_calls-calls; }
    for (unsigned lane=0;lane<4;lane++) if (old._u32[lane]!=new._u32[lane]) { ++value_fail;fail("value",a,i8,lane,before,after_old,after_new,old,new); }
    if (after_old!=after_new) { ++mxcsr_fail;fail("mxcsr",a,i8,0,before,after_old,after_new,old,new); }
    if (held && before!=held_csr) { ++harness_fail;fail("held-mxcsr-before",a,i8,0,before,after_old,after_new,old,new); }
    if (held && after_new!=held_csr) { ++harness_fail;fail("new-changed-mxcsr",a,i8,0,before,after_old,after_new,old,new); }
    if (held && after_old!=held_csr) { ++harness_fail;fail("old-changed-mxcsr",a,i8,0,before,after_old,after_new,old,new); }
}
static void harness(int ok,const char *name) {
    if (!ok) { ++harness_fail;++failures;if (++prints<=24) fprintf(stderr,"FAIL %s harness %s\n",phase,name); }
}

static uint32_t rng(uint32_t *state) { *state=*state*1664525u+1013904223u;return *state; }
/* Magnitudes at every boundary of the conversion: zero and one, 24
 * significant bits, the denormal range of the scales 0 and 5, the overflow
 * range of the scale 255, the largest magnitudes. */
static const uint32_t edge_magnitude[]={
    0u,1u,2u,3u,4u,5u,0x7FFFFFu,0x800000u,0x800001u,0xFFFFFFu,0x1000000u,0x1000001u,0x1000002u,
    0x1000003u,0x1000004u,0x1000005u,0x1000006u,0x1000007u,0x17FFFFFu,0x1800000u,0x1800001u,
    0x1FFFFFEu,0x1FFFFFFu,0x2000000u,0x2000001u,0x2FFFFFEu,0x2FFFFFFu,0x3000000u,0x3000001u,
    0x5FFFFFEu,0x5FFFFFFu,0x6000000u,0x6000001u,0xBFFFFFEu,0xBFFFFFFu,0xC000000u,0xC000001u,
    0xFFFFFEu,0xFFFFFFu,0xFFFF0u,0xFFFF1u,0xFFFF2u,0xFFFFEu,0xFFFFFu,
    0x1FFFFFFFu,0x20000000u,0x20000001u,0x3FFFFFFEu,0x3FFFFFFFu,0x40000000u,0x40000001u,
    0x7FFFFFFCu,0x7FFFFFFDu,0x7FFFFFFEu,0x7FFFFFFFu,0x80000000u,0xFFFFFFFDu,0xFFFFFFFEu,0xFFFFFFFFu};
static const int outside_scales[]={-2000,-1000,-900,-868,-867,-300,-100,-10,-2,-1,256,257,300,1000,1178,1179,1200,2000};
static uint32_t state=0x12345678u;
/* Both signs of the edge magnitudes, pairs of edges, and an edge next to a
 * random word. */
static u128 edge_value(void) {
    u128 a;unsigned count=sizeof edge_magnitude/sizeof *edge_magnitude,style=rng(&state)%4;
    for (unsigned lane=0;lane<4;lane++) {
        uint32_t m=edge_magnitude[rng(&state)%count];if (rng(&state)&1u) m=0u-m;
        a._u32[lane]=(style==1 && (lane&1)) || (style==2 && !(lane&1)) ? rng(&state) : m;
    }
    return a;
}
static u128 random_value(void) {
    u128 a;
    for (unsigned lane=0;lane<4;lane++) {
        uint32_t r=rng(&state);
        switch (r>>29) {
        case 0:a._u32[lane]=r>>((rng(&state)&31u));break;                       /* small magnitude */
        case 1:a._u32[lane]=(1u<<(rng(&state)&31u))+(rng(&state)&7u);break;      /* next to a power of two */
        case 2:a._u32[lane]=(rng(&state)&0xFFFFFF00u)|0x80u;break;              /* 24 significant bits */
        case 3:a._u32[lane]=(rng(&state)&0xFFFFF000u)|0x800u;break;             /* 20 significant bits */
        case 4:a._u32[lane]=0u-(1u<<(rng(&state)&31u))+(rng(&state)&0xFFFFu);break;
        default:a._u32[lane]=r;break;                                          /* any word */
        }
    }
    return a;
}
static int random_scale(void) {
    uint32_t r=rng(&state);
    return r%16u==0u ? outside_scales[(r>>8)%(sizeof outside_scales/sizeof *outside_scales)] : (int)(r&255u);
}
/* The boundaries of one scale i8 (k = i8-155): the magnitudes 2^(E-k) for
 * the exponents E of the denormal range and of the overflow range, and the
 * magnitudes with 24 ones, each next to a 24-bit unit (the half of a
 * rounding) and to one. 46 magnitudes per exponent, both signs. */
static const int boundary_exponent[]={-129,-128,-127,-126,-125,-1,0,1,89,90,127,128};
#define BOUNDARIES 46
static uint32_t boundary_magnitude(int top,unsigned index) {
    uint32_t unit=top>=24?1u<<(top-24):1u;int64_t m;
    if (index<5) m=(int64_t)1<<top;                                  /* 2^top and its neighbours */
    else if (index<41) {                                              /* 2^top + c*unit + fine */
        unsigned j=index-5,sign=j/18u,c=(j%18u)/3u+1u,fine=j%3u;      /* sign 0: -, 1: + */
        m=((int64_t)1<<top)+(int64_t)(sign?1:-1)*(int64_t)(c*unit)+(int)(fine-1u);
    } else {                                                          /* 24 ones, then c*2*unit + fine */
        unsigned j=index-41,c=j/3u+1u,fine=j%3u;
        m=((int64_t)0xFFFFFF<<(top-23))+(int64_t)(c*2u*unit)+(int)(fine-1u);
    }
    if (m<0) m=-m;if (m>(1ll<<31)) m=1ll<<31;
    return (uint32_t)m;
}
static u128 boundary_value(int i8,unsigned index,int negative) {
    u128 a;int k=i8-155;
    for (unsigned lane=0;lane<4;lane++) {
        int top=boundary_exponent[((index+lane)/BOUNDARIES)%12]-k;
        if (top<0||top>31) top=(int)(((index+lane)*2654435761u>>7)&31u);
        uint32_t m=boundary_magnitude(top,(index+lane)%BOUNDARIES);
        a._u32[lane]=negative?0u-m:m;
    }
    return a;
}
static void structured(void) {
    for (int i8=0;i8<256;i8++) {
        for (unsigned index=0;index<16;index++) compare(edge_value(),i8);
        for (unsigned index=0;index<12*BOUNDARIES;index+=4) compare(boundary_value(i8,index,0),i8);
        for (unsigned index=0;index<12*BOUNDARIES;index+=4) compare(boundary_value(i8,index,1),i8);
    }
    for (unsigned s=0;s<sizeof outside_scales/sizeof *outside_scales;s++)
        for (unsigned index=0;index<24;index++) compare(edge_value(),outside_scales[s]);
}
static void random_pairs(unsigned long long count) {
    for (unsigned long long i=0;i<count;i++) compare(random_value(),random_scale());
}
/* Every int32 value with both signs in the four lanes. Returns process time
 * in milliseconds (integers only: floating point would change the held
 * MXCSR). width 32: every int32 value once. A smaller width: every value of
 * magnitude below 2^width. */
static unsigned long long exhaustive(int i8,int width) {
    clock_t start=clock();
    if (width>=32) {
        for (uint32_t base=0;;base+=4) {
            u128 a;a._u32[0]=base;a._u32[1]=base+1u;a._u32[2]=base+2u;a._u32[3]=base+3u;
            compare(a,i8);
            if (base==0xFFFFFFFCu) break;
        }
    } else {
        for (uint32_t m=0;m<(1u<<width);m+=2) {
            u128 a;a._u32[0]=m;a._u32[1]=0u-m;a._u32[2]=m+1u;a._u32[3]=0u-m-1u;
            compare(a,i8);
        }
    }
    return (unsigned long long)(clock()-start)*1000u/CLOCKS_PER_SEC;
}
/* The scales of the exhaustive inputs: the denormal range with one rounding
 * (0) and the boundary of the denormal range (5), the identity (155), and
 * the overflow range (255). */
static const int grid_scales[]={0,5,155,255};
/* The exhaustive inputs of one environment as (scale, width) pairs: every
 * magnitude below 2^width. The denormal range ends at 2^29 for the scale 0
 * and at 2^24 for the scale 5; one octave more holds the first normal
 * results. FTZ and DAZ change nothing at the scales 155 and 255, so every
 * int32 value is converted there with FTZ off and DAZ off, in each rounding
 * mode. quick: the given width at the four scales. */
static unsigned plan(unsigned ftz,unsigned daz,int quick,unsigned width,int (*pairs)[2]) {
    unsigned n=0;
    static const unsigned char small[]={30,25,25,25};
    for (unsigned s=0;s<4;s++) { pairs[n][0]=grid_scales[s];pairs[n++][1]=quick?width:small[s]; }
    if (quick) return n;
    if (!ftz && !daz) for (unsigned s=2;s<4;s++) { pairs[n][0]=grid_scales[s];pairs[n++][1]=width; }
    return n;
}

/* ---- the four states around a scope ---- */
static uint64_t token;
static void set_phase(const char *kind,unsigned rc,unsigned ftz,unsigned daz) {
    snprintf(phase,sizeof phase,"%s rc=%u ftz=%u daz=%u",kind,rc,ftz,daz);
}
static void enter_scope(uint32_t caller) { _mm_setcsr(caller);token=spu_sf_simd_enter(); }
static void held_scope(void) { held=1; }
/* A scope whose MXCSR was changed from outside: the SPU mode is not held. */
static void unheld_scope(uint32_t live) { held=0;_mm_setcsr(live); }
static void leave_scope(void) { held=0;spu_sf_simd_leave(token); }
static void no_scope(uint32_t caller) { held=0;g_spu_sf_host_csr=caller^0x6000u;_mm_setcsr(caller); }
/* No scope, but a live MXCSR in SPU mode and a recorded host control word. */
static void spu_outside(uint32_t caller) { held=0;g_spu_sf_host_csr=caller;_mm_setcsr(caller|SPU_SF_CSR_SPU); }

static void environment(unsigned rc,unsigned ftz,unsigned daz,int quick,unsigned width) {
    /* Status flags that the caller set before: they must survive the call. */
    uint32_t caller=0x1f80u|(rc<<13)|(ftz<<15)|(daz<<6)|((rc+ftz+daz)&1u?0x21u:0x1Cu);
    set_phase("held",rc,ftz,daz);enter_scope(caller);held_csr=caller|SPU_SF_CSR_SPU;held_scope();
    harness(g_spu_sf_simd_scope!=0 && _mm_getcsr()==held_csr && g_spu_sf_host_csr==caller,"held scope entered");
    structured();harness(_mm_getcsr()==held_csr,"held MXCSR after the structured inputs");
    random_pairs(quick?20000:250000);harness(_mm_getcsr()==held_csr,"held MXCSR after the random inputs");
    int pairs[6][2];unsigned count=plan(ftz,daz,quick,width,pairs);
    for (unsigned s=0;s<count;s++) {
        unsigned long long ms=exhaustive(pairs[s][0],pairs[s][1]);
        harness(_mm_getcsr()==held_csr,"held MXCSR after an exhaustive sweep");
        fprintf(stderr,"TIME %s i8=%d width=%d milliseconds=%llu\n",phase,pairs[s][0],pairs[s][1],ms);
    }
    /* A scope whose MXCSR was changed from outside, to a control word that
     * is not SPU mode and differs from the recorded one in a rounding bit
     * and in FTZ: the conversion must use the live control word. */
    uint32_t live=(caller&~0xE000u)|((rc^1u)<<13);
    set_phase("unheld",rc,ftz,daz);unheld_scope(live);
    harness(g_spu_sf_simd_scope!=0 && _mm_getcsr()==live && !spu_sf_csr_is_spu(live) && g_spu_sf_host_csr==caller,"scope without the held mode");
    structured();random_pairs(quick?10000:100000);
    leave_scope();
    set_phase("none",rc,ftz,daz);no_scope(caller);
    harness(g_spu_sf_simd_scope==0 && _mm_getcsr()==caller && g_spu_sf_host_csr==(caller^0x6000u),"no scope");
    structured();random_pairs(quick?10000:100000);
    set_phase("spu-outside",rc,ftz,daz);spu_outside(caller);
    harness(g_spu_sf_simd_scope==0 && _mm_getcsr()==(caller|SPU_SF_CSR_SPU) && g_spu_sf_host_csr==caller,"SPU mode outside a scope");
    structured();random_pairs(quick?10000:100000);
}
int main(int argc,char **argv) {
    int quick=argc>1 && !strcmp(argv[1],"quick");
    unsigned width=argc>2?(unsigned)atoi(argv[2]):argc>1&&atoi(argv[1])>0?(unsigned)atoi(argv[1]):(quick?20u:32u);
    uint32_t original=_mm_getcsr(),recorded=g_spu_sf_host_csr;
    if (argc>1 && !strcmp(argv[1],"sweep")) {   /* one held sweep: its cost, and the mismatches it finds */
        int i8=argc>2?atoi(argv[2]):155;unsigned rc=argc>3?(unsigned)atoi(argv[3]):0u,ftz=argc>4?(unsigned)atoi(argv[4]):0u,daz=argc>5?(unsigned)atoi(argv[5]):0u;
        width=argc>6?(unsigned)atoi(argv[6]):32u;quick=0;
        uint32_t caller=0x1f80u|(rc<<13)|(ftz<<15)|(daz<<6);
        set_phase("sweep",rc,ftz,daz);enter_scope(caller);held_csr=caller|SPU_SF_CSR_SPU;held_scope();
        harness(g_spu_sf_simd_scope!=0 && _mm_getcsr()==held_csr && g_spu_sf_host_csr==caller,"held scope entered");
        unsigned long long ms=exhaustive(i8,width);
        harness(_mm_getcsr()==held_csr,"held MXCSR after the sweep");
        fprintf(stderr,"TIME %s i8=%d width=%u milliseconds=%llu\n",phase,i8,width,ms);
        leave_scope();
    } else for (unsigned rc=0;rc<4;rc++) for (unsigned ftz=0;ftz<2;ftz++) for (unsigned daz=0;daz<2;daz++) environment(rc,ftz,daz,quick,width);
    _mm_setcsr(original);g_spu_sf_host_csr=recorded;
    if (held_exp2) { ++failures;if (++prints<=24) fprintf(stderr,"FAIL held scope called exp2 %llu times\n",held_exp2); }
    if (held_calls==0) { ++failures;if (++prints<=24) fprintf(stderr,"FAIL no call in the held scope with a scale of the decoders\n"); }
    printf("cases=%llu lanes=%llu value_mismatches=%llu mxcsr_mismatches=%llu harness_failures=%llu "
           "held_calls=%llu held_exp2_calls=%llu full_width=%u failures=%llu\n",
           cases,lanes,value_fail,mxcsr_fail,harness_fail,held_calls,held_exp2,width,failures);
    return failures?1:0;
}
