// HLSL dos passes do overlay (compilados na inicializacao, cs_5_1)
//
// Referencia da imagem da NVIDIA (o que o DLSS 5 + RenoDX mostram), descrita em
// zmodelerlover/dlss5-neural-amd (MIT), docs/nvidia-parity.md e docs/styles-model-abc.md:
//  - contrato da NVIDIA: a rede recebe luz linear com o branco de papel = 1 (SDR e HDR); o runtime aplica o ombro e o
//    sRGB na entrada e devolve a resposta composta por razao sobre o original;
//  - Intensidade e ColorStrength (ComporReferencia), Model B/C = estilo da rede + gradacao do cg2r_post_process.
// Implementacao propria; nenhum codigo GPL.
#pragma once

namespace ov::hlsl {

// funcoes comuns (prefixadas nos passes que as usam)
inline const char* Comum = R"(
static const float3 LUMA = float3(0.2126, 0.7152, 0.0722);
float Lum(float3 c) { return dot(c, LUMA); }
float Max3(float3 c) { return max(c.r, max(c.g, c.b)); }
float Min3(float3 c) { return min(c.r, min(c.g, c.b)); }
float3 Linear(float3 c) { return (c <= 0.04045) ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4); }
float3 Srgb(float3 l) { l = saturate(l); return (l <= 0.0031308) ? l * 12.92 : 1.055 * pow(l, 1.0 / 2.4) - 0.055; }

// o ombro do codificador da NVIDIA (native_codec_encode.hlsl): identidade ate 0,75, depois tende a 1. E o espaco em que a
// rede trabalha; aqui so serve para a gradacao do Model B/C rodar no mesmo espaco que no kernel da NVIDIA.
static const float OMBRO_K = 5.770780;
float3 Ombro(float3 x)
{
    x = max(x, 0.0);
    return saturate(x <= 0.75 ? x : 0.75 + 0.25 * (1.0 - exp(-OMBRO_K * (x - 0.75))));
}
float3 OmbroInv(float3 y)
{
    y = clamp(y, 0.0, 0.99999);
    return y <= 0.75 ? y : 0.75 - log(1.0 - (y - 0.75) / 0.25) / OMBRO_K;
}

// composicao de referencia (NVIDIA / RenoDX): O original, P proxy, M resposta da rede (unidades lineares)
float3 ComporReferencia(float3 O, float3 P, float3 M, float s, float cor, float guarda)
{
    O = max(O, 0.0); P = max(P, 0.0); M = max(M, 0.0);
    float yo = Lum(O), yp = Lum(P), ym = Lum(M);
    // do proxy de volta ao original: mais escuro que o proxy -> escala; mais claro -> soma a folga que o proxy
    // nao carregou (realces comprimidos pela ponte) a luz da resposta
    float razao = (yo <= yp) ? yo / max(yp, 1e-6) : (ym + (yo - yp)) / max(ym, 1e-6);
    float3 up = lerp(O, M * razao, saturate(s));
    const float piso = 1.0 / 512.0;
    float rho0 = max(Lum(up), piso) / max(yo, piso);
    float rho = s > 1.0 ? pow(rho0, s) : rho0;
    float b = clamp(rho, 1.0 / guarda, guarda);
    return lerp(O * b, up * (b / rho0), saturate(cor));
}

// gradacao do Model B/C (kernel cg2r_post_process da NVIDIA), em valores de tela [0,1]
float3 GradacaoModelo(float3 c, float kExp, float kCon, float kSat)
{
    c = saturate(c * exp2(kExp));
    c = saturate(c + kCon * (c * c * (3.0 - 2.0 * c) - c));
    float mx = Max3(c), mn = Min3(c);
    float L = 0.5 * (mx + mn), d = mx - mn;
    if (d > 1e-6)
    {
        float S = L > 0.5 ? d / (2.0 - mx - mn) : d / (mx + mn);
        float S2 = saturate(S * (1.0 + kSat));
        c = L + (S2 / S) * (c - L);
    }
    return saturate(c);
}
)";

