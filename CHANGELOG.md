# Mudanças

## 2026-12-07 — captura só por vídeo, contrato da NVIDIA, entrada por máquina de estados

### Removido (e por quê)
| O quê | Motivo |
|---|---|
| Captura de buffer, captura da API, injeção (`FonteBuffer`, `FonteApi`, `Injecao`, `src/buffer`, `src/camada`, `src/jogo`, `build_buffer.ps1`, `ferramentas/jogo_teste`) | Incompatível com muitos jogos e problemática; a captura de vídeo (WGC) é mais rápida e dá resultado similar. |
| Ray Regeneration e denoise (`RayRegen`, `dn*`, DLLs `amd_fidelityfx`) | Dependiam do buffer do jogo; incompatíveis com a maioria dos jogos. |
| Pontes de cor (joelho/SoftKnee, ACES, fílmica, "luz direta", sanduíche, folga) | Genéricas e erradas: em HDR o joelho nosso + o ombro do codec da NVIDIA comprimiam os realces duas vezes (branco SDR chegava à rede como 0,85 em vez de 0,94). |
| Pré-ajuste antes da rede (luzes/sombras) e preset "Visual Zorah" | Mexiam na entrada da rede fora do contrato da NVIDIA; o Zorah media 24 dB contra a NVIDIA. |
| Passes, reuso do ViT, escolha de fonte/formato de captura, modos de exibição 4/5, modo de luz | Sem ganho medido; a captura usa o formato nativo (FP16 scRGB em HDR, BGRA8 em SDR). |
| Gancho de mouse virtual (`Gancho.*`) | Não bloqueava o clique no jogo e travava a navegação com o overlay ligado. |

### Corrigido
- **Cor (Shaders.h, Temporal.cpp):** a rede recebe luz linear / branco de papel em SDR e HDR; o runtime aplica ombro + sRGB e a composição por razão (contrato do modo 1 da NVIDIA). Intensidade e ColorStrength pela `ComporReferencia`; gradação B/C no espaço da rede (ombro + sRGB) aplicada como razão, preservando realces HDR.
- **Quadriculado:** `UpscaleGuiado` comparava o quadro em sRGB com a entrada da rede em linear (pesos errados); agora ambos no mesmo espaço.
- **Mouse no jogo com o overlay ligado:** a janela do overlay voltou a ter `WS_EX_LAYERED` (sem ele o `WS_EX_TRANSPARENT` não deixa o clique atravessar para outro processo).
- **Ajuste não aparecia com a tela parada:** com um controle mexido, o último quadro é reprocessado por 0,6 s.
- **Queda no dump** de textura não criada (`GravaTex` com recurso nulo).

### Novo
- **Máquina de estados de entrada** (Painel + Overlay): Jogo → Abrindo (guarda foco/cursor, pega o foco, 120 ms) → Painel (entrada exclusiva; o overlay em tela cheia segura cliques fora do painel e um clique fora fecha) → Fechando (ignora entrada, 100 ms, devolve cursor e foco) → Jogo.
- `build.ps1` mata o overlay aberto antes de linkar.
- `ferramentas/avalia_runtime.py` (resposta da rede vs foto ON da NVIDIA) e `ferramentas/avalia_hdr.py` (saída final SDR vs HDR realista vs NVIDIA). O `--hdr-sintetico` agora entrega o SDR em luz linear × branco, como um jogo HDR (o antigo pré-invertia o joelho e escondia o erro).

### Medido
- SDR sem regressão: 21,91 / 22,95 dB (avalia_runtime, pares 2x/2xb).
- HDR = SDR: 44,8 / 46,2 dB entre si; 21,8 / 21,9 dB contra a NVIDIA (igual ao SDR).
- BF6 real (HDR 4K), tempo por quadro conforme a altura da rede: 540p 11,2 ms · 720p 15,1 · 900p 19,8 · 1080p 24,4 · 1440p 35,6 · 2160p 55,6.
- Pesos: os originais (já iguais ao NGX, 45,6–49,1 dB); os treinados foram reprovados na prática. `RESUMO_PROGRESSO_INT4_FP8.md` §2.5–2.6 descreve o treino, não o estado instalado.
