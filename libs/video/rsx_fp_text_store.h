/* The translated text of the fragment programs, kept in memory.
 * A pipeline miss needs the HLSL text of its program again: another blend state, write
 * mask or vertex program gives another pipeline, and the bytecode caches are keyed by the
 * text. Translating takes milliseconds of the renderer thread, and a scene that shows many
 * new surfaces at once misses many times in one frame. The workers of
 * rsx_shader_prepare_backend.h translate each program while the title loads it, so
 * they leave the text here, with the bytecode; the renderer leaves its own translations.
 *
 * An entry is found by the structural hash, the export bits of SHADER_CONTROL, the cube
 * and 3D units and the depth view, and is used only if the instruction words are equal.
 * The text holds no inline constants, so the caller reads them from its own program.
 * Oldest entries leave when the limits are reached. No device objects in here.
 * RSX_FP_TEXT_STORE=1 enables it, =verify translates each program again and compares. */
#ifndef RSX_FP_TEXT_STORE_H
#define RSX_FP_TEXT_STORE_H
#include "rsx_fp_decompiler.h"
#include "rsx_depth_sample.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#ifndef RSX_FP_TEXT_ENTRIES
#define RSX_FP_TEXT_ENTRIES 2048u
#endif
#ifndef RSX_FP_TEXT_BYTES
#define RSX_FP_TEXT_BYTES (96u*1024u*1024u)
#endif
#define RSX_FP_TEXT_PROGRAM 16384u             /* the longest program of the renderer */
/* AUTO infers the export file and never exports depth. It is not 0x4E. */
static u32 rsx_fp_text_control(u32 ctrl)
{ return ctrl==RSX_FP_CTRL_AUTO ? ctrl : ctrl&0x4Eu; }
typedef struct {uint64_t structural,depth_key;u32 ctrl,cube_mask;} rsx_fp_text_key;
typedef struct {
    rsx_fp_text_key key;
    u32 program_bytes,text_bytes;               /* the text without its end */
    int instructions;u32 sampler_mask;
    size_t code_bytes;
    unsigned char *program,*code;char* text;    /* program (constants zeroed) and text: one block */
} rsx_fp_text_entry;
typedef struct {
    rsx_fp_text_entry* entries[RSX_FP_TEXT_ENTRIES]; /* oldest first */
    unsigned count;size_t bytes;
    unsigned long long hits,misses,evicted,refused;
} rsx_fp_text_store;

/* The depth view as the text shows it. The comparison function and the filter belong
 * to the sampler, not to the text; the loader does not know them. */