// captura -> quadro inteiro linear (branco de papel = 1); quadro inteiro -> tamanho da rede: original e proxy
inline const char* Prepara = R"(
cbuffer C : register(b0) { uint fw; uint fh; uint dw; uint dh; uint hdr; float escala; uint ponte; float exposicao;
                           uint passa; uint prePad1; uint prePad2; };
Texture2D<float4> src : register(t0);
RWTexture2D<float4> dst : register(u0);
RWTexture2D<float4> dstProxy : register(u1);
SamplerState s : register(s0);
// o formato escolhido: prePad1 = sem alfa (R11G11B10_FLOAT, o u1 ao lado fica em 1); prePad2 = R8G8B8A8 gravado em sRGB
void GravaInteiro(uint2 p, float3 l)
{
    dst[p] = float4(prePad2 ? Srgb(l) : l, 1.0);
    if (prePad1)
        dstProxy[p] = float4(1.0, 0.0, 0.0, 1.0);
}

// contrato da NVIDIA (modo 1 do codificador): a rede recebe luz linear com o branco de papel = 1, sem curva nenhuma. O
// runtime aplica o ombro e o sRGB na entrada e a composicao por razao na volta. HDR: scRGB / branco SDR do Windows (os
// realces passam inteiros: o ombro os comprime uma vez so); SDR: sRGB -> linear.
[numthreads(8, 8, 1)] void CSInteiro(uint2 p : SV_DispatchThreadID)
{
    if (p.x >= fw || p.y >= fh) return;
    float4 c = src.Load(int3(p, 0));
    if (passa & 1) { GravaInteiro(p, c.rgb); return; } // reproducao de gravacao: ja e o quadro linear
    float3 l = hdr && (passa >> 1) != 1 ? max(c.rgb, 0.0) / escala : Linear(saturate(c.rgb));
    GravaInteiro(p, l);
}

[numthreads(8, 8, 1)] void CSReduz(uint2 p : SV_DispatchThreadID)
{
    if (p.x >= dw || p.y >= dh) return;
    float2 esc = float2(fw, fh) / float2(dw, dh);
    int n = clamp((int)ceil(max(esc.x, esc.y)), 1, 12);
    float2 base = float2(p) * esc;
    float3 a = 0;
    [loop] for (int j = 0; j < n; ++j)
        [loop] for (int i = 0; i < n; ++i)
            a += src.SampleLevel(s, (base + (float2(i, j) + 0.5) * esc / n) / float2(fw, fh), 0).rgb;
    const float3 o = max(a / (n * n), 0.0);
    dst[p] = float4(o, 1.0);      // o original no tamanho da rede
    dstProxy[p] = float4(o, 1.0); // a entrada da rede: o mesmo quadro (o runtime faz o resto)
}
)";

// quadro inteiro + forca * edicao (ampliada por Catmull-Rom) -> gradacao do modelo -> tela
// modo: 0 rede, 1 original, 2 comparacao (esquerda original | direita rede), 3 so a edicao (x4)
inline const char* Compoe = R"(
cbuffer C : register(b0) { uint fw; uint fh; uint dw; uint dh; float forca; uint modo; float divisao; uint usaEdicao;
                           uint hdr; float escala; float kExp; float kCon; float kSat; uint grada; uint pad0; uint pad1;
                           float satR; float satY; float satG; float satC; float satB; float satM;
                           float luzR; float luzY; float luzG; float luzC; float luzB; float luzM;
                           uint usaMatiz; uint luz; uint alfaFora; };
Texture2D<float> inteiroA : register(t3); // alfaFora: 1 / folga, quando o quadro inteiro nao tem alfa (R11G11B10_FLOAT)
Texture2D<float4> inteiro : register(t0);
Texture2D<float4> fed : register(t1);
Texture2D<float4> edicao : register(t2);
RWTexture2D<float4> saida : register(u0);
SamplerState s : register(s0);

