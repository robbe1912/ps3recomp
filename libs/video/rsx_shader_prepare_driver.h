/* The driver compiles a program for the GPU when the first pipeline has it, on
 * the thread that asks for that pipeline: 20 to 70 ms for one program of a race
 * while the driver has an empty cache (RTX 4070 SUPER). The next pipeline with
 * the same program takes 0.1 ms, whatever its state and its other program are.
 * So the workers of rsx_shader_prepare_backend.h put each program that they have
 * into a pipeline of its own before a draw needs it, with an authored program
 * for the other stage and a plain state, and throw the pipeline away. The driver
 * keeps its work, also for later sessions.
 *
 * RSX_SHADER_PREPARE_DRIVER=0 turns this off. */
#ifndef RSX_SHADER_PREPARE_DRIVER_H
#define RSX_SHADER_PREPARE_DRIVER_H
#include "rsx_shader_prepare_backend.h"
static struct {
    ID3D12Device* device;ID3D12RootSignature* root; /* a reference of each */
    INIT_ONCE once;ID3DBlob *vertex,*fragment;      /* the authored programs */
} s_driver_prepare={NULL,NULL,INIT_ONCE_STATIC_INIT,NULL,NULL};

/* All that a vertex program gives and a fragment program takes, as in the
 * texts of the two decompilers. */
#define DRIVER_PREPARE_STAGE(position) "struct S{float4 p:" position ";float4 c0:COLOR0;float4 c1:COLOR1;float4 f:FOG;" \
    "float4 t0:TEXCOORD0;float4 t1:TEXCOORD1;float4 t2:TEXCOORD2;float4 t3:TEXCOORD3;" \
    "float4 t4:TEXCOORD4;float4 t5:TEXCOORD5;float4 t6:TEXCOORD6;float4 t7:TEXCOORD7;};\n"
static BOOL CALLBACK driver_prepare_partners(PINIT_ONCE once,PVOID arg,PVOID* result)
{
    static const char vertex[]=DRIVER_PREPARE_STAGE("SV_Position")
        "S main(float4 a:ATTR0){S s;s.p=a;s.c0=a.yzwx;s.c1=a.zwxy;s.f=a.wxyz;s.t0=a;s.t1=a+1;s.t2=a+2;s.t3=a+3;s.t4=a+4;s.t5=a+5;s.t6=a+6;s.t7=a+7;return s;}\n";
    static const char fragment[]=DRIVER_PREPARE_STAGE("SV_POSITION")
        "float4 main(S s):SV_TARGET{return s.p+s.c0+s.c1+s.f+s.t0+s.t1+s.t2+s.t3+s.t4+s.t5+s.t6+s.t7;}\n";
    ID3DBlob* error=NULL;(void)once;(void)arg;(void)result;
    if(FAILED(D3DCompile(vertex,sizeof(vertex)-1,"prepare_vp",NULL,NULL,"main","vs_5_0",0,0,&s_driver_prepare.vertex,&error)))s_driver_prepare.vertex=NULL;
    if(error){error->lpVtbl->Release(error);error=NULL;}
    if(FAILED(D3DCompile(fragment,sizeof(fragment)-1,"prepare_fp",NULL,NULL,"main","ps_5_0",0,0,&s_driver_prepare.fragment,&error)))s_driver_prepare.fragment=NULL;
    if(error)error->lpVtbl->Release(error);
    return TRUE;
}
/* A worker. `inputs`: the attributes that a vertex program declares. */
static int driver_prepare(const void* code,size_t bytes,int vertex,u32 inputs)
{
    InitOnceExecuteOnce(&s_driver_prepare.once,driver_prepare_partners,NULL,NULL);
    ID3DBlob* other=vertex?s_driver_prepare.fragment:s_driver_prepare.vertex;
    if(!other)return 0;
    const D3D12_SHADER_BYTECODE given={code,bytes},partner={other->lpVtbl->GetBufferPointer(other),other->lpVtbl->GetBufferSize(other)};
    D3D12_INPUT_ELEMENT_DESC elements[16];UINT count=0;
    if(!vertex)inputs=1u;
    for(u32 i=0;i<16u;i++){
        if(!((inputs>>i)&1u))continue;
        const D3D12_INPUT_ELEMENT_DESC element={"ATTR",i,DXGI_FORMAT_R32G32B32A32_FLOAT,0,16u*count,D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA,0};
        elements[count++]=element;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d;memset(&d,0,sizeof(d));
    d.pRootSignature=s_driver_prepare.root;
    d.VS=vertex?given:partner;d.PS=vertex?partner:given;
    for(int i=0;i<8;i++)d.BlendState.RenderTarget[i].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask=UINT_MAX;d.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;d.RasterizerState.DepthClipEnable=TRUE;
    d.InputLayout.pInputElementDescs=elements;d.InputLayout.NumElements=count;
    d.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets=1;d.RTVFormats[0]=DXGI_FORMAT_R8G8B8A8_UNORM;d.SampleDesc.Count=1;
    ID3D12PipelineState* pipeline=NULL;
    const HRESULT hr=s_driver_prepare.device->lpVtbl->CreateGraphicsPipelineState(s_driver_prepare.device,&d,&IID_ID3D12PipelineState,(void**)&pipeline);
    if(FAILED(hr) || !pipeline)return 0;
    pipeline->lpVtbl->Release(pipeline);return 1;
}
/* Render thread, once the root signature of the draws exists. */
static void driver_prepare_start(ID3D12Device* device,ID3D12RootSignature* root)
{
    const char* mode=getenv("RSX_SHADER_PREPARE_DRIVER");
    if((mode && !strcmp(mode,"0")) || s_driver_prepare.device || !device || !root || !shader_prepare_on())return;
    device->lpVtbl->AddRef(device);root->lpVtbl->AddRef(root);
    s_driver_prepare.root=root;s_driver_prepare.device=device;
    shader_prepare_set_driver(driver_prepare);
}
/* After shader_prepare_finish(). A worker that did not end in time keeps the
 * device. */
static void driver_prepare_finish(void)
{
    if(!s_driver_prepare.device || !s_shader_prepare_ended)return;
    s_driver_prepare.root->lpVtbl->Release(s_driver_prepare.root);
    s_driver_prepare.device->lpVtbl->Release(s_driver_prepare.device);
    s_driver_prepare.root=NULL;s_driver_prepare.device=NULL;
}
#endif