static uint64_t rsx_fp_text_depth_key(const rsx_depth_sample_view view[16])
{
    rsx_depth_sample_view v[16];
    memcpy(v,view,sizeof(v));
    for(unsigned u=0;u<16u;u++)v[u].func=v[u].linear=0;
    return rsx_depth_sample_key(v);
}
/* program: from rsx_fp_canonical_program. */
static int rsx_fp_text_find(const rsx_fp_text_store* s,const rsx_fp_text_key* key,const u8* program,u32 bytes)
{
    for(unsigned i=s->count;i--;){
        const rsx_fp_text_entry* e=s->entries[i];
        if(e->key.structural==key->structural && e->key.depth_key==key->depth_key &&
           e->key.ctrl==rsx_fp_text_control(key->ctrl) && e->key.cube_mask==key->cube_mask &&
           e->program_bytes==bytes && !memcmp(e->program,program,bytes))return (int)i;
    }
    return -1;
}
static size_t rsx_fp_text_size(const rsx_fp_text_entry* e)
{ return sizeof(*e)+e->program_bytes+e->text_bytes+1u+e->code_bytes; }
static void rsx_fp_text_drop(rsx_fp_text_store* s,unsigned i)
{
    rsx_fp_text_entry* e=s->entries[i];
    s->bytes-=rsx_fp_text_size(e);
    memmove(s->entries+i,s->entries+i+1u,(s->count-i-1u)*sizeof(e));s->count--;
    free(e->code);free(e->program);free(e);
}
/* Only a fresh renderer translation can replace a different saved text. */
static int rsx_fp_text_put(rsx_fp_text_store* s,const rsx_fp_text_key* key,const u8* program,u32 bytes,
    const char* text,int instructions,u32 sampler_mask,const void* code,size_t code_bytes,int repair)
{
    u8 canonical[RSX_FP_TEXT_PROGRAM];
    if(!key->structural || !bytes || instructions<=0 ||
       rsx_fp_canonical_program(program,bytes,canonical,sizeof(canonical))!=bytes)return 0;
    program=canonical;
    int found=rsx_fp_text_find(s,key,program,bytes);
    unsigned char* copy=NULL;
    if(!code)code_bytes=0;
    if(found>=0){
        const rsx_fp_text_entry* e=s->entries[found];
        if(!repair && (!code_bytes || e->code_bytes))return 1;
        if(e->instructions!=instructions || e->sampler_mask!=sampler_mask || strcmp(e->text,text)){
            /* A late worker must not attach its code to another translation. */
            if(!repair)return 0;
            rsx_fp_text_drop(s,(unsigned)found);
            found=-1;
        }else if(repair)return 1; /* A worker already replaced the old entry. */
    }
    /* A late bytecode copy must fit beside the text already in the store.
     * Reject a single oversized entry before allocating or evicting anything. */
    const size_t length=found>=0?0:strlen(text);
    const size_t base=found>=0?s->bytes:sizeof(rsx_fp_text_entry)+bytes+length+1u;
    if(base>RSX_FP_TEXT_BYTES || code_bytes>RSX_FP_TEXT_BYTES-base || length>=RSX_FP_TEXT_BYTES/4u){
        s->refused++;return 0;
    }
    if(code_bytes){
        copy=(unsigned char*)malloc(code_bytes);
        if(!copy){s->refused++;return 0;}
        memcpy(copy,code,code_bytes);
    }
    if(found>=0){
        s->entries[found]->code=copy;s->entries[found]->code_bytes=code_bytes;s->bytes+=code_bytes;
        return 1;
    }
    rsx_fp_text_entry* e=(rsx_fp_text_entry*)calloc(1,sizeof(*e));
    unsigned char* block=(unsigned char*)malloc(bytes+length+1u);
    if(!e || !block){free(e);free(block);free(copy);s->refused++;return 0;}
    e->key=*key;e->key.ctrl=rsx_fp_text_control(key->ctrl);e->program_bytes=bytes;e->text_bytes=(u32)length;
    e->instructions=instructions;e->sampler_mask=sampler_mask;e->code=copy;e->code_bytes=code_bytes;
    e->program=block;memcpy(block,program,bytes);
    e->text=(char*)block+bytes;memcpy(e->text,text,length+1u);
    const size_t size=rsx_fp_text_size(e);
    while(s->count && (s->count==RSX_FP_TEXT_ENTRIES || s->bytes+size>RSX_FP_TEXT_BYTES)){
        rsx_fp_text_drop(s,0);s->evicted++;
    }
    s->entries[s->count++]=e;s->bytes+=size;
    return 1;
}
/* A disk key names the exact HLSL. Several program keys can share it. */
static void rsx_fp_text_remove_code(rsx_fp_text_store* s,const char* text,size_t length)
{
    for(unsigned i=0;i<s->count;i++){
        rsx_fp_text_entry* e=s->entries[i];
        if(e->code_bytes && e->text_bytes==length && !memcmp(e->text,text,length)){
            s->bytes-=e->code_bytes;
            free(e->code);e->code=NULL;e->code_bytes=0;
        }
    }
}
/* Copies the text. Returns the number of instructions, or 0. Pass NULL for
 * code to query the size without copying. Otherwise the caller frees *code. */
static int rsx_fp_text_get(rsx_fp_text_store* s,const rsx_fp_text_key* key,const u8* program,u32 bytes,
    char* text,size_t capacity,u32* sampler_mask,void** code,size_t* code_bytes)
{
    if(code)*code=NULL;
    *code_bytes=0;
    u8 canonical[RSX_FP_TEXT_PROGRAM];
    const int found=rsx_fp_canonical_program(program,bytes,canonical,sizeof(canonical))==bytes
        ? rsx_fp_text_find(s,key,canonical,bytes) : -1;
    if(found<0 || s->entries[found]->text_bytes>=capacity){s->misses++;return 0;}
    const rsx_fp_text_entry* e=s->entries[found];
    memcpy(text,e->text,e->text_bytes+1u);*sampler_mask=e->sampler_mask;
    if(!code)*code_bytes=e->code_bytes;
    else if(e->code_bytes && (*code=malloc(e->code_bytes))!=NULL){
        memcpy(*code,e->code,e->code_bytes);*code_bytes=e->code_bytes;
    }
    s->hits++;return e->instructions;
}
#endif
