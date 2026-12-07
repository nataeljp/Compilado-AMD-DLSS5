# Resumo Técnico de Progresso — DLSS5-Overlay (Decisão Definitiva: Runtime FP8 + Treino PyTorch ROCm)

**Data:** 2026-12-06  
**GPU Alvo:** AMD Radeon RX 9070 (`gfx1201`)

> **Decisão Arquitetural Definitiva:** O runtime **`INT4` foi descartado** (latência de `~228 ms` em `1080p` e degradação/ruído visual 4-bit). O pipeline oficial passa a ser **100% `FP8`** (`LmxxfNrRuntime.dll` / `native-game-tiled-assets`, meta `<= 18 ms`) com **treino por gradiente exato na RX 9070 via PyTorch ROCm** (`D:\AI_Claude\venv_pytorch_rocm`). A chamada à `hip_int4_net.dll` durante o diagnóstico de paridade foi feita exclusivamente com `INT4_REF_FP32=1` (**modo `FP32` puro**, sem quantização INT4), apenas como oráculo matemático do grafo.

---

## 1. O que foi Implementado e Compilado

### 1.1 Runtime Nativo HIP INT4 (`runtime/hip_int4/`)
- **`runtime/hip_int4/ops_int4_gfx12.hip`** -> compilado para `bin/runtime/hip_int4/ops_int4_gfx12.hsaco`:
  - Kernels `W4A4` nativos RDNA4 (`v_wmma_i32_16x16x16_iu4` group_size=32): `quantize_g32_int4`, `gemm_int4_w4a4_g32_64x64`, `gemm_int4_w4a4_g32_128x32`, `gemm_int4_w4a4_g32_32x32`.
  - Kernels de suporte: `vit_gather_grid_f32` (`vw=(w64+3)&~3`, `vh=(h64+3)&~3`), `collect_act_absmax_f32`, `mse_sum_f32`, `res_add_f32` vetorizado (`float4`), `spatial_ops_f32` vetorizado (`float4`), `qkv_rmsnorm_f32`, `swin_attn_8x8_wmma`, `vit_attn_f32` (tiling LDS), `prefix_embed_f32`.
  - Correções matemáticas aplicadas em relação ao runtime oficial:
    - `post70-head` ajustado para `acc * 0.25 + rgb` clamped em `[0, 1]`.
    - `decSh` (`blocks 56..61`) e `post70` (`shift=3`).
    - Score clamps exatos: `[-6, +6]` no Swin e `[-3, +3]` no ViT.
- **`runtime/hip_int4/hip_int4_net.cpp`** -> compilado para `bin/runtime/hip_int4/hip_int4_net.dll`:
  - Stream HIP dedicada (`hipStreamCreateWithFlags`), seleção automática `W4A4` (ou `INT4_REF_FP32=1` / `INT4_W4A8`).
  - APIs exportadas: `Int4Net_Create`, `Int4Net_Destroy`, `Int4Net_Resize`, `Int4Net_Run(..., stageMs7)`, `Int4Net_CalibrateAllGPU`, `Int4Net_SaveCalib`, `Int4Net_LoadCalib` (com AutoLoad via `GetEnvironmentVariableA`), `Int4Net_SetParamMult`, `Int4Net_SetControls`, `Int4Net_SetLayerWeights`.
- **`build.ps1` / `DLSS5Overlay.exe`**:
  - Build limpo validado (`ok: D:\AI_Claude\DLSS5-Overlay\bin\DLSS5Overlay.exe`, exit code `0`).

### 1.2 Ferramentas de Alinhamento, Calibração e Treino (`ferramentas/`)
- **`referencia_nvidia/separadas/`**:
  - Separação das capturas lado-a-lado `2x.png` e `2xb.png` (`3840x2000`) em metade esquerda (`OFF`) e metade direita (`ON - NVIDIA 2x`), seguida de alinhamento pixel-a-pixel (`shift=(-75, 0)`, área útil `1843x2000`, correlação `0.9140` em `2x` e `0.8980` em `2xb`): `2x_off_aligned.png`, `2x_on_aligned.png`, `2xb_off_aligned.png`, `2xb_on_aligned.png`.
