/* Guest sampler state shared by immutable D3D12 tables. */
#ifndef RSX_D3D12_ADDRESS_H
#define RSX_D3D12_ADDRESS_H
#include <d3d12.h>
#include <stdio.h>
#include <string.h>
static unsigned rsx_address_sampler_mask(const char* hlsl)
{
    unsigned mask = 0;
    for (unsigned u = 0; u < 16; ++u) {
        char token[32]; snprintf(token, sizeof(token), "rsx_samp[%u]", u);
        if (strstr(hlsl, token)) mask |= 1u << u;
    }
    return mask;
}
static int rsx_address_mode(unsigned value, D3D12_TEXTURE_ADDRESS_MODE* out)
{
    switch (value) {
    case 1: *out = D3D12_TEXTURE_ADDRESS_MODE_WRAP; return 1;
    case 2: *out = D3D12_TEXTURE_ADDRESS_MODE_MIRROR; return 1;
    case 3: *out = D3D12_TEXTURE_ADDRESS_MODE_CLAMP; return 1;
    case 4: *out = D3D12_TEXTURE_ADDRESS_MODE_BORDER; return 1;
    case 6: *out = D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE; return 1;
    default: return 0; /* Legacy clamp/mirror-border need shader support. */
    }
}
static int rsx_address_sampler(unsigned unit, unsigned address, unsigned border,
                               D3D12_SAMPLER_DESC* out)
{
    memset(out, 0, sizeof(*out));
    if (!rsx_address_mode(address & 15, &out->AddressU) ||
        !rsx_address_mode((address >> 8) & 15, &out->AddressV) ||
        !rsx_address_mode((address >> 16) & 15, &out->AddressW)) return 0;
    out->Filter = unit == 0 ? D3D12_FILTER_MIN_MAG_MIP_POINT :
                             D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    out->MaxLOD = D3D12_FLOAT32_MAX;
    out->MaxAnisotropy = 1;
    out->ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    if (out->AddressU == D3D12_TEXTURE_ADDRESS_MODE_BORDER ||
        out->AddressV == D3D12_TEXTURE_ADDRESS_MODE_BORDER ||
        out->AddressW == D3D12_TEXTURE_ADDRESS_MODE_BORDER) {
        out->BorderColor[0] = (float)((border >> 16) & 255) / 255.0f;
        out->BorderColor[1] = (float)((border >> 8) & 255) / 255.0f;
        out->BorderColor[2] = (float)(border & 255) / 255.0f;
        out->BorderColor[3] = (float)(border >> 24) / 255.0f;
    }
    return 1;
}
static void rsx_sampler_desc(const unsigned k[4], D3D12_SAMPLER_DESC* s)
{
    const unsigned addr = k[0], filter = k[1], ctrl0 = k[2], border = k[3];
    const unsigned minf = (filter >> 16) & 7u, magf = (filter >> 24) & 7u;
    const int min_lin = minf == 2 || minf == 4 || minf == 6 || minf == 7;
    const int mip_lin = minf == 5 || minf == 6 || minf == 7;
    const int mag_lin = magf == 2 || magf == 4;
    static const unsigned char aniso[8] = { 1, 2, 4, 6, 8, 10, 12, 16 };
    memset(s, 0, sizeof *s);
    if (aniso[(ctrl0 >> 4) & 7u] > 1 && min_lin && mag_lin) {
        s->Filter = D3D12_FILTER_ANISOTROPIC;
        s->MaxAnisotropy = aniso[(ctrl0 >> 4) & 7u];
    } else {
        s->Filter = (D3D12_FILTER)((min_lin << 4) | (mag_lin << 2) | mip_lin);
        s->MaxAnisotropy = 1;
    }
    for (unsigned axis = 0; axis < 3; ++axis) {
        D3D12_TEXTURE_ADDRESS_MODE mode;
        const unsigned wrap = (addr >> (axis * 8)) & 15u;
        if (!rsx_address_mode(wrap, &mode))
            mode = wrap == 5 ? D3D12_TEXTURE_ADDRESS_MODE_CLAMP :
                   wrap == 7 || wrap == 8 ? D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE :
                   D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        if (axis == 0) s->AddressU = mode;
        else if (axis == 1) s->AddressV = mode;
        else s->AddressW = mode;
    }
    int bias = (int)(filter & 0x1FFFu);
    if (bias & 0x1000) bias -= 0x2000;
    s->MipLODBias = (float)bias / 256.0f;
    s->ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    s->BorderColor[0] = (float)((border >> 16) & 255u) / 255.0f;
    s->BorderColor[1] = (float)((border >> 8) & 255u) / 255.0f;
    s->BorderColor[2] = (float)(border & 255u) / 255.0f;
    s->BorderColor[3] = (float)(border >> 24) / 255.0f;
    s->MinLOD = 0.0f;
    s->MaxLOD = D3D12_FLOAT32_MAX;
}
#endif