// Catmull-Rom em 9 amostras bilineares (MJP, dominio publico)
float3 CatmullRom(Texture2D<float4> t, float2 uv, float2 tam)
{
    float2 pos = uv * tam;
    float2 c1 = floor(pos - 0.5) + 0.5;
    float2 f = pos - c1;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 o12 = w2 / w12;
    float2 t0 = (c1 - 1.0) / tam, t3 = (c1 + 2.0) / tam, t12 = (c1 + o12) / tam;
    float3 r = 0;
    r += t.SampleLevel(s, float2(t0.x, t0.y), 0).rgb * w0.x * w0.y;
    r += t.SampleLevel(s, float2(t12.x, t0.y), 0).rgb * w12.x * w0.y;
    r += t.SampleLevel(s, float2(t3.x, t0.y), 0).rgb * w3.x * w0.y;
    r += t.SampleLevel(s, float2(t0.x, t12.y), 0).rgb * w0.x * w12.y;
    r += t.SampleLevel(s, float2(t12.x, t12.y), 0).rgb * w12.x * w12.y;
    r += t.SampleLevel(s, float2(t3.x, t12.y), 0).rgb * w3.x * w12.y;
    r += t.SampleLevel(s, float2(t0.x, t3.y), 0).rgb * w0.x * w3.y;
    r += t.SampleLevel(s, float2(t12.x, t3.y), 0).rgb * w12.x * w3.y;
    r += t.SampleLevel(s, float2(t3.x, t3.y), 0).rgb * w3.x * w3.y;
    return r;
}

// Upscale guiado por bordas (Joint Bilateral usando o quadro nativo vs proxy reduzido fed): preserva fios de cabelo e bordas de 1 px sem vazar halo
float3 UpscaleGuiado(float3 oLin, float2 uv, float2 tam)
{
    float2 pos = uv * tam - 0.5;
    int2 base = int2(floor(pos));
    float2 f = pos - float2(base);
    int2 lim = int2(tam) - 1;
    // guia e vizinhos no mesmo espaco (antes: o quadro em sRGB contra a entrada da rede em luz linear, pesos errados e a
    // edicao ampliada em blocos)
    float3 g0 = Srgb(Ombro(oLin));
    float3 sumE = 0;
    float sumW = 0;
    [unroll] for (int dy = 0; dy <= 1; ++dy)
        [unroll] for (int dx = 0; dx <= 1; ++dx)
        {
            int2 q = clamp(base + int2(dx, dy), int2(0, 0), lim);
            float ws = (dx == 0 ? 1.0 - f.x : f.x) * (dy == 0 ? 1.0 - f.y : f.y);
            float3 gq = Srgb(Ombro(fed.Load(int3(q, 0)).rgb));
            float3 diff = g0 - gq;
            float wr = exp(-dot(diff, diff) * 48.0);
            float w = ws * wr;
            sumE += edicao.Load(int3(q, 0)).rgb * w;
            sumW += w;
        }
    if (sumW > 1e-4)
        return sumE / sumW;
    return CatmullRom(edicao, uv, tam);
}

// valor de saida: SDR em sRGB (UNORM); HDR em scRGB (x branco de papel). A gradacao do Model B/C (o pos-processo da
// NVIDIA) roda no espaco da rede (ombro + sRGB) e volta como razao, para os realces HDR acima do branco seguirem inteiros.
float3 Tela(float3 lin, bool grade)
{
    lin = max(lin, 0.0);
    if (grade)
    {
        const float3 enc = Srgb(Ombro(lin));
        const float3 a = OmbroInv(Linear(enc)), b = OmbroInv(Linear(GradacaoModelo(enc, kExp, kCon, kSat)));
        lin *= b / max(a, 1e-5);
    }
    return hdr ? lin * escala : Srgb(lin);
}

