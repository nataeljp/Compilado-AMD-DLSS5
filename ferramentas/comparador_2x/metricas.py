"""Métricas visuais, análise Black-Box (A->B vs A->C) e vetor Δ para DLSS 5.

Trata os pipelines como caixa-preta sobre:
  A = Original (DLSS 5 OFF)
  B = NVIDIA Nativa 2X (DLSS 5 ON - 2X)
  C = DLSS5 Overlay 2X (saída em tempo real ou 2160p)

Calcula:
  - Vetor de transformações visuais Δ = g(B, C): microcontraste, subsurface, fios finos,
    brilho especular, sombras, ruído residual, luz global e croma.
  - Decomposição A->B vs A->C: Lost (A->B), Recovered (A->C vs B), Aligned (B∩C) e Invented.
"""

from __future__ import annotations

import json
import os
from dataclasses import dataclass
from typing import Dict, Tuple

import cv2
import numpy as np


@dataclass
class ParAlinhado:
    """Par Original (OFF) e Referência NVIDIA (ON - 2X) alinhados pixel a pixel."""

    nome: str
    caminho: str
    orig_rgb: np.ndarray        # uint8 HxWx3 RGB (A)
    nvidia_rgb: np.ndarray      # uint8 HxWx3 RGB (B)
    mascara: np.ndarray         # bool HxW (True fora da faixa de selos de texto)
    shift_dx: int
    shift_dy: int
    correlacao_alinhamento: float


def _detectar_faixa_selos(h: int) -> int:
    """Retorna o limite vertical (y_max) acima da faixa de selos 'DLSS 5 OFF/ON'."""
    return int(round(h * 0.89))