- **`ferramentas/calibra_int4_nvidia.py`**:
  - Corrigida a detecção de ROIs (`extract_rois`) usando `Haar Cascade` do OpenCV (rosto e olhos reais + testa/pele + cabelo real), eliminando recortes aleatórios:
    - `2x`: Olho `(503:689, 749:935)`, Testa/Pele `(385:556, 510:928)`, Cabelo `(81:489, 358:1080)`.
    - `2xb`: Olho `(187:315, 1651:1779)`, Testa/Pele `(177:241, 1605:1731)`, Cabelo `(85:208, 1559:1777)`.
- **`ferramentas/otimiza_pesos_nvidia.py`**:
  - Otimização SPSA testada em `868.608` pesos (`±10%`); reduziu `Score` de `0.30371 -> 0.25225`, mas introduziu ruído colorido por ser perturbação estocástica. Os `200` arquivos de `bin/runtime/native-game-tiled-assets` foram restaurados a partir de `native-game-tiled-assets-orig` para manter o runtime limpo.
- **`ferramentas/treina_fp8_rocm.py`**:
  - Implementação completa dos **71 blocos (`148.203.776` parâmetros)** em **PyTorch `2.9.1+rocm7.2.1`** rodando na **AMD Radeon RX 9070** (`D:\AI_Claude\venv_pytorch_rocm`), com loop de 5 rodadas (`±10%` por rodada) e exportação direta para `.f32`/`.f16` de `native-game-tiled-assets`.

---

## 2. Resultados Medidos e Diagnóstico Atual

### 2.1 Desempenho (`hip_int4_net.dll` W4A4)
- **`1920x1080` (`1:1`):** `228.21 ms` (`Pref+B0=30.31`, `C32=30.94`, `C64-256=33.13`, `C512E=5.81`, `ViT=17.45`, `Dec=68.93`, `Post70=32.38`).
- **`960x1024`:** `100.46 ms`.
- **Gargalo:** Os blocos pesados `C512E` levam `5.81 ms`, mas os blocos `C32` (`block0..4`, `66..69`, `post70`) ainda trafegam tensores intermediários em `FP32` na VRAM. Para atingir `<= 18 ms` no `hip_int4`, é necessário converter ativações intermediárias para `FP16` (`_Float16`) ou usar o runtime `FP8` existente (`LmxxfNrRuntime.dll` / `vulkan_fp8`).

### 2.2 Qualidade vs Referência NVIDIA (`2x.png` / `2xb.png`)
- **Teste `FP32` puro (`INT4_REF_FP32=1`):** Os pesos originais `native-game-tiled-assets` alteram a entrada em `mean|FP32-inp| = 0.0179` (`2x`) / `0.0212` (`2xb`), enquanto a referência NVIDIA altera `0.0652` / `0.0628` (`PSNR=21.07 dB` / `21.00 dB`). Isso confirma que ajustes escalares simples não reproduzem a re-iluminação facial da referência, exigindo o treino por gradiente exato das matrizes (`treina_fp8_rocm.py`).

### 2.3 Estado Atual da Paridade PyTorch ROCm (`treina_fp8_rocm.py`)
- O treino `task-2811` foi interrompido porque `eval_val()` em `960x1024` acusou divergência inicial (`PT vs HIP_FP32 = 10.65 dB`), enquanto em `256x256` havia batido `36.62 dB`.
- Diagnóstico parcial já confirmado em `block0`:
  - Primeiros quadrantes (`[:256, :256]` e `[256:512, :256]`): **`corr = 0.999999998`**.
  - Tensor completo (`1024x960`): `a mean/std = -0.1000 / 0.6793` vs `out0 mean/std = -0.0474 / 0.4481` — indicando divergência no `pcg_noise` ou `spatial_pad` na segunda metade horizontal (`x >= 256` ou `y >= 512`).

