#include "Temporal.h"
#include "Shaders.h"
#include <algorithm>

namespace ov {

namespace {
// edicao da resposta, em luz linear: a composicao da NVIDIA (Intensidade e ColorStrength, ComporReferencia) menos o
// original. O quadro que a rede viu e o proprio original (contrato da NVIDIA), entao a edicao e a mudanca da rede.
const char* kEdicao = R"(
cbuffer C : register(b0) { uint w; uint h; uint comp; float sInt; float sCor; float sGuarda; float exposicao; uint luz; };
Texture2D<float4> fed : register(t0);  // o que a rede viu
Texture2D<float4> resp : register(t1); // resposta da rede, ja composta pelo decodificador do runtime (luz linear)
Texture2D<float4> orig : register(t2); // o quadro no tamanho da rede (linear, branco de papel = 1)
RWTexture2D<float4> edLin : register(u0);

[numthreads(8, 8, 1)] void CSEdicao(uint2 p : SV_DispatchThreadID)
{
    if (p.x >= w || p.y >= h) return;
    const float3 O = max(orig.Load(int3(p, 0)).rgb, 0.0);
    const float3 P = max(fed.Load(int3(p, 0)).rgb, 0.0);
    const float3 M = max(resp.Load(int3(p, 0)).rgb, 0.0);
    edLin[p] = float4(comp == 1 ? ComporReferencia(O, P, M, sInt, sCor, sGuarda) - O : M - P, 1.0);
}
)";

struct KEdicao
{
    UINT w, h, comp;
    float sInt, sCor, sGuarda, exposicao;
    UINT luz;
};
const D3D12_RESOURCE_STATES SRV =
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
} // namespace

void Temporal::Cria(ID3D12Device* d)
{
    passeEdicao.Cria(d, (std::string(hlsl::Comum) + kEdicao).c_str(), "CSEdicao", 3, 1, 8, "edicao");
}

void Temporal::Garante(ID3D12Device* d, UINT w, UINT h)
{
    if (linear.w == w && linear.h == h)
        return;
    linear.Cria(d, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT, L"edicao (linear)");
    valido = false;
}

Tex* Temporal::Edicao(ID3D12GraphicsCommandList* c, Descritores& desc, ID3D12Device* d, Tex& orig, Tex& fed, Tex& resp,
                      const ParamsTemporal& p)
{
    orig.Para(c, SRV);
    fed.Para(c, SRV);
    resp.Para(c, SRV);
    linear.Para(c, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    KEdicao k{linear.w,
              linear.h,
              (UINT)std::clamp(p.composicao, 0, 1),
              std::clamp(p.intensidade, 0.f, 2.f), // as faixas da NVIDIA: acima de 2 a luz se inverte (medido)
              std::clamp(p.cor, 0.f, 1.f),
              std::clamp(p.guarda, 1.f, 16.f),
              std::max(p.exposicao, 1e-3f),
              LuzNaTela(p.luz)};
    passeEdicao.Roda(c, desc, d, {{fed.r.Get(), fed.fmt}, {resp.r.Get(), resp.fmt}, {orig.r.Get(), orig.fmt}},
                     {{linear.r.Get(), linear.fmt}}, &k, (linear.w + 7) / 8, (linear.h + 7) / 8);
    linear.Para(c, SRV);
    valido = true;
    return &linear;
}

} // namespace ov