def carregar_par_alinhado(caminho: str, nome: str | None = None) -> ParAlinhado:
    """Carrega imagem lado a lado (esquerda=OFF, direita=NVIDIA 2X) e alinha as metades."""
    bgr = cv2.imread(caminho, cv2.IMREAD_COLOR)
    if bgr is None:
        raise FileNotFoundError(f"Não foi possível abrir a imagem: {caminho}")
    rgb = cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB)
    h, w = rgb.shape[:2]
    meio = w // 2
    esq = rgb[:, : meio - 4]
    dir_ = rgb[:, meio + 4 :]
    larg_min = min(esq.shape[1], dir_.shape[1])
    esq = esq[:, :larg_min]
    dir_ = dir_[:, :larg_min]

    y_lim = _detectar_faixa_selos(h)
    g_esq = cv2.cvtColor(esq[:y_lim], cv2.COLOR_RGB2GRAY).astype(np.float32)
    g_dir = cv2.cvtColor(dir_[:y_lim], cv2.COLOR_RGB2GRAY).astype(np.float32)
    (dx_f, dy_f), resp = cv2.phaseCorrelate(g_esq, g_dir)
    dx = int(round(dx_f))
    dy = int(round(dy_f))

    m_x, m_y = max(32, larg_min // 8), max(32, y_lim // 8)
    tmpl = esq[m_y : y_lim - m_y, m_x : larg_min - m_x]
    if tmpl.shape[0] > 64 and tmpl.shape[1] > 64:
        res = cv2.matchTemplate(dir_[:y_lim], tmpl, cv2.TM_CCOEFF_NORMED)
        _, max_corr, _, max_loc = cv2.minMaxLoc(res)
        dx = max_loc[0] - m_x
        dy = max_loc[1] - m_y
        resp = float(max_corr)

    x_e0 = max(0, -dx)
    x_e1 = min(larg_min, larg_min - dx)
    x_d0 = max(0, dx)
    x_d1 = min(larg_min, larg_min + dx)

    y_e0 = max(0, -dy)
    y_e1 = min(h, h - dy)
    y_d0 = max(0, dy)
    y_d1 = min(h, h + dy)

    orig_al = np.ascontiguousarray(esq[y_e0:y_e1, x_e0:x_e1])
    nv_al = np.ascontiguousarray(dir_[y_d0:y_d1, x_d0:x_d1])

    ha, wa = orig_al.shape[:2]
    mascara = np.ones((ha, wa), dtype=bool)
    mascara[_detectar_faixa_selos(ha) :, :] = False

    return ParAlinhado(
        nome=nome or os.path.basename(caminho),
        caminho=caminho,
        orig_rgb=orig_al,
        nvidia_rgb=nv_al,
        mascara=mascara,
        shift_dx=dx,
        shift_dy=dy,
        correlacao_alinhamento=float(resp),
    )


def juntar_pares_vertical(pares: list[ParAlinhado]) -> ParAlinhado:
    """Concatena múltiplos pares alinhados verticalmente usando a menor largura comum."""
    w_min = min(p.orig_rgb.shape[1] for p in pares)
    return ParAlinhado(
        nome=" + ".join(p.nome for p in pares),
        caminho=" | ".join(p.caminho for p in pares),
        orig_rgb=np.vstack([p.orig_rgb[:, :w_min] for p in pares]),
        nvidia_rgb=np.vstack([p.nvidia_rgb[:, :w_min] for p in pares]),
        mascara=np.vstack([p.mascara[:, :w_min] for p in pares]),
        shift_dx=pares[0].shift_dx,
        shift_dy=pares[0].shift_dy,
        correlacao_alinhamento=float(np.mean([p.correlacao_alinhamento for p in pares])),
    )


def _srgb_para_lab(rgb01: np.ndarray) -> np.ndarray:
    """Converte imagem RGB [0, 1] float32 para CIELAB (L* 0..100, a*, b*) via OpenCV SIMD."""
    return cv2.cvtColor(rgb01, cv2.COLOR_RGB2Lab)


def _bandas_luma(L: np.ndarray) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Separa L* em grande escala (luz), definição/microcontraste (2..10px) e detalhe fino (<2px)."""
    g2 = cv2.GaussianBlur(L, (0, 0), 2.0)
    g10 = cv2.GaussianBlur(L, (0, 0), 10.0)
    g16 = cv2.GaussianBlur(L, (0, 0), 16.0)
    return g16, g2 - g10, L - g2


def calcular_metricas(
    orig_rgb: np.ndarray,
    nvidia_rgb: np.ndarray,
    overlay_rgb: np.ndarray,
    mascara: np.ndarray | None = None,
    max_lado_analise: int = 0,
) -> Dict:
    """Calcula métricas completas, vetor Δ = g(B, C) e decomposição A->B vs A->C."""
    if max_lado_analise > 0 and max(orig_rgb.shape[:2]) > max_lado_analise:
        escala = max_lado_analise / float(max(orig_rgb.shape[:2]))
        nw = max(64, int(round(orig_rgb.shape[1] * escala)))
        nh = max(64, int(round(orig_rgb.shape[0] * escala)))
        orig_rgb = cv2.resize(orig_rgb, (nw, nh), interpolation=cv2.INTER_AREA)
        nvidia_rgb = cv2.resize(nvidia_rgb, (nw, nh), interpolation=cv2.INTER_AREA)
        overlay_rgb = cv2.resize(overlay_rgb, (nw, nh), interpolation=cv2.INTER_AREA)
        if mascara is not None:
            mascara = cv2.resize(mascara.astype(np.uint8), (nw, nh), interpolation=cv2.INTER_NEAREST) > 0

    h, w = orig_rgb.shape[:2]
    if mascara is None:
        mascara = np.ones((h, w), dtype=bool)
    else:
        kernel = np.ones((7, 7), dtype=np.uint8)
        mascara = cv2.erode(mascara.astype(np.uint8), kernel) > 0
        if not np.any(mascara):
            mascara = np.ones((h, w), dtype=bool)

    A = orig_rgb.astype(np.float32) / 255.0
    B = nvidia_rgb.astype(np.float32) / 255.0
    C = overlay_rgb.astype(np.float32) / 255.0

    # Fidelidade geral B vs C
    diff_bc = (C - B)[mascara]
    diff_ba = (A - B)[mascara]
    mse_ov = float(np.mean(diff_bc ** 2))
    mse_or = float(np.mean(diff_ba ** 2))
    psnr_ov = float(10.0 * np.log10(1.0 / max(mse_ov, 1e-10)))
    psnr_or = float(10.0 * np.log10(1.0 / max(mse_or, 1e-10)))
    rmse_255 = float(np.sqrt(mse_ov) * 255.0)
    mae_255 = float(np.mean(np.abs(diff_bc)) * 255.0)

    e_ab = (B - A)[mascara]
    e_ac = (C - A)[mascara]
    e_ab_f = e_ab.ravel()
    e_ac_f = e_ac.ravel()
    denom_ab = float(np.dot(e_ab_f, e_ab_f))
    denom_ac = float(np.dot(e_ac_f, e_ac_f))
    std_ab = float(np.std(e_ab_f))
    std_ac = float(np.std(e_ac_f))
    corr_ed = float(np.corrcoef(e_ac_f, e_ab_f)[0, 1]) if std_ab > 1e-6 and std_ac > 1e-6 else 0.0
    ganho_ed = float(np.dot(e_ac_f, e_ab_f) / max(denom_ab, 1e-9))

    # Conversão para CIELAB
    La_lab = _srgb_para_lab(A)
    Lb_lab = _srgb_para_lab(B)
    Lc_lab = _srgb_para_lab(C)

    La, Lb, Lc = La_lab[..., 0], Lb_lab[..., 0], Lc_lab[..., 0]
    Ca = np.hypot(La_lab[..., 1], La_lab[..., 2])
    Cb = np.hypot(Lb_lab[..., 1], Lb_lab[..., 2])
    Cc = np.hypot(Lc_lab[..., 1], Lc_lab[..., 2])

    dE = float(np.linalg.norm(Lc_lab[mascara] - Lb_lab[mascara], axis=-1).mean())
    dE_or = float(np.linalg.norm(La_lab[mascara] - Lb_lab[mascara], axis=-1).mean())

    la_m = La[mascara]
    lb_m = Lb[mascara]
    lc_m = Lc[mascara]

    m_sombra = mascara & (La < 25.0)
    m_medio = mascara & (La >= 25.0) & (La < 65.0)
    m_claro = mascara & (La >= 65.0)
    # Máscara aproximada de tons de pele / quentes médios (a* > 2, b* > 2, luminância média)
    m_pele = mascara & (La >= 20.0) & (La < 78.0) & (La_lab[..., 1] > 2.0) & (La_lab[..., 2] > 2.0)

    passo_p = max(1, la_m.size // 65536)
    lim_top3 = float(np.percentile(la_m[::passo_p], 97.0))
    m_reflexo = mascara & (La >= lim_top3)

    def media_m(arr: np.ndarray, m: np.ndarray) -> float:
        return float(arr[m].mean()) if np.any(m) else 0.0

    def std_m(arr: np.ndarray, m: np.ndarray) -> float:
        return float(np.std(arr[m])) if np.any(m) else 0.0

    p_a = np.percentile(la_m[::passo_p], [10, 50, 90, 99])
    p_b = np.percentile(lb_m[::passo_p], [10, 50, 90, 99])
    p_c = np.percentile(lc_m[::passo_p], [10, 50, 90, 99])

    luz_a, def_a, fino_a = _bandas_luma(La)
    luz_b, def_b, fino_b = _bandas_luma(Lb)
    luz_c, def_c, fino_c = _bandas_luma(Lc)

    # Gradientes / áreas lisas vs áreas de fios/bordas
    sob_a = np.sqrt(cv2.Sobel(La, cv2.CV_32F, 1, 0, ksize=3) ** 2 + cv2.Sobel(La, cv2.CV_32F, 0, 1, ksize=3) ** 2)
    sob_b = np.sqrt(cv2.Sobel(Lb, cv2.CV_32F, 1, 0, ksize=3) ** 2 + cv2.Sobel(Lb, cv2.CV_32F, 0, 1, ksize=3) ** 2)
    sob_c = np.sqrt(cv2.Sobel(Lc, cv2.CV_32F, 1, 0, ksize=3) ** 2 + cv2.Sobel(Lc, cv2.CV_32F, 0, 1, ksize=3) ** 2)

    sob_am = sob_a[mascara][::passo_p]
    lim_liso = float(np.percentile(sob_am, 25.0))
    lim_fios = float(np.percentile(sob_am, 75.0))
    m_liso = mascara & (sob_a <= lim_liso)
    m_fios = mascara & (sob_a >= lim_fios)

    def corr_banda(bc: np.ndarray, bb: np.ndarray, ba: np.ndarray) -> Tuple[float, float]:
        d1 = (bc - ba)[mascara]
        d2 = (bb - ba)[mascara]
        if np.std(d1) < 1e-6 or np.std(d2) < 1e-6:
            return 0.0, 0.0
        c = float(np.corrcoef(d1, d2)[0, 1])
        g = float(np.dot(d1, d2) / max(float(np.dot(d2, d2)), 1e-9))
        return c, g

    corr_luz, ganho_luz = corr_banda(luz_c, luz_b, luz_a)
    corr_def, ganho_def = corr_banda(def_c, def_b, def_a)
    corr_fino, ganho_fino = corr_banda(fino_c, fino_b, fino_a)

    # ---- Decomposição Black-Box A -> B vs A -> C (Lost / Recovered / Aligned / Invented) ----
    # 1) Em energia estrutural de detalhe (A -> B): o que A tinha de textura/detalhe que diminuiu em B
    hf_a = np.abs(fino_a[mascara]) + 0.5 * np.abs(def_a[mascara])
    hf_b = np.abs(fino_b[mascara]) + 0.5 * np.abs(def_b[mascara])
    hf_c = np.abs(fino_c[mascara]) + 0.5 * np.abs(def_c[mascara])

    lost_ab_px = np.maximum(0.0, hf_a - hf_b)
    soma_hf_a = float(np.sum(hf_a))
    soma_lost_ab = float(np.sum(lost_ab_px))
    lost_ab_pct = 100.0 * soma_lost_ab / max(soma_hf_a, 1e-6)

    # Recovered: quanto do detalhe perdido de A em B voltou a aparecer em C (limitado ao que A tinha)
    recov_px = np.minimum(lost_ab_px, np.maximum(0.0, hf_c - hf_b))
    recovered_pct = 100.0 * float(np.sum(recov_px)) / max(soma_lost_ab, 1e-6)

    # 2) Decomposição vetorial da edição E_AC = (C - A) sobre E_AB = (B - A):
    #    Aligned = projeção positiva de E_AC na direção de E_AB
    #    Invented = componente de E_AC ortogonal a E_AB + excesso positivo além de E_AB
    proj_esc = float(np.dot(e_ac_f, e_ab_f)) / max(denom_ab, 1e-9)
    proj_esc_pos = max(0.0, proj_esc)
    if denom_ac > 1e-9:
        alinhado_vec = min(proj_esc_pos, 1.0) * e_ab_f
        energia_alinhada = float(np.dot(alinhado_vec, alinhado_vec))
        aligned_pct = 100.0 * float(np.sqrt(energia_alinhada) / max(np.sqrt(denom_ab), 1e-9))
        resid_vec = e_ac_f - min(proj_esc_pos, 1.0) * e_ab_f
        invented_pct = 100.0 * float(np.linalg.norm(resid_vec) / max(np.linalg.norm(e_ac_f), 1e-9))
        # Shift tonal: diferença média global (luz/cor) vs mudança estrutural
        shift_global = float(np.linalg.norm(np.mean(diff_bc, axis=0)))
        shift_pct = 100.0 * shift_global / max(float(np.sqrt(mse_ov)), 1e-9)
    else:
        aligned_pct = 0.0
        invented_pct = 0.0
        shift_pct = 0.0

    # ---- Vetor Δ = g(B, C) normalizado (escala intuitiva ~ -1..+1) ----
    # pele/tons médios: microcontraste (definição 2..10px) e subsurface (suavidade / redução de ruído fino + croma quente)
    micro_pele_b = std_m(def_b, m_pele if np.any(m_pele) else m_medio)
    micro_pele_c = std_m(def_c, m_pele if np.any(m_pele) else m_medio)
    d_pele_micro = (micro_pele_c - micro_pele_b) / max(micro_pele_b, 1e-3)

    # Subsurface: combinação de suavidade de grão na pele com ganho de calor/luminância média na pele
    sub_b = media_m(Ca, m_pele if np.any(m_pele) else m_medio)
    sub_c = media_m(Cc, m_pele if np.any(m_pele) else m_medio)
    d_pele_sub = (sub_c - sub_b) / 100.0

    # Fios finos e bordas em áreas texturizadas
    fino_fios_b = std_m(fino_b, m_fios)
    fino_fios_c = std_m(fino_c, m_fios)
    d_fios_finos = (fino_fios_c - fino_fios_b) / max(fino_fios_b, 1e-3)

    borda_b = media_m(sob_b, m_fios)
    borda_c = media_m(sob_c, m_fios)
    d_bordas = (borda_c - borda_b) / max(borda_b, 1e-3)

    # Ruído residual em áreas lisas
    ruido_b = std_m(fino_b, m_liso)
    ruido_c = std_m(fino_c, m_liso)
    d_ruido = (ruido_c - ruido_b) / max(ruido_b, 1e-3)

    # Brilho especular / reflexos, luz global, sombras e cor
    refl_b = media_m(Lb, m_reflexo)
    refl_c = media_m(Lc, m_reflexo)
    d_especular = (refl_c - refl_b) / 100.0

    d_luz_global = float((lc_m.mean() - lb_m.mean()) / 100.0)
    d_sombras = float((media_m(Lc, m_sombra) - media_m(Lb, m_sombra)) / 100.0)
    d_saturacao = float((Cc[mascara].mean() - Cb[mascara].mean()) / 100.0)

    drgb = (diff_bc * 255.0).mean(axis=0)
    mov_ov = float(np.mean(np.abs(e_ac)) * 255.0)

    return {
        "resolucao_analise": f"{w}x{h}",
        "overlay_ativo": bool(mov_ov > 0.35),
        "atividade_overlay_255": round(mov_ov, 3),
        "geral": {
            "psnr_overlay_vs_nvidia_db": round(psnr_ov, 2),
            "psnr_original_vs_nvidia_db": round(psnr_or, 2),
            "rmse_255": round(rmse_255, 2),
            "mae_255": round(mae_255, 2),
            "deltaE_overlay_vs_nvidia": round(dE, 2),
            "deltaE_original_vs_nvidia": round(dE_or, 2),
            "corr_edicao": round(corr_ed, 3),
            "ganho_edicao": round(ganho_ed, 3),
        },
        "vetor_delta": {
            "pele_microcontraste": round(float(d_pele_micro), 3),
            "pele_subsurface": round(float(d_pele_sub), 3),
            "fios_finos": round(float(d_fios_finos), 3),
            "nitidez_bordas": round(float(d_bordas), 3),
            "ruido_residual": round(float(d_ruido), 3),
            "brilho_especular": round(float(d_especular), 3),
            "luz_global": round(float(d_luz_global), 3),
            "sombras": round(float(d_sombras), 3),
            "cor_saturacao": round(float(d_saturacao), 3),
        },
        "blackbox_abc": {
            "lost_A_para_B_pct": round(float(lost_ab_pct), 1),
            "recovered_B_para_C_pct": round(float(recovered_pct), 1),
            "aligned_B_inter_C_pct": round(float(aligned_pct), 1),
            "invented_em_C_pct": round(float(invented_pct), 1),
            "shift_global_pct": round(float(shift_pct), 1),
        },
        "luz": {
            "L_original": round(float(la_m.mean()), 2),
            "L_nvidia": round(float(lb_m.mean()), 2),
            "L_overlay": round(float(lc_m.mean()), 2),
            "delta_L_overlay_menos_nvidia": round(float(lc_m.mean() - lb_m.mean()), 2),
            "corr_grande_escala": round(corr_luz, 3),
            "ganho_grande_escala": round(ganho_luz, 3),
        },
        "sombras": {
            "L_original": round(media_m(La, m_sombra), 2),
            "L_nvidia": round(media_m(Lb, m_sombra), 2),
            "L_overlay": round(media_m(Lc, m_sombra), 2),
            "delta_L": round(media_m(Lc, m_sombra) - media_m(Lb, m_sombra), 2),
            "p10_original": round(float(p_a[0]), 2),
            "p10_nvidia": round(float(p_b[0]), 2),
            "p10_overlay": round(float(p_c[0]), 2),
            "delta_p10": round(float(p_c[0] - p_b[0]), 2),
        },
        "meios_tons": {
            "L_original": round(media_m(La, m_medio), 2),
            "L_nvidia": round(media_m(Lb, m_medio), 2),
            "L_overlay": round(media_m(Lc, m_medio), 2),
            "delta_L": round(media_m(Lc, m_medio) - media_m(Lb, m_medio), 2),
            "p50_nvidia": round(float(p_b[1]), 2),
            "p50_overlay": round(float(p_c[1]), 2),
        },
        "realces_e_reflexos": {
            "L_claros_original": round(media_m(La, m_claro), 2),
            "L_claros_nvidia": round(media_m(Lb, m_claro), 2),
            "L_claros_overlay": round(media_m(Lc, m_claro), 2),
            "delta_L_claros": round(media_m(Lc, m_claro) - media_m(Lb, m_claro), 2),
            "p90_nvidia": round(float(p_b[2]), 2),
            "p90_overlay": round(float(p_c[2]), 2),
            "delta_p90": round(float(p_c[2] - p_b[2]), 2),
            "p99_nvidia": round(float(p_b[3]), 2),
            "p99_overlay": round(float(p_c[3]), 2),
            "delta_p99": round(float(p_c[3] - p_b[3]), 2),
            "top3_reflexo_original": round(media_m(La, m_reflexo), 2),
            "top3_reflexo_nvidia": round(refl_b, 2),
            "top3_reflexo_overlay": round(refl_c, 2),
            "delta_top3_reflexo": round(refl_c - refl_b, 2),
        },
        "cor": {
            "croma_original": round(float(Ca[mascara].mean()), 2),
            "croma_nvidia": round(float(Cb[mascara].mean()), 2),
            "croma_overlay": round(float(Cc[mascara].mean()), 2),
            "delta_croma": round(float(Cc[mascara].mean() - Cb[mascara].mean()), 2),
            "croma_sombra_ov_nv": round(media_m(Cc, m_sombra) - media_m(Cb, m_sombra), 2),
            "croma_medio_ov_nv": round(media_m(Cc, m_medio) - media_m(Cb, m_medio), 2),
            "croma_claro_ov_nv": round(media_m(Cc, m_claro) - media_m(Cb, m_claro), 2),
            "desvio_rgb_255": [round(float(drgb[0]), 2), round(float(drgb[1]), 2), round(float(drgb[2]), 2)],
        },
        "detalhes": {
            "fino_original": round(float(np.std(fino_a[mascara])), 3),
            "fino_nvidia": round(float(np.std(fino_b[mascara])), 3),
            "fino_overlay": round(float(np.std(fino_c[mascara])), 3),
            "razao_fino_ov_nv": round(float(np.std(fino_c[mascara])) / max(float(np.std(fino_b[mascara])), 1e-6), 3),
            "corr_fino": round(corr_fino, 3),
            "ganho_fino": round(ganho_fino, 3),
            "definicao_original": round(float(np.std(def_a[mascara])), 3),
            "definicao_nvidia": round(float(np.std(def_b[mascara])), 3),
            "definicao_overlay": round(float(np.std(def_c[mascara])), 3),
            "razao_definicao_ov_nv": round(float(np.std(def_c[mascara])) / max(float(np.std(def_b[mascara])), 1e-6), 3),
            "corr_definicao": round(corr_def, 3),
            "ganho_definicao": round(ganho_def, 3),
            "razao_bordas_ov_nv": round(float(np.mean(sob_c[mascara])) / max(float(np.mean(sob_b[mascara])), 1e-6), 3),
        },
    }


def gerar_mapa_visual(
    orig_rgb: np.ndarray,
    nvidia_rgb: np.ndarray,
    overlay_rgb: np.ndarray,
    modo: str,
    ganho: float = 4.0,
    split_x: float = 0.5,
) -> np.ndarray:
    """Gera imagem RGB uint8 representando visualmente a diferença escolhida."""
    if modo == "overlay":
        return overlay_rgb
    if modo == "nvidia":
        return nvidia_rgb
    if modo == "original":
        return orig_rgb
    if modo == "slider":
        h, w = nvidia_rgb.shape[:2]
        corte = int(np.clip(round(split_x * w), 0, w))
        out = overlay_rgb.copy()
        out[:, :corte] = nvidia_rgb[:, :corte]
        out[:, max(0, corte - 1) : min(w, corte + 2)] = np.array([118, 185, 0], dtype=np.uint8)
        return out

    nv = nvidia_rgb.astype(np.float32)
    ov = overlay_rgb.astype(np.float32)
    orig = orig_rgb.astype(np.float32)

    if modo == "diff_abs":
        return np.clip(np.abs(ov - nv) * ganho, 0, 255).astype(np.uint8)

    if modo == "diff_invented":
        # Mostra em magenta/ciano o que C adicionou fora da direção A->B (Invented)
        eb = nv - orig
        ec = ov - orig
        norm_b = np.sum(eb * eb, axis=-1, keepdims=True) + 1e-4
        proj = np.clip(np.sum(ec * eb, axis=-1, keepdims=True) / norm_b, 0.0, 1.0)
        resid = np.abs(ec - proj * eb) * ganho
        return np.clip(nv * 0.20 + resid, 0, 255).astype(np.uint8)

    luma = np.array([0.2126, 0.7152, 0.0722], dtype=np.float32)
    ynv = nv @ luma
    yov = ov @ luma
    dy = (yov - ynv) * ganho

    if modo == "diff_luz":
        base = nv * 0.22
        pos = np.clip(dy, 0, 255)
        neg = np.clip(-dy, 0, 255)
        out = base.copy()
        out[..., 0] = np.clip(base[..., 0] + pos, 0, 255)
        out[..., 1] = np.clip(base[..., 1] + 0.35 * pos + 0.35 * neg, 0, 255)
        out[..., 2] = np.clip(base[..., 2] + neg, 0, 255)
        return out.astype(np.uint8)

    if modo == "diff_sombra":
        peso = np.clip((75.0 - ynv) / 55.0, 0.0, 1.0)
        base = nv * 0.18
        pos = np.clip(dy * peso * 1.4, 0, 255)
        neg = np.clip(-dy * peso * 1.4, 0, 255)
        out = base.copy()
        out[..., 0] = np.clip(base[..., 0] + pos, 0, 255)
        out[..., 1] = np.clip(base[..., 1] + 0.45 * pos + 0.25 * neg, 0, 255)
        out[..., 2] = np.clip(base[..., 2] + neg, 0, 255)
        return out.astype(np.uint8)

    if modo == "diff_reflexo":
        peso = np.clip((ynv - 130.0) / 70.0, 0.0, 1.0)
        base = nv * 0.18
        pos = np.clip(dy * peso * 1.4, 0, 255)
        neg = np.clip(-dy * peso * 1.4, 0, 255)
        out = base.copy()
        out[..., 0] = np.clip(base[..., 0] + pos, 0, 255)
        out[..., 1] = np.clip(base[..., 1] + 0.85 * pos + 0.45 * neg, 0, 255)
        out[..., 2] = np.clip(base[..., 2] + neg, 0, 255)
        return out.astype(np.uint8)

    if modo == "diff_cor":
        cnv = nv - ynv[..., None]
        cov = ov - yov[..., None]
        dc = np.abs(cov - cnv) * ganho * 1.5
        return np.clip(nv * 0.2 + dc, 0, 255).astype(np.uint8)

    if modo == "diff_detalhe":
        fnv = np.abs(ynv - cv2.GaussianBlur(ynv, (0, 0), 2.0))
        fov = np.abs(yov - cv2.GaussianBlur(yov, (0, 0), 2.0))
        dd = (fov - fnv) * ganho * 2.0
        base = nv * 0.22
        mais_ov = np.clip(dd, 0, 255)
        mais_nv = np.clip(-dd, 0, 255)
        out = base.copy()
        out[..., 0] = np.clip(base[..., 0] + mais_nv, 0, 255)
        out[..., 1] = np.clip(base[..., 1] + mais_ov, 0, 255)
        out[..., 2] = np.clip(base[..., 2] + mais_nv, 0, 255)
        return out.astype(np.uint8)

    return np.clip(np.abs(ov - nv) * ganho, 0, 255).astype(np.uint8)


def formatar_osd_compacto(m: Dict, latencia_ms: float = 0.0, info_overlay: str = "") -> str:
    """Formata bloco estilo mostrador de FPS (OSD) para o HUD flutuante na tela."""
    g = m["geral"]
    vd = m["vetor_delta"]
    bb = m["blackbox_abc"]
    dr, dg, db = m["cor"]["desvio_rgb_255"]
    st = "ATIVO" if m["overlay_ativo"] else "DESLIGADO"
    linhas = [
        f"DLSS5 MONITOR 4K | {st} | {m['resolucao_analise']} | {latencia_ms:4.0f}ms | {info_overlay}",
        f"PSNR {g['psnr_overlay_vs_nvidia_db']:5.2f}dB (OFF:{g['psnr_original_vs_nvidia_db']:5.2f}) | ΔE {g['deltaE_overlay_vs_nvidia']:5.2f} | Corr {g['corr_edicao']:5.3f} | Ganho {g['ganho_edicao']:5.3f}x",
        "Δ (Overlay vs NVIDIA):",
        f"  pele/tons : {vd['pele_microcontraste']:+.3f} microcontraste   {vd['pele_subsurface']:+.3f} subsurface",
        f"  fios/det. : {vd['fios_finos']:+.3f} fios finos       {vd['nitidez_bordas']:+.3f} bordas     {vd['ruido_residual']:+.3f} ruido",
        f"  luz/refl. : {vd['luz_global']:+.3f} luz global       {vd['brilho_especular']:+.3f} especular  {vd['sombras']:+.3f} sombras",
        f"  cor/croma : {vd['cor_saturacao']:+.3f} saturacao        RGB({dr:+.1f}, {dg:+.1f}, {db:+.1f})",
        "A→B (NVIDIA) vs A→C (Overlay):",
        f"  Lost(A→B): {bb['lost_A_para_B_pct']:5.1f}% | Recovered(C): {bb['recovered_B_para_C_pct']:5.1f}% | Aligned(B∩C): {bb['aligned_B_inter_C_pct']:5.1f}% | Invented: {bb['invented_em_C_pct']:5.1f}%",
    ]
    return "\n".join(linhas)


def formatar_relatorio_texto(m: Dict, contexto: str = "") -> str:
    """Formata relatório legível por humanos e pelo agente."""
    g = m["geral"]
    vd = m["vetor_delta"]
    bb = m["blackbox_abc"]
    lz = m["luz"]
    sb = m["sombras"]
    md = m["meios_tons"]
    rf = m["realces_e_reflexos"]
    cr = m["cor"]
    dt = m["detalhes"]
    dr, dg, db = cr["desvio_rgb_255"]
    linhas = [
        "=== RELATÓRIO BLACK-BOX DLSS 5 (A=Original | B=NVIDIA 2X | C=Overlay 2X) ===",
        f"Contexto: {contexto or '-'} | Resolução: {m['resolucao_analise']} | Overlay ativo: {m['overlay_ativo']} (ativ={m['atividade_overlay_255']}/255)",
        "",
        "[VETOR Δ = g(B, C)  (Overlay vs NVIDIA)]",
        f"  pele/tons  : {vd['pele_microcontraste']:+.3f} microcontraste | {vd['pele_subsurface']:+.3f} subsurface",
        f"  fios/det.  : {vd['fios_finos']:+.3f} fios finos     | {vd['nitidez_bordas']:+.3f} bordas | {vd['ruido_residual']:+.3f} ruído",
        f"  luz/refl.  : {vd['luz_global']:+.3f} luz global     | {vd['brilho_especular']:+.3f} especular | {vd['sombras']:+.3f} sombras",
        f"  cor        : {vd['cor_saturacao']:+.3f} saturação      | RGB(1/255): R={dr:+.2f} G={dg:+.2f} B={db:+.2f}",
        "",
        "[DECOMPOSIÇÃO A→B vs A→C]",
        f"  Lost (A→B)        : {bb['lost_A_para_B_pct']:5.1f}%  (detalhes de A atenuados em B)",
        f"  Recovered (B→C)   : {bb['recovered_B_para_C_pct']:5.1f}%  (perdidos em B que voltaram em C)",
        f"  Aligned (B∩C)     : {bb['aligned_B_inter_C_pct']:5.1f}%  (mudança de C alinhada com B)",
        f"  Invented (em C)   : {bb['invented_em_C_pct']:5.1f}%  (adição ortogonal/excedente fora de A e B)",
        f"  Shift global      : {bb['shift_global_pct']:5.1f}%  (peso do deslocamento médio de tom/cor)",
        "",
        "[GERAL]",
        f"  PSNR C vs B : {g['psnr_overlay_vs_nvidia_db']:.2f} dB (sem rede A vs B: {g['psnr_original_vs_nvidia_db']:.2f} dB) | ΔE: {g['deltaE_overlay_vs_nvidia']:.2f} | Corr: {g['corr_edicao']:.3f} | Ganho: {g['ganho_edicao']:.3f}x",
        f"  Luz L*      : A={lz['L_original']:.2f} | B={lz['L_nvidia']:.2f} | C={lz['L_overlay']:.2f} | Δ={lz['delta_L_overlay_menos_nvidia']:+.2f}",
        f"  Sombras(<25): A={sb['L_original']:.2f} | B={sb['L_nvidia']:.2f} | C={sb['L_overlay']:.2f} | Δ={sb['delta_L']:+.2f} | p10: B={sb['p10_nvidia']:.2f} C={sb['p10_overlay']:.2f}",
        f"  Meios(25-65): A={md['L_original']:.2f} | B={md['L_nvidia']:.2f} | C={md['L_overlay']:.2f} | Δ={md['delta_L']:+.2f}",
        f"  Claros(>=65): A={rf['L_claros_original']:.2f} | B={rf['L_claros_nvidia']:.2f} | C={rf['L_claros_overlay']:.2f} | Δ={rf['delta_L_claros']:+.2f} | Top3% B={rf['top3_reflexo_nvidia']:.2f} C={rf['top3_reflexo_overlay']:.2f}",
        f"  Croma C*    : A={cr['croma_original']:.2f} | B={cr['croma_nvidia']:.2f} | C={cr['croma_overlay']:.2f} | Δ={cr['delta_croma']:+.2f}",
        f"  Detalhe     : Fino Ov/Nv={dt['razao_fino_ov_nv']:.3f}x (corr {dt['corr_fino']:.3f}) | Def Ov/Nv={dt['razao_definicao_ov_nv']:.3f}x | Bordas={dt['razao_bordas_ov_nv']:.3f}x",
    ]
    return "\n".join(linhas)


def salvar_relatorio_atomico(pasta: str, prefixo: str, metricas: Dict, contexto: str = "") -> Tuple[str, str]:
    """Grava JSON e TXT atomicamente na pasta da ferramenta."""
    os.makedirs(pasta, exist_ok=True)
    payload = {"contexto": contexto, **metricas}
    arq_json = os.path.join(pasta, f"{prefixo}.json")
    arq_txt = os.path.join(pasta, f"{prefixo}.txt")
    tmp_json = arq_json + ".tmp"
    tmp_txt = arq_txt + ".tmp"
    with open(tmp_json, "w", encoding="utf-8") as f:
        json.dump(payload, f, ensure_ascii=False, indent=2)
    with open(tmp_txt, "w", encoding="utf-8") as f:
        f.write(formatar_relatorio_texto(metricas, contexto))
    os.replace(tmp_json, arq_json)
    os.replace(tmp_txt, arq_txt)
    return arq_json, arq_txt