### 2.4 Erro de Arquitetura que Causou Lentidão (Crítico para INT4 e FP8)
Embora a conta matricial quantizada seja rápida (`C512E` levou apenas **`5,81 ms`** em `1080p`), o conjunto ficou lento (`228 ms` em `1080p`) por **3 falhas arquiteturais que também derrubam o desempenho do `FP8` se repetidas**:
1. **Ativações intermediárias em `FP32` (4 bytes) na VRAM:** Gravar e ler `dF32`, `dPing`, `dPong`, `dFeat`, `dAv`, `dSkips` e `dSkip0` em `FP32` multiplica por **4×** (vs `FP8`) ou **2×** (vs `FP16`) o tráfego de memória. Nos blocos de alta resolução (`block0`, `1..4`, `66..69`, `post70`), isso consome `~162 ms` só de banda de VRAM em `1080p`. **Regra obrigatória no `FP8`:** nenhuma ativação entre camadas pode trafegar em `FP32`; tudo deve permanecer em `FP8` (`1 byte`) ou `FP16` (`2 bytes`).
2. **Falta de fusão de kernels (`~950` dispatches por quadro):** Separar `Spatial -> Quantiza -> GEMM -> Res -> Norm` gera leituras/escritas extras na VRAM e overhead alto de lançamento no driver Windows/WDDM. **Regra obrigatória no `FP8`:** fundir `Quantiza/Ativação` na saída do GEMM e `Res/Spatial` (`act_poly_fp8`, `res_hrtz_fp8`, `qkv_rmsnorm_fp8`).
3. **Atenção ViT sem `WMMA` (`17,45 ms` em `1080p`):** Loop escalar `FP32` na atenção global do ViT vira gargalo; precisa usar hardware matricial `WMMA` (`FP16`/`FP8`) como no `swin_attn_8x8_wmma`.

---

## 2.5 Sessão 06/12 (noite) — paridade contra o runtime de PRODUÇÃO (não mais o hip_int4)

**Oráculo da rede crua (feito, funciona):**
- `main.cpp`: `--dump` grava `resposta_rede.bin` (RGBA16F) também no modo imagem.
- Com `DLSS5_CODEC_SRGB=1`, o codec passa a entrada direto (`saturate`) e a resposta é a saída da rede.
  - Config: `modelo:1, tomLocal:1, estruturaLocal:1, mascara:false`.
  - Entrada 1920x1080 → processamento 1920x1152 (linhas espelhadas `2*1080-2-y`).
- Resultado: o runtime muda pouco a entrada (PSNR 31 dB entrada→resposta).
- Sem o `SRGB_IO`, a resposta passa pelo codec HDR: linear/papel branco → ombro 0,75 → sRGB, e o caminho inverso na saída. Não serve de oráculo da rede.

**Correções no modelo PyTorch (`ferramentas/treina_fp8_rocm.py`), conferidas na referência numpy oficial (`runtime/lmxxf/fonte/Development/native_*_reference.py`):**
1. FP8 E4M3 simulado (`fq`, straight-through) nos mesmos pontos do runtime: entradas das matrizes, pesos, q/k/v, probabilidades e saída de bloco.
   - Sem isso, as ativações passam de 7.000 no quadro cheio; o runtime satura em ±448.
   - Só afeta o treino: o jogo continua no FP8 nativo, sem custo extra.
2. ViT: q normalizado × **5,65625** × escala (`native_vit_qkv_reference.py`). Faltava no PyTorch.
3. Permutação `ch` do ViT (herdada do hip_int4) desligada por padrão (`VIT_CH=0`), porque os pesos estão em ordem lógica. Medido: sozinha não muda a paridade.
4. Exportador:
   - pula o block39;
   - grava em `bin/runtime/native-game-tiled-assets-treinado` (cópia inteira do `-orig` mais os arquivos treinados), nunca no lugar.
   - **Ida e volta sem treino: 200 arquivos, 0 bytes diferentes.**

**Conferido igual ao runtime:**
- formato dos pesos `.f32/.f16` (matrizes [saída, entrada]; empacotamento WMMA feito na carga);
- ordem de shift do encoder e do decoder (`Shift()` em `hip_reference_network.h`) e post70 com shift 3;
- pooling médio 2x2;
- exp aproximado ≈ exp(s) com corte ±6 (Swin) e ±3 (ViT);
- entrada do bloco 0 (`preblock_mix_reference.py`) e fórmula do post70 (`acc*0.25 + rgb`);
- atenção do ViT global (não por grupos).

