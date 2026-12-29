/* Owner-thread PSO creation; a rejected disk blob gets one original-source
 * recompile, except device loss/OOM. No cache failure changes guest shaders. */
#ifndef RSX_SHADER_PSO_RECOVERY_H
#define RSX_SHADER_PSO_RECOVERY_H
#include "rsx_pso_stage_trace.h"
static HRESULT shader_retry_vs_disk(int index,ID3DBlob** current)
{
    VPVSEntry* entry=&s_d3d.vp_vs[index];
    rsx_shader_key key={entry->disk_source,strlen(entry->disk_source),"guest_vp2","main","vs_5_0",0,0};
    rsx_shader_disk_remove(&s_shader_disk,&key);
    ID3DBlob *blob=NULL,*error=NULL;double begin=perf_now();
    HRESULT hr=fp_compile_uncached(&key,&blob,&error);
    if(SUCCEEDED(hr) && !blob)hr=E_FAIL;
    (void)begin;
    if(error){
        if(FAILED(hr))fprintf(stderr,"[SHADERCACHE] VS recovery compile failed: %s\n",
            (const char*)error->lpVtbl->GetBufferPointer(error));
        error->lpVtbl->Release(error);
    }
    if(SUCCEEDED(hr) && blob){
        shader_disk_store(&key,blob);
        entry->vs->lpVtbl->Release(entry->vs);entry->vs=blob;*current=blob;
        s_vs_disk_source_bytes-=key.bytes+1;free(entry->disk_source);entry->disk_source=NULL;
    }else if(blob)blob->lpVtbl->Release(blob);
    return hr;
}
#ifdef RSX_SHADER_PREPARE_BACKEND_H
/* Only the text store can republish a rejected disk read. Block a failed
 * deletion before advancing the worker generation. */
static void shader_reject_fp(const rsx_shader_key* key)
{
    rsx_shader_disk_invalidate(&s_shader_disk,key,1);
    rsx_shader_cache_remove(&s_fp_bytecode,key,&s_fp_blob_ops);
    fp_text_reject(key->source,key->bytes);
}
#endif
static void shader_store_fresh_fp(const rsx_shader_key* key,ID3DBlob* blob)
{
    shader_disk_store(key,blob);
    rsx_shader_cache_put(&s_fp_bytecode,key,blob,blob->lpVtbl->GetBufferSize(blob),&s_fp_blob_ops);
}
static HRESULT shader_create_pso(D3D12_GRAPHICS_PIPELINE_STATE_DESC* desc,
    const char* fp_source,int vs_index,ID3DBlob** vs,ID3DBlob** ps,
    unsigned fp_disk,ID3D12PipelineState** output,double* driver_seconds)
{
    double begin=perf_now();*driver_seconds=0;
    uint64_t pso_mark=rsx_pso_trace_mark();rsx_pso_trace_count(RSX_PSO_COUNT_CREATES);
    HRESULT hr=s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
        s_d3d.device,desc,&IID_ID3D12PipelineState,(void**)output);
    rsx_pso_trace_add(RSX_PSO_STAGE_CREATE,pso_mark);
    *driver_seconds+=perf_now()-begin;
    int vs_disk=vs_index>=0 && vs_index<s_d3d.vp_vs_n && s_d3d.vp_vs[vs_index].disk_source!=NULL;
    if(SUCCEEDED(hr) || (!fp_disk && !vs_disk) || hr==E_OUTOFMEMORY ||
        FAILED(s_d3d.device->lpVtbl->GetDeviceRemovedReason(s_d3d.device)))return hr;
    static unsigned notices;
    if(notices++<16)fprintf(stderr,"[SHADERCACHE] cached PSO rejected %08lX; retrying original sources once (FP=%u VS=%d)\n",
        (unsigned long)hr,fp_disk,vs_disk);
    rsx_pso_trace_count(RSX_PSO_COUNT_RETRIES);
    if(*output){(*output)->lpVtbl->Release(*output);*output=NULL;}
    rsx_shader_key key={fp_source,fp_disk?strlen(fp_source):0,"guest_fp","main","ps_5_0",0,0};
    int reject_saved=0;
#ifdef RSX_SHADER_PREPARE_BACKEND_H
    reject_saved=fp_disk && fp_text_mode();
    if(reject_saved)shader_reject_fp(&key);
#endif
    if(vs_disk){
        hr=shader_retry_vs_disk(vs_index,vs);
        if(FAILED(hr))return hr;
        desc->VS.pShaderBytecode=(*vs)->lpVtbl->GetBufferPointer(*vs);
        desc->VS.BytecodeLength=(*vs)->lpVtbl->GetBufferSize(*vs);
    }
    if(fp_disk){
        /* Without saved text a failed VS retry leaves the FP caches intact. */
        if(!reject_saved){
            rsx_shader_disk_remove(&s_shader_disk,&key);
            rsx_shader_cache_remove(&s_fp_bytecode,&key,&s_fp_blob_ops);
        }
        ID3DBlob *replacement=NULL,*error=NULL;begin=perf_now();
        hr=fp_compile_uncached(&key,&replacement,&error);
        (void)begin;
        if(error){
            if(FAILED(hr))fprintf(stderr,"[SHADERCACHE] FP recovery compile failed: %s\n",
                (const char*)error->lpVtbl->GetBufferPointer(error));
            error->lpVtbl->Release(error);
        }
        if(FAILED(hr) || !replacement){
            if(replacement)replacement->lpVtbl->Release(replacement);
            return FAILED(hr)?hr:E_FAIL;
        }
        rsx_pso_trace_note(RSX_PSO_HIT_COMPILE);
        (*ps)->lpVtbl->Release(*ps);*ps=replacement;
        shader_store_fresh_fp(&key,*ps);
        desc->PS.pShaderBytecode=(*ps)->lpVtbl->GetBufferPointer(*ps);
        desc->PS.BytecodeLength=(*ps)->lpVtbl->GetBufferSize(*ps);
    }
    begin=perf_now();pso_mark=rsx_pso_trace_mark();rsx_pso_trace_count(RSX_PSO_COUNT_CREATES);
    hr=s_d3d.device->lpVtbl->CreateGraphicsPipelineState(
        s_d3d.device,desc,&IID_ID3D12PipelineState,(void**)output);
    rsx_pso_trace_add(RSX_PSO_STAGE_CREATE,pso_mark);
    *driver_seconds+=perf_now()-begin;return hr;
}
#endif