// cor por matiz depois da rede, em seis eixos (0 vermelho, 1 amarelo, 2 verde, 3 ciano, 4 azul, 5 magenta): saturacao e
// brilho de cada faixa. Os pesos sao triangulos entre eixos vizinhos (somam 1), e o brilho pesa pelo croma: cinza e
// branco nao mudam. Recebe luz linear (primarias Rec.709, branco de papel = 1), SDR ou HDR.
float3 CorPorMatiz(float3 c)
{
    c = max(c, 0.0);
    const float mx = Max3(c), d = mx - Min3(c);
    if (d <= 1e-6 * max(mx, 1e-6)) return c;
    float h = mx == c.r ? (c.g - c.b) / d : (mx == c.g ? 2.0 + (c.b - c.r) / d : 4.0 + (c.r - c.g) / d);
    h = h < 0.0 ? h + 6.0 : h;
    const float sat[6] = {satR, satY, satG, satC, satB, satM};
    const float luz[6] = {luzR, luzY, luzG, luzC, luzB, luzM};
    float s = 0, l = 0;
    [unroll] for (int k = 0; k < 6; ++k)
    {
        float dist = abs(h - k);
        dist = min(dist, 6.0 - dist);
        const float w = saturate(1.0 - dist);
        s += w * sat[k];
        l += w * luz[k];
    }
    const float Y = Lum(c);
    c = Y + (c - Y) * max(1.0 + s, 0.0);
    c *= max(1.0 + l * (d / max(mx, 1e-6)), 0.0);
    return max(c, 0.0);
}

[numthreads(8, 8, 1)] void CSCompoe(uint2 p : SV_DispatchThreadID)
{
    if (p.x >= fw || p.y >= fh) return;
    const float3 o = max(inteiro.Load(int3(p, 0)).rgb, 0.0);
    float3 e = 0;
    if (usaEdicao)
        e = dw == fw && dh == fh ? edicao.Load(int3(p, 0)).rgb : UpscaleGuiado(o, (float2(p) + 0.5) / float2(fw, fh), float2(dw, dh));
    float3 r = max(o + forca * e, 0.0);
    if (usaMatiz) r = CorPorMatiz(r);
    const bool orig = modo == 1 || (modo == 2 && (float)p.x < divisao * fw);
    float3 c = orig ? Tela(o, false) : Tela(r, grada != 0);
    const float hs = hdr ? escala : 1.0;
    if (modo == 3) c = saturate(0.5 + 4.0 * e) * hs;
    if (modo == 2 && abs((float)p.x - divisao * fw) < 1.0) c = float3(1, 1, 0) * hs;
    saida[p] = float4(c, 1.0);
}
)";

// guias do historico da propria rede (DLSS5_TEMPORAL_MODE=1, LmxxfNrSetHistoryGuides): o runtime traz a resposta anterior
// da rede ate este quadro pelo movimento e a da como a entrada de historico dela (a mistura e a cabeca de historico do
// bloco 70 que decide). modo 0: parado (movimento zero); 1: a textura (xy = pixels da rede ate o quadro do envio anterior,
// w < 0,5 = o caminho saiu da imagem); 2: sem historico (NaN: o runtime descarta o pixel).
// A profundidade fica em zero (sem profundidade do jogo na captura de video).
inline const char* Guias = R"(
cbuffer C : register(b0) { uint w; uint h; uint modo; uint padG; };
Texture2D<float4> mov : register(t0);
RWTexture2D<float2> guiaMov : register(u0);
RWTexture2D<float> guiaProf : register(u1);
[numthreads(8, 8, 1)] void CSGuias(uint2 p : SV_DispatchThreadID)
{
    if (p.x >= w || p.y >= h) return;
    const float nan = asfloat(0x7fc00000u);
    float2 v = float2(0, 0);
    if (modo == 1)
    {
        const float4 d = mov.Load(int3(p, 0));
        v = d.w >= 0.5 && all(isfinite(d.xy)) ? d.xy : float2(nan, nan);
    }
    else if (modo != 0)
        v = float2(nan, nan);
    guiaMov[p] = v;
    guiaProf[p] = 0.0; // sem profundidade do jogo na captura de video
}
)";

} // namespace ov::hlsl