**AINDA DIVERGE:** PyTorch vs rede crua no quadro 1920x1152 dá `corr 0,29`, PSNR 7,9 dB.
- No recorte 512x512 o PyTorch fica estável.
- Com o recorte repetido até 1920x1152, o decoder (blocos 65–69) chega a 512.
- Causa não encontrada. **Por isso o treino NÃO foi rodado:** treinar uma função diferente da do runtime estraga os pesos exportados.
- Diferença conhecida ainda não aplicada no PyTorch: `mh_pool` zera o que fica fora da região válida (1080 de 1152 linhas) nos poolings. Isso só afeta a borda de baixo.

**Dump por estágio do runtime (tentado, não funcionou):**
- `DLSS5_HIP_STAGE_DIR` foi ligado em `LmxxfProductionOptions.h` e `native_hip_network.h` (só com a variável; não muda nada sem ela).
- DLL de diagnóstico: `runtime/lmxxf/fonte/build_msvc/LmxxfNrRuntime_diag.dll`, compilada direto com `cl`. **Não usar `compilar.ps1`: ele dá `reset --hard` na fonte se o hash do patch mudar.**
- Rodou com `DLSS5_HIP_SWIN_RUN=0` e não gravou nada: o caminho do quadro não chega ao `Stage()` com o `dump_dir`. A `lmxxf_upstream.dll` de produção foi restaurada (hash conferido).

## 2.6 Resultado do treino (06/12, fim)
- O runtime recusa matriz que não seja FP8 E4M3 exato ("matrix weight not exact finite FP8") e envenena a sessão. Agora o exportador grava as matrizes já quantizadas em FP8.
- Treino: 5 rodadas × 100 passos, ±10% por rodada, em recortes de 384 px. Checkpoints em `bin/runtime/treino_ckpt/rodadaN.pt`.
- Pesos finais: `bin/runtime/native-game-tiled-assets-treinado`.
- Medição no runtime real (`ferramentas/avalia_runtime.py`, codec normal, PSNR contra a captura ON da NVIDIA):

| Par | Pesos | Imagem inteira | Olho | Testa | Cabelo |
|---|---|---|---|---|---|
| 2x | original | 21,91 | 19,86 | 20,57 | 22,13 |
| 2x | treinado | **28,00** | 34,2 | 34,3 | 30,9 |
| 2xb | original | 22,95 | 21,76 | 24,64 | 26,49 |
| 2xb | treinado | **29,34** | 34,5 | 36,1 | 34,6 |

- Tempo: 10,9 ms por quadro em 1080p (meta ≤ 18 ms).
- Ressalva: treino e medição usam os mesmos 2 pares, os únicos que existem. Ainda falta ver em jogo se generaliza.
- Ativar: copiar os `.f32`/`.f16` de `-treinado` sobre `native-game-tiled-assets`. Voltar: copiar os do `-orig`.

## 3. Próximos Passos Recomendados
0. **Achar um oráculo por estágio.** Seguir no código onde o quadro do runtime passa (`RunGraph` / `EnqueueRaw` / bridge) e por que o `Stage()` não grava. Depois comparar bloco a bloco: block0, ds4/8/14/22, head, block38, up39…post70. Corrigir o primeiro estágio com corr < 0,999 e repetir.
1. Finalizar o alinhamento `PT vs HIP_FP32` na segunda metade do `block0` em `treina_fp8_rocm.py` (atingir `corr > 0.999` em `960x1024` completo).
2. Executar o treino por gradiente exato em `D:\AI_Claude\venv_pytorch_rocm` (`5 rodadas x 10%`), exportando os pesos finais para `bin/runtime/native-game-tiled-assets` (`FP8` / `LmxxfNrRuntime.dll`).
3. Validar visualmente com zooms reais (`Olho`, `Testa/Pele`, `Cabelo`) e validar latência `<= 18 ms` no runtime `FP8` / `DLSS5Overlay.exe`.
