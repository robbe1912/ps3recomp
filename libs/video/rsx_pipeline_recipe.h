/* What a graphics pipeline is made of, as plain words: the SHA-256 of the
 * bytecode of its two shaders, the input layout, and every state field. Two
 * descriptions with equal words give the same pipeline (for one root
 * signature). No pointer and no padding byte is in it, so the words can be
 * compared, and they can go to a file. */
#ifndef RSX_PIPELINE_RECIPE_H
#define RSX_PIPELINE_RECIPE_H
#include <string.h>

#define RSX_PIPELINE_ELEMENTS 16u
/* Every field once, for both directions. F: a whole number or an enumeration,
 * R: a float, by its bits. */
#define RSX_PIPELINE_TARGET(F, i) \
    F(BlendState.RenderTarget[i].BlendEnable) F(BlendState.RenderTarget[i].LogicOpEnable) \
    F(BlendState.RenderTarget[i].SrcBlend) F(BlendState.RenderTarget[i].DestBlend) F(BlendState.RenderTarget[i].BlendOp) \
    F(BlendState.RenderTarget[i].SrcBlendAlpha) F(BlendState.RenderTarget[i].DestBlendAlpha) F(BlendState.RenderTarget[i].BlendOpAlpha) \
    F(BlendState.RenderTarget[i].LogicOp) F(BlendState.RenderTarget[i].RenderTargetWriteMask)
#define RSX_PIPELINE_FACE(F, face) \
    F(DepthStencilState.face.StencilFailOp) F(DepthStencilState.face.StencilDepthFailOp) \
    F(DepthStencilState.face.StencilPassOp) F(DepthStencilState.face.StencilFunc)
#define RSX_PIPELINE_FIELDS(F, R) \
    F(RasterizerState.FillMode) F(RasterizerState.CullMode) F(RasterizerState.FrontCounterClockwise) \
    F(RasterizerState.DepthBias) R(RasterizerState.DepthBiasClamp) R(RasterizerState.SlopeScaledDepthBias) \
    F(RasterizerState.DepthClipEnable) F(RasterizerState.MultisampleEnable) F(RasterizerState.AntialiasedLineEnable) \
    F(RasterizerState.ForcedSampleCount) F(RasterizerState.ConservativeRaster) \
    F(BlendState.AlphaToCoverageEnable) F(BlendState.IndependentBlendEnable) \
    RSX_PIPELINE_TARGET(F, 0) RSX_PIPELINE_TARGET(F, 1) RSX_PIPELINE_TARGET(F, 2) RSX_PIPELINE_TARGET(F, 3) \
    RSX_PIPELINE_TARGET(F, 4) RSX_PIPELINE_TARGET(F, 5) RSX_PIPELINE_TARGET(F, 6) RSX_PIPELINE_TARGET(F, 7) \
    F(DepthStencilState.DepthEnable) F(DepthStencilState.DepthWriteMask) F(DepthStencilState.DepthFunc) \
    F(DepthStencilState.StencilEnable) F(DepthStencilState.StencilReadMask) F(DepthStencilState.StencilWriteMask) \
    RSX_PIPELINE_FACE(F, FrontFace) RSX_PIPELINE_FACE(F, BackFace) \
    F(SampleMask) F(PrimitiveTopologyType) F(IBStripCutValue) F(NumRenderTargets) \
    F(RTVFormats[0]) F(RTVFormats[1]) F(RTVFormats[2]) F(RTVFormats[3]) F(RTVFormats[4]) F(RTVFormats[5]) F(RTVFormats[6]) F(RTVFormats[7]) \
    F(DSVFormat) F(SampleDesc.Count) F(SampleDesc.Quality)
#define RSX_PIPELINE_COUNT(field) + 1u
#define RSX_PIPELINE_STATE_WORDS (0u RSX_PIPELINE_FIELDS(RSX_PIPELINE_COUNT, RSX_PIPELINE_COUNT))
#define RSX_PIPELINE_WORDS (16u + 1u + RSX_PIPELINE_ELEMENTS + RSX_PIPELINE_STATE_WORDS)

typedef struct {
    u32 word[RSX_PIPELINE_WORDS];   /* 8 vertex program, 8 fragment program, element count, semantic numbers, state */
} rsx_pipeline_recipe;

/* 0 when the description holds something that a recipe does not know: another
 * shader stage, stream output, or an input element that is no "ATTR" of four
 * floats at its place. */
static int rsx_pipeline_recipe_of(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, const unsigned char vs[32],
                                  const unsigned char ps[32], rsx_pipeline_recipe* r)
{
    if (d->DS.BytecodeLength || d->HS.BytecodeLength || d->GS.BytecodeLength || d->StreamOutput.NumEntries ||
        d->StreamOutput.NumStrides || d->NodeMask || d->CachedPSO.CachedBlobSizeInBytes || d->Flags != D3D12_PIPELINE_STATE_FLAG_NONE ||
        d->InputLayout.NumElements > RSX_PIPELINE_ELEMENTS) return 0;
    u32* w = r->word;
    memset(r, 0, sizeof *r);
    memcpy(w, vs, 32); memcpy(w + 8, ps, 32); w += 16;
    *w++ = d->InputLayout.NumElements;
    for (u32 i = 0; i < d->InputLayout.NumElements; i++) {
        const D3D12_INPUT_ELEMENT_DESC* e = &d->InputLayout.pInputElementDescs[i];
        if (strcmp(e->SemanticName, "ATTR") || e->Format != DXGI_FORMAT_R32G32B32A32_FLOAT || e->InputSlot ||
            e->AlignedByteOffset != i * 16u || e->InputSlotClass != D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA || e->InstanceDataStepRate) return 0;
        w[i] = e->SemanticIndex;
    }
    w += RSX_PIPELINE_ELEMENTS;
#define F(field) *w++ = (u32)d->field;
#define R(field) memcpy(w++, &d->field, 4);
    RSX_PIPELINE_FIELDS(F, R)
#undef F
#undef R
    return 1;
}
/* The description again, without the root signature and the bytecode. The
 * elements stay with the caller. 0: the words are no recipe. */
static int rsx_pipeline_recipe_desc(const rsx_pipeline_recipe* r, D3D12_GRAPHICS_PIPELINE_STATE_DESC* d,
                                    D3D12_INPUT_ELEMENT_DESC elements[RSX_PIPELINE_ELEMENTS])
{
    const u32* w = r->word + 16;
    memset(d, 0, sizeof *d);
    const u32 count = *w++;
    if (count > RSX_PIPELINE_ELEMENTS) return 0;
    for (u32 i = 0; i < count; i++) {
        memset(&elements[i], 0, sizeof elements[i]);
        elements[i].SemanticName = "ATTR"; elements[i].SemanticIndex = w[i];
        elements[i].Format = DXGI_FORMAT_R32G32B32A32_FLOAT; elements[i].AlignedByteOffset = i * 16u;
        elements[i].InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
    }
    d->InputLayout.pInputElementDescs = elements; d->InputLayout.NumElements = count;
    w += RSX_PIPELINE_ELEMENTS;
#define F(field) d->field = (__typeof__(d->field))*w++;
#define R(field) memcpy(&d->field, w++, 4);
    RSX_PIPELINE_FIELDS(F, R)
#undef F
#undef R
    return 1;
}
#endif
