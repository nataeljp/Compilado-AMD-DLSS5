import argparse
import ctypes
import json
import os
import pathlib
import time
import cv2
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
import numpy as np
import torch
import torch.nn.functional as F
import torchvision.models as models
from PIL import Image
from skimage.color import deltaE_ciede2000, rgb2lab

ROOT = pathlib.Path(r'D:\AI_Claude\DLSS5-Overlay')
DLL_PATH = ROOT / 'bin' / 'runtime' / 'hip_int4' / 'hip_int4_net.dll'
HSACO_PATH = ROOT / 'bin' / 'runtime' / 'hip_int4' / 'ops_int4_gfx12.hsaco'
ASSETS_DIR = ROOT / 'bin' / 'runtime' / 'native-game-tiled-assets'
OUT_DIR = ROOT / 'bin' / 'runtime' / 'hip_int4'

# Load hip_int4_net.dll
os.environ['INT4_NO_AUTOCALIB'] = '1'
os.add_dll_directory(r'C:\Program Files\AMD\ROCm\7.1\bin')
lib = ctypes.CDLL(str(DLL_PATH))
lib.Int4Net_Create.argtypes = [ctypes.c_wchar_p, ctypes.c_char_p]
lib.Int4Net_Create.restype = ctypes.c_void_p
lib.Int4Net_Destroy.argtypes = [ctypes.c_void_p]
lib.Int4Net_GetParamCount.argtypes = [ctypes.c_void_p]
lib.Int4Net_GetParamCount.restype = ctypes.c_int
lib.Int4Net_GetParamName.argtypes = [ctypes.c_void_p, ctypes.c_int]
lib.Int4Net_GetParamName.restype = ctypes.c_char_p
lib.Int4Net_GetLayerDims.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_uint32), ctypes.POINTER(ctypes.c_int)]
lib.Int4Net_SetParamMult.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_float]
lib.Int4Net_GetParamMult.argtypes = [ctypes.c_void_p, ctypes.c_int]
lib.Int4Net_GetParamMult.restype = ctypes.c_float
lib.Int4Net_SetControls.argtypes = [ctypes.c_void_p, ctypes.c_float, ctypes.c_float, ctypes.c_float, ctypes.c_float, ctypes.c_float]
lib.Int4Net_GetControls.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_float)]
lib.Int4Net_Resize.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32]
lib.Int4Net_Resize.restype = ctypes.c_int
lib.Int4Net_Run.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_void_p]
lib.Int4Net_Run.restype = ctypes.c_int
lib.Int4Net_CalibrateAllGPU.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
lib.Int4Net_CalibrateAllGPU.restype = ctypes.c_int
lib.Int4Net_SaveCalib.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
lib.Int4Net_SaveCalib.restype = ctypes.c_int


class PerceptualVGG:
    """Extrator VGG16 para LPIPS e DISTS (global e por ROI)."""
    def __init__(self):
        vgg = models.vgg16(weights=models.VGG16_Weights.DEFAULT).features[:23].eval()
        for p in vgg.parameters():
            p.requires_grad_(False)
        self.slices = torch.nn.ModuleList([
            vgg[:4],   # relu1_2
            vgg[4:9],  # relu2_2
            vgg[9:16], # relu3_3
            vgg[16:23] # relu4_3
        ])
        self.mean = torch.tensor([0.485, 0.456, 0.406]).view(1, 3, 1, 1)
        self.std = torch.tensor([0.229, 0.224, 0.225]).view(1, 3, 1, 1)

    @torch.no_grad()
    def extract_batch(self, imgs_list):
        ts = [torch.from_numpy(im.transpose(2, 0, 1)).float() for im in imgs_list]
        t = torch.stack(ts, dim=0)
        x = (t - self.mean) / self.std
        feats = [t]
        h = x
        for s in self.slices:
            h = s(h)
            feats.append(h)
        return feats

    @torch.no_grad()
    def lpips_dists_batch(self, pred_imgs_list, ref_feats_batch):
        p_feats = self.extract_batch(pred_imgs_list)
        B = len(pred_imgs_list)
        lpips_vals = np.zeros(B, dtype=np.float64)
        dists_vals = np.zeros(B, dtype=np.float64)
        for pf, rf in zip(p_feats[1:], ref_feats_batch[1:]):
            pn = pf / (torch.sqrt(torch.sum(pf * pf, dim=1, keepdim=True)) + 1e-8)
            rn = rf / (torch.sqrt(torch.sum(rf * rf, dim=1, keepdim=True)) + 1e-8)
            lpips_vals += torch.mean((pn - rn) ** 2, dim=(1, 2, 3)).numpy()

            mu_p = pf.mean(dim=(2, 3))
            mu_r = rf.mean(dim=(2, 3))
            var_p = ((pf - mu_p.unsqueeze(-1).unsqueeze(-1)) ** 2).mean(dim=(2, 3))
            var_r = ((rf - mu_r.unsqueeze(-1).unsqueeze(-1)) ** 2).mean(dim=(2, 3))
            cov = ((pf - mu_p.unsqueeze(-1).unsqueeze(-1)) * (rf - mu_r.unsqueeze(-1).unsqueeze(-1))).mean(dim=(2, 3))
            c1, c2 = 1e-6, 1e-6
            l_sim = (2.0 * mu_p * mu_r + c1) / (mu_p ** 2 + mu_r ** 2 + c1)
            s_sim = (2.0 * cov + c2) / (var_p + var_r + c2)
            dists_vals += (1.0 - 0.5 * (l_sim.mean(dim=1) + s_sim.mean(dim=1))).numpy()
        return lpips_vals / 4.0, dists_vals / 4.0


def ms_ssim_5scales(pred, ref):
    weights = [0.0448, 0.2856, 0.3001, 0.2363, 0.1333]
    p = cv2.resize(cv2.cvtColor((np.clip(pred, 0, 1) * 255).astype(np.float32), cv2.COLOR_RGB2GRAY) / 255.0, (960, 540), interpolation=cv2.INTER_AREA)
    r = cv2.resize(cv2.cvtColor((np.clip(ref, 0, 1) * 255).astype(np.float32), cv2.COLOR_RGB2GRAY) / 255.0, (960, 540), interpolation=cv2.INTER_AREA)
    C1, C2 = 0.01 ** 2, 0.03 ** 2
    vals = []
    mcs = []
    for i in range(5):
        mu1 = cv2.GaussianBlur(p, (7, 7), 1.5)
        mu2 = cv2.GaussianBlur(r, (7, 7), 1.5)
        s1 = np.maximum(0.0, cv2.GaussianBlur(p * p, (7, 7), 1.5) - mu1 * mu1)
        s2 = np.maximum(0.0, cv2.GaussianBlur(r * r, (7, 7), 1.5) - mu2 * mu2)
        s12 = cv2.GaussianBlur(p * r, (7, 7), 1.5) - mu1 * mu2
        cs = (2 * s12 + C2) / (s1 + s2 + C2)
        ssim_map = ((2 * mu1 * mu2 + C1) * (2 * s12 + C2)) / ((mu1 * mu1 + mu2 * mu2 + C1) * (s1 + s2 + C2))
        mcs.append(float(np.clip(cs.mean(), 0.0, 1.0)))
        vals.append(float(np.clip(ssim_map.mean(), 0.0, 1.0)))
        if i < 4:
            p = cv2.resize(p, (max(16, p.shape[1] // 2), max(16, p.shape[0] // 2)), interpolation=cv2.INTER_AREA)
            r = cv2.resize(r, (max(16, r.shape[1] // 2), max(16, r.shape[0] // 2)), interpolation=cv2.INTER_AREA)
    score = (vals[-1] ** weights[-1])
    for i in range(4):
        score *= (mcs[i] ** weights[i])
    return float(score)


def fft_high_energy(gray):
    f = np.fft.fftshift(np.fft.fft2(gray))
    mag = np.abs(f)
    h, w = gray.shape
    cy, cx = h // 2, w // 2
    Y, X = np.ogrid[:h, :w]
    mask = ((Y - cy) ** 2 + (X - cx) ** 2) > (min(h, w) * 0.25) ** 2
    return float(np.mean(mag[mask] ** 2) / (np.mean(mag ** 2) + 1e-8))


def extract_rois(ref_rgb):
    """Detecta rosto, olhos reais, testa/pele e fios de cabelo reais usando Haar Cascade + fallback anatomico."""
    H, W, _ = ref_rgb.shape
    u8 = (np.clip(ref_rgb, 0, 1) * 255).astype(np.uint8)
    gray_u8 = cv2.cvtColor(u8, cv2.COLOR_RGB2GRAY)

    fc = cv2.CascadeClassifier(cv2.data.haarcascades + 'haarcascade_frontalface_default.xml')
    ec = cv2.CascadeClassifier(cv2.data.haarcascades + 'haarcascade_eye.xml')
    faces = fc.detectMultiScale(gray_u8, 1.1, 4, minSize=(max(80, W // 12), max(80, H // 12)))

    def clamp_box(y0, y1, x0, x1):
        y0 = max(0, min(H - 64, int(y0))); y1 = max(y0 + 64, min(H, int(y1)))
        x0 = max(0, min(W - 64, int(x0))); x1 = max(x0 + 64, min(W, int(x1)))
        return (y0, y1, x0, x1)

    if len(faces):
        # Maior rosto detectado
        fx, fy, fw, fh = sorted(faces, key=lambda r: r[2] * r[3], reverse=True)[0]
        eyes = ec.detectMultiScale(gray_u8[fy:fy + fh // 2, fx:fx + fw], 1.1, 4, minSize=(24, 24))
        if len(eyes):
            ex, ey, ew, eh = sorted(eyes, key=lambda r: r[2] * r[3], reverse=True)[0]
            cx, cy = fx + ex + ew // 2, fy + ey + eh // 2
            r = max(64, max(ew, eh) // 2 + 16)
            eye_box = clamp_box(cy - r, cy + r, cx - r, cx + r)
        else:
            eye_box = clamp_box(fy + fh * 0.25, fy + fh * 0.45, fx + fw * 0.20, fx + fw * 0.48)
        # Testa / pele (acima dos olhos e abaixo da raiz do cabelo)
        skin_box = clamp_box(fy + fh * 0.14, fy + fh * 0.32, fx + fw * 0.28, fx + fw * 0.72)
        # Cabelo (borda superior/lateral da cabeca com alta frequencia)
        hair_box = clamp_box(max(0, fy - fh * 0.18), fy + fh * 0.25, fx + fw * 0.12, fx + fw * 0.88)
    else:
        # Fallback central para close-up frontal escuro (ex: 2xb)
        eye_box = clamp_box(H * 0.24, H * 0.36, W * 0.28, W * 0.56)
        skin_box = clamp_box(H * 0.08, H * 0.24, W * 0.26, W * 0.56)
        hair_box = clamp_box(H * 0.05, H * 0.28, W * 0.76, W * 0.96)

    bg_box = clamp_box(0, min(H, 192), 0, min(W, 192))
    ycrcb = cv2.cvtColor(u8, cv2.COLOR_RGB2YCrCb)
    skin_mask = (ycrcb[:, :, 1] >= 133) & (ycrcb[:, :, 1] <= 173) & (ycrcb[:, :, 2] >= 77) & (ycrcb[:, :, 2] <= 127)
    return {'hair': hair_box, 'eye': eye_box, 'skin': skin_box, 'bg': bg_box, 'skin_mask': skin_mask}


def eye_metrics(pred_crop, ref_crop):
    gp = cv2.cvtColor((np.clip(pred_crop, 0, 1) * 255).astype(np.uint8), cv2.COLOR_RGB2GRAY).astype(np.float32) / 255.0
    gr = cv2.cvtColor((np.clip(ref_crop, 0, 1) * 255).astype(np.uint8), cv2.COLOR_RGB2GRAY).astype(np.float32) / 255.0

    # Brilho (P99 & max)
    p99_err = abs(float(np.percentile(gp, 99) - np.percentile(gr, 99)))
    max_err = abs(float(gp.max() - gr.max()))

    # Contraste (Michelson + RMS)
    mich_p = (gp.max() - gp.min()) / (gp.max() + gp.min() + 1e-6)
    mich_r = (gr.max() - gr.min()) / (gr.max() + gr.min() + 1e-6)
    rms_p, rms_r = float(gp.std()), float(gr.std())
    contrast_err = abs(mich_p - mich_r) + abs(rms_p - rms_r)

    # Nitidez (Laplaciano)
    lap_p = float(np.var(cv2.Laplacian(gp, cv2.CV_32F)))
    lap_r = float(np.var(cv2.Laplacian(gr, cv2.CV_32F)))
    lap_err = abs(lap_p - lap_r) / (lap_r + 1e-6)

    # Reflexos (1..3 highlights)
    thr = max(0.75, float(np.percentile(gr, 96)))
    _, _, stats_r, _ = cv2.connectedComponentsWithStats((gr >= thr).astype(np.uint8))
    _, _, stats_p, _ = cv2.connectedComponentsWithStats((gp >= thr).astype(np.uint8))
    cnt_r = max(0, len(stats_r) - 1)
    cnt_p = max(0, len(stats_p) - 1)
    area_r = float(np.sum(gr >= thr))
    area_p = float(np.sum(gp >= thr))
    hl_err = abs(cnt_p - cnt_r) * 0.1 + abs(area_p - area_r) / (area_r + 10.0) + p99_err + max_err
    return contrast_err, hl_err, lap_err


def hair_metrics(pred_crop, ref_crop):
    gp = cv2.cvtColor((np.clip(pred_crop, 0, 1) * 255).astype(np.uint8), cv2.COLOR_RGB2GRAY).astype(np.float32) / 255.0
    gr = cv2.cvtColor((np.clip(ref_crop, 0, 1) * 255).astype(np.uint8), cv2.COLOR_RGB2GRAY).astype(np.float32) / 255.0

    lap_p = float(np.var(cv2.Laplacian(gp, cv2.CV_32F)))
    lap_r = float(np.var(cv2.Laplacian(gr, cv2.CV_32F)))

    fft_p = fft_high_energy(gp)
    fft_r = fft_high_energy(gr)

    sx_p = cv2.Scharr(gp, cv2.CV_32F, 1, 0); sy_p = cv2.Scharr(gp, cv2.CV_32F, 0, 1)
    sx_r = cv2.Scharr(gr, cv2.CV_32F, 1, 0); sy_r = cv2.Scharr(gr, cv2.CV_32F, 0, 1)
    mag_p = np.sqrt(sx_p * sx_p + sy_p * sy_p)
    mag_r = np.sqrt(sx_r * sx_r + sy_r * sy_r)
    grad_sim = float(np.sum(mag_p * mag_r) / (np.sqrt(np.sum(mag_p * mag_p) * np.sum(mag_r * mag_r)) + 1e-8))
    return lap_p, lap_r, fft_p, fft_r, grad_sim


class Evaluator:
    def __init__(self, ref_rgb, rois):
        self.ref = ref_rgb
        self.rois = rois
        self.vgg = PerceptualVGG()
        self.ref_small = cv2.resize(ref_rgb, (256, 144), interpolation=cv2.INTER_AREA)
        self.ref_mid = cv2.resize(ref_rgb, (960, 540), interpolation=cv2.INTER_AREA)
        self.ref_feats_global = self.vgg.extract_batch([self.ref_small])
        self.ref_lab_small = rgb2lab(self.ref_small)

        def crop(box):
            y0, y1, x0, x1 = box
            return cv2.resize(ref_rgb[y0:y1, x0:x1], (128, 128), interpolation=cv2.INTER_AREA)

        self.ref_hair = crop(rois['hair'])
        self.ref_eye = crop(rois['eye'])
        self.ref_skin = crop(rois['skin'])
        self.ref_bg = crop(rois['bg'])
        self.f_rois = self.vgg.extract_batch([self.ref_hair, self.ref_eye, self.ref_skin, self.ref_bg])
        self.lab_skin = rgb2lab(self.ref_skin)

    def score_fast(self, pred_mid, p_hair, p_eye, p_skin, p_bg):
        pred_small = cv2.resize(pred_mid, (256, 144), interpolation=cv2.INTER_AREA)

        # 1. LPIPS & 2. DISTS global
        lg, dg = self.vgg.lpips_dists_batch([pred_small], self.ref_feats_global)
        lpips_g, dists_g = float(lg[0]), float(dg[0])

        # 3. MS-SSIM (em 960x540)
        msssim = ms_ssim_5scales(pred_mid, self.ref_mid)

        # 4. dLuminancia (RMSE(L)) & 5. dE2000 (Lab)
        pred_lab = rgb2lab(pred_small)
        dluma = float(np.sqrt(np.mean((pred_lab[:, :, 0] - self.ref_lab_small[:, :, 0]) ** 2))) / 100.0
        de2000 = float(np.mean(deltaE_ciede2000(self.ref_lab_small, pred_lab)))

        # ROIs batch
        l_rois, d_rois = self.vgg.lpips_dists_batch([p_hair, p_eye, p_skin, p_bg], self.f_rois)
        hair_lpips, eye_lpips, skin_lpips, bg_lpips = [float(x) for x in l_rois]
        hair_dists = float(d_rois[0])

        lap_p, lap_r, fft_p, fft_r, hair_gsim = hair_metrics(p_hair, self.ref_hair)
        hair_score = hair_dists * 0.4 + hair_lpips * 0.2 + (1.0 - hair_gsim) * 0.2 + abs(lap_p - lap_r) / (lap_r + 1e-6) * 0.1 + abs(fft_p - fft_r) / (fft_r + 1e-6) * 0.1

        eye_contrast_err, eye_hl_err, eye_lap_err = eye_metrics(p_eye, self.ref_eye)
        eye_score = eye_lpips * 0.3 + eye_contrast_err * 0.3 + eye_hl_err * 0.25 + eye_lap_err * 0.15

        skin_de = float(np.mean(deltaE_ciede2000(self.lab_skin, rgb2lab(p_skin))))
        # Brilho especular e textura da pele (testa/rosto: P95 de luminancia e variancia Laplaciana)
        gp_sk = cv2.cvtColor((np.clip(p_skin, 0, 1) * 255).astype(np.uint8), cv2.COLOR_RGB2GRAY).astype(np.float32) / 255.0
        gr_sk = cv2.cvtColor((np.clip(self.ref_skin, 0, 1) * 255).astype(np.uint8), cv2.COLOR_RGB2GRAY).astype(np.float32) / 255.0
        skin_p95_err = abs(float(np.percentile(gp_sk, 95) - np.percentile(gr_sk, 95)))
        skin_lap_r = float(np.var(cv2.Laplacian(gr_sk, cv2.CV_32F)))
        skin_lap_p = float(np.var(cv2.Laplacian(gp_sk, cv2.CV_32F)))
        skin_tex_err = abs(skin_lap_p - skin_lap_r) / (skin_lap_r + 1e-6)

        total = (
            0.25 * lpips_g
            + 0.15 * dists_g
            + 0.10 * (1.0 - msssim)
            + 0.08 * dluma
            + 0.10 * (de2000 / 10.0)
            + 0.12 * hair_score
            + 0.10 * eye_score
            + 0.10 * (skin_p95_err * 3.0 + skin_tex_err * 0.5 + skin_de / 20.0)
        )
        mse = float(np.mean((pred_mid - self.ref_mid) ** 2))
        psnr = 10.0 * np.log10(1.0 / max(mse, 1e-12))

        return {
            'score': float(total),
            'psnr': float(psnr),
            'lpips': lpips_g,
            'dists': dists_g,
            'ms_ssim': float(msssim),
            'dluma': float(dluma * 100.0),
            'de2000': de2000,
            'hair_score': float(hair_score),
            'eye_score': float(eye_score),
            'vec': {
                'Hair_LPIPS': float(hair_lpips),
                'Hair_DISTS': float(hair_dists),
                'Hair_Laplacian': float(lap_p),
                'Hair_FFT_Energy': float(fft_p),
                'Eye_LPIPS': float(eye_lpips),
                'Eye_Contrast_Err': float(eye_contrast_err),
                'Eye_Highlight_Err': float(eye_hl_err),
                'Skin_dE2000': float(skin_de),
                'Skin_LPIPS': float(skin_lpips),
                'Background_LPIPS': float(bg_lpips),
            }
        }

    def score(self, pred_rgb):
        pred = np.clip(pred_rgb, 0.0, 1.0)
        pred_mid = cv2.resize(pred, (960, 540), interpolation=cv2.INTER_AREA)
        def cr(box):
            y0, y1, x0, x1 = box
            return cv2.resize(pred[y0:y1, x0:x1], (128, 128), interpolation=cv2.INTER_AREA)
        return self.score_fast(pred_mid, cr(self.rois['hair']), cr(self.rois['eye']), cr(self.rois['skin']), cr(self.rois['bg']))


def save_comparison(inp, base_pred, final_pred, ref, rois, out_path):
    H, W, _ = ref.shape
    hy0, hy1, hx0, hx1 = rois['hair']
    ey0, ey1, ex0, ex1 = rois['eye']

    def to_u8(x):
        return (np.clip(x, 0, 1) * 255 + 0.5).astype(np.uint8)

    # 4 paineis principais + 2 zooms por coluna (Olho + Cabelo)
    fig, axes = plt.subplots(3, 4, figsize=(20, 12))
    titles = ['Entrada Original', 'Baseline INT4 (Antes)', 'Calibrado INT4 (5 Rodadas)', 'Referencia NVIDIA 2x']
    imgs = [inp, base_pred, final_pred, ref]
    for col, (t, im) in enumerate(zip(titles, imgs)):
        axes[0, col].imshow(to_u8(im))
        axes[0, col].set_title(t, fontsize=12, fontweight='bold')
        axes[0, col].axis('off')
        axes[1, col].imshow(to_u8(im[ey0:ey1, ex0:ex1]))
        axes[1, col].set_title('Zoom Olho / Brilho', fontsize=10)
        axes[1, col].axis('off')
        axes[2, col].imshow(to_u8(im[hy0:hy1, hx0:hx1]))
        axes[2, col].set_title('Zoom Cabelo / Fios', fontsize=10)
        axes[2, col].axis('off')
    plt.tight_layout()
    plt.savefig(out_path, dpi=130)
    plt.close(fig)


def save_evolution_chart(history, out_path):
    rnds = [h['round'] for h in history]
    fig, axes = plt.subplots(2, 3, figsize=(16, 9))
    axes[0, 0].plot(rnds, [h['score'] for h in history], 'o-r', lw=2)
    axes[0, 0].set_title('Score Composto (menor = melhor)')
    axes[0, 1].plot(rnds, [h['lpips'] for h in history], 'o-b', label='Global LPIPS')
    axes[0, 1].plot(rnds, [h['dists'] for h in history], 's-g', label='Global DISTS')
    axes[0, 1].legend(); axes[0, 1].set_title('LPIPS & DISTS (menor = melhor)')
    axes[0, 2].plot(rnds, [h['ms_ssim'] for h in history], 'o-m', label='MS-SSIM')
    axes[0, 2].set_title('MS-SSIM (maior = melhor)')
    axes[1, 0].plot(rnds, [h['vec']['Hair_LPIPS'] for h in history], 'o-', label='Hair LPIPS')
    axes[1, 0].plot(rnds, [h['vec']['Hair_DISTS'] for h in history], 's-', label='Hair DISTS')
    axes[1, 0].legend(); axes[1, 0].set_title('Cabelo: LPIPS & DISTS')
    axes[1, 1].plot(rnds, [h['vec']['Eye_LPIPS'] for h in history], 'o-', label='Eye LPIPS')
    axes[1, 1].plot(rnds, [h['vec']['Eye_Contrast_Err'] for h in history], 's-', label='Eye Contrast Err')
    axes[1, 1].plot(rnds, [h['vec']['Eye_Highlight_Err'] for h in history], '^-', label='Eye Highlight Err')
    axes[1, 1].legend(); axes[1, 1].set_title('Olhos: LPIPS, Contraste, Reflexos')
    axes[1, 2].plot(rnds, [h['vec']['Skin_dE2000'] for h in history], 'o-', label='Skin dE2000')
    axes[1, 2].plot(rnds, [h['vec']['Skin_LPIPS'] for h in history], 's-', label='Skin LPIPS')
    axes[1, 2].plot(rnds, [h['vec']['Background_LPIPS'] for h in history], '^-', label='BG LPIPS')
    axes[1, 2].legend(); axes[1, 2].set_title('Pele & Fundo')
    for ax in axes.ravel():
        ax.grid(True, alpha=0.3)
        ax.set_xlabel('Rodada')
    plt.tight_layout()
    plt.savefig(out_path, dpi=130)
    plt.close(fig)


class GuidedUpscaler:
    """UpscaleGuiado (Joint Bilateral do Shaders.h): transfere a edicao (net_out - net_in)
    para a resolucao nativa guiada pela imagem original nitida, sem borrar cabelo/olhos."""
    def __init__(self, orig_rgb, proxy_rgb):
        H, W, _ = orig_rgb.shape
        nh, nw, _ = proxy_rgb.shape
        self.H, self.W, self.nh, self.nw = H, W, nh, nw
        self.mode = 'same' if (nw == W and nh == H) else ('up' if (nw < W or nh < H) else 'down')
        if self.mode != 'up':
            return

        y = (np.arange(H, dtype=np.float32) + 0.5) * (nh / H) - 0.5
        x = (np.arange(W, dtype=np.float32) + 0.5) * (nw / W) - 0.5
        y0 = np.floor(y).astype(np.int32)
        x0 = np.floor(x).astype(np.int32)
        fy = (y - y0)[:, None]
        fx = (x - x0)[None, :]

        y0c = np.clip(y0, 0, nh - 1); y1c = np.clip(y0 + 1, 0, nh - 1)
        x0c = np.clip(x0, 0, nw - 1); x1c = np.clip(x0 + 1, 0, nw - 1)

        self.maps = []
        weights = []
        for dy, yy, wy in ((0, y0c, 1.0 - fy), (1, y1c, fy)):
            for dx, xx, wx in ((0, x0c, 1.0 - fx), (1, x1c, fx)):
                gq = proxy_rgb[yy[:, None], xx[None, :]]
                diff = orig_rgb - gq
                d2 = np.sum(diff * diff, axis=2)
                w = (wy * wx) * np.exp(-d2 * 48.0).astype(np.float32)
                mx = np.broadcast_to(xx[None, :].astype(np.float32), (H, W)).copy()
                my = np.broadcast_to(yy[:, None].astype(np.float32), (H, W)).copy()
                self.maps.append((mx, my))
                weights.append(w)

        wsum = weights[0] + weights[1] + weights[2] + weights[3]
        safe = wsum > 1e-4
        self.weights = [np.where(safe, w / np.maximum(wsum, 1e-6), 0.25)[..., None] for w in weights]
        self.out_buf = np.empty_like(orig_rgb)

    def apply_fast(self, orig_rgb, net_in_rgb, net_out_rgb, orig_mid, rois):
        if self.mode == 'same':
            full = np.clip(net_out_rgb[:self.H, :self.W, :], 0.0, 1.0)
            mid = cv2.resize(full, (960, 540), interpolation=cv2.INTER_AREA)
            def cr(box):
                y0, y1, x0, x1 = box
                return cv2.resize(full[y0:y1, x0:x1], (128, 128), interpolation=cv2.INTER_AREA)
            return mid, cr(rois['hair']), cr(rois['eye']), cr(rois['skin']), cr(rois['bg'])
        delta = net_out_rgb - net_in_rgb
        if self.mode == 'down':
            delta_mid = cv2.resize(delta, (960, 540), interpolation=cv2.INTER_AREA)
            mid = np.clip(orig_mid + delta_mid, 0.0, 1.0)
        else:
            delta_mid = cv2.resize(delta, (960, 540), interpolation=cv2.INTER_LINEAR)
            mid = np.clip(orig_mid + delta_mid, 0.0, 1.0)

        def crop_guided(box):
            y0, y1, x0, x1 = box
            if self.mode != 'up':
                delta_res = cv2.resize(delta, (self.W, self.H), interpolation=cv2.INTER_AREA if self.mode == 'down' else cv2.INTER_NEAREST)
                return np.clip(orig_rgb[y0:y1, x0:x1] + delta_res[y0:y1, x0:x1], 0.0, 1.0)
            acc = orig_rgb[y0:y1, x0:x1].copy()
            for (mx, my), w in zip(self.maps, self.weights):
                dq = cv2.remap(delta, mx[y0:y1, x0:x1], my[y0:y1, x0:x1], cv2.INTER_NEAREST)
                acc += dq * w[y0:y1, x0:x1]
            return cv2.resize(np.clip(acc, 0.0, 1.0), (128, 128), interpolation=cv2.INTER_AREA)

        return mid, crop_guided(rois['hair']), crop_guided(rois['eye']), crop_guided(rois['skin']), crop_guided(rois['bg'])

    def apply(self, orig_rgb, net_in_rgb, net_out_rgb):
        if self.mode == 'same':
            return np.clip(net_out_rgb[:self.H, :self.W, :], 0.0, 1.0)
        delta = net_out_rgb - net_in_rgb
        if self.mode == 'down':
            delta_res = cv2.resize(delta, (self.W, self.H), interpolation=cv2.INTER_AREA)
            return np.clip(orig_rgb + delta_res, 0.0, 1.0)
        np.copyto(self.out_buf, orig_rgb)
        for (mx, my), w in zip(self.maps, self.weights):
            d_q = cv2.remap(delta, mx, my, cv2.INTER_NEAREST)
            self.out_buf += d_q * w
        np.clip(self.out_buf, 0.0, 1.0, out=self.out_buf)
        return self.out_buf


def load_sbs_pair(path):
    arr = np.asarray(Image.open(path).convert('RGB'), dtype=np.float32) / 255.0
    H, W, _ = arr.shape
    mid = W // 2
    inp = arr[:, :mid - 2, :]
    ref = arr[:, mid + 2:, :]
    w = min(inp.shape[1], ref.shape[1])
    return inp[:, :w, :], ref[:, :w, :]


def load_aligned_pairs(sep_dir):
    sep = pathlib.Path(sep_dir)
    out = []
    for n in ('2x', '2xb'):
        inp = np.asarray(Image.open(sep / f'{n}_off_aligned.png').convert('RGB'), dtype=np.float32) / 255.0
        ref = np.asarray(Image.open(sep / f'{n}_on_aligned.png').convert('RGB'), dtype=np.float32) / 255.0
        out.append((n, inp, ref))
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--aligned_dir', default=str(ROOT / 'referencia_nvidia' / 'separadas'))
    ap.add_argument('--in_png', default='')
    ap.add_argument('--ref_png', default='')
    ap.add_argument('--net_w', type=int, default=0)
    ap.add_argument('--net_h', type=int, default=0)
    ap.add_argument('--rounds', type=int, default=2)
    ap.add_argument('--passes', type=int, default=1)
    args = ap.parse_args()

    if args.in_png and args.ref_png:
        inp = np.asarray(Image.open(args.in_png).convert('RGB'), dtype=np.float32) / 255.0
        ref = np.asarray(Image.open(args.ref_png).convert('RGB'), dtype=np.float32) / 255.0
        pairs = [(pathlib.Path(args.in_png).stem, inp, ref)]
    else:
        pairs = load_aligned_pairs(args.aligned_dir)

    H, W, _ = pairs[0][1].shape
    # Otimizacao em resolucao rapida segura (960x1024 por padrao) ou nativa se --net_w/--net_h for passado
    req_w = args.net_w if args.net_w > 0 else 960
    req_h = args.net_h if args.net_h > 0 else 1024
    nw = (req_w + 63) & ~63
    nh = (req_h + 63) & ~63
    Wp, Hp = (W + 63) & ~63, (H + 63) & ~63

    prep = []
    for name_p, inp, ref in pairs:
        if nw == Wp and nh == Hp:
            inp_net = cv2.copyMakeBorder(inp, 0, nh - H, 0, nw - W, cv2.BORDER_REFLECT_101)
            upscaler = GuidedUpscaler(inp, inp)
        elif nw < W or nh < H:
            inp_net = cv2.resize(inp, (nw, nh), interpolation=cv2.INTER_AREA)
            upscaler = GuidedUpscaler(inp, inp_net)
        else:
            inp_net = cv2.resize(inp, (nw, nh), interpolation=cv2.INTER_CUBIC)
            upscaler = GuidedUpscaler(inp, inp_net)
        rgba_net = np.zeros((nh, nw, 4), dtype=np.float32)
        rgba_net[:, :, :3] = inp_net
        rgba_net[:, :, 3] = 1.0
        rois = extract_rois(ref)
        ev = Evaluator(ref, rois)
        orig_mid = cv2.resize(inp, (960, 540), interpolation=cv2.INTER_AREA)
        prep.append({'name': name_p, 'inp': inp, 'ref': ref, 'inp_net': inp_net, 'rgba': rgba_net,
                     'upscaler': upscaler, 'rois': rois, 'ev': ev, 'orig_mid': orig_mid})

    print(f'Pares ({len(prep)}): {[p["name"] for p in prep]} | {W}x{H} -> Rede INT4 (71 blocos): {nw}x{nh}')
    ctx = lib.Int4Net_Create(str(ASSETS_DIR), str(HSACO_PATH).encode())
    assert ctx and lib.Int4Net_Resize(ctx, nw, nh) == 1

    n_params = lib.Int4Net_GetParamCount(ctx)
    names = [lib.Int4Net_GetParamName(ctx, i).decode() for i in range(n_params)]
    print(f'Parametros nos 71 blocos: {n_params}')

    out_net = np.empty((nh, nw, 3), dtype=np.float32)
    stage_ms = (ctypes.c_double * 7)()

    def run_all_full(with_stages=False):
        preds = []
        tot_net = 0.0
        for item in prep:
            t0 = time.perf_counter()
            sptr = ctypes.cast(stage_ms, ctypes.c_void_p) if with_stages else None
            assert lib.Int4Net_Run(ctx, item['rgba'].ctypes.data_as(ctypes.c_void_p), out_net.ctypes.data_as(ctypes.c_void_p), args.passes, sptr) == 1
            tot_net += (time.perf_counter() - t0) * 1000.0
            preds.append(item['upscaler'].apply(item['inp'], item['inp_net'], out_net).copy())
        return preds, tot_net / len(prep)

    def eval_all(with_full=False):
        ms = []
        preds = []
        for item in prep:
            assert lib.Int4Net_Run(ctx, item['rgba'].ctypes.data_as(ctypes.c_void_p), out_net.ctypes.data_as(ctypes.c_void_p), args.passes, None) == 1
            if with_full:
                pr = item['upscaler'].apply(item['inp'], item['inp_net'], out_net).copy()
                preds.append(pr)
                ms.append(item['ev'].score(pr))
            else:
                mid, ph, pe, ps, pb = item['upscaler'].apply_fast(item['inp'], item['inp_net'], out_net, item['orig_mid'], item['rois'])
                ms.append(item['ev'].score_fast(mid, ph, pe, ps, pb))
        avg = {
            'score': float(np.mean([m['score'] for m in ms])),
            'psnr': float(np.mean([m['psnr'] for m in ms])),
            'lpips': float(np.mean([m['lpips'] for m in ms])),
            'dists': float(np.mean([m['dists'] for m in ms])),
            'ms_ssim': float(np.mean([m['ms_ssim'] for m in ms])),
            'dluma': float(np.mean([m['dluma'] for m in ms])),
            'de2000': float(np.mean([m['de2000'] for m in ms])),
            'hair_score': float(np.mean([m['hair_score'] for m in ms])),
            'eye_score': float(np.mean([m['eye_score'] for m in ms])),
            'vec': {k: float(np.mean([m['vec'][k] for m in ms])) for k in ms[0]['vec']},
        }
        return (avg, preds) if with_full else avg

    # Baseline antes
    preds0, dt_net0 = run_all_full(False)
    preds0, dt_net0 = run_all_full(True)
    m0, _ = eval_all(True)
    for item, p0 in zip(prep, preds0):
        Image.fromarray((np.clip(p0, 0, 1) * 255 + 0.5).astype(np.uint8)).save(OUT_DIR / f'00_baseline_{item["name"]}.png')

    st_names = ['Pref+B0', 'C32', 'C64-256', 'C512E', 'ViT', 'Dec', 'Post70']
    st_str = ' '.join(f'{n}={stage_ms[i]:.2f}' for i, n in enumerate(st_names))
    print(f'[Baseline INT4 W4A4] Rede={dt_net0:.2f} ms ({st_str}) | Score={m0["score"]:.5f} | PSNR={m0["psnr"]:.2f} dB | LPIPS={m0["lpips"]:.4f} | DISTS={m0["dists"]:.4f} | MS-SSIM={m0["ms_ssim"]:.4f} | dLuma={m0["dluma"]:.2f} | dE2000={m0["de2000"]:.2f}')
    print(f'   Hair={m0["hair_score"]:.4f} Eye={m0["eye_score"]:.4f} | Vec={json.dumps({k: round(v, 4) for k, v in m0["vec"].items()})}')

    best_score = m0['score']
    best_m = m0
    history = [{'round': 0, **m0}]

    # Etapa 1: Otimizar os 5 vetores neurais de entrada (block0.wMat: tom, estrutura, pele, outro, estilo)
    ctl = [1.0, 1.0, 1.0, 1.0, 1.0]
    ctl_names = ['tom', 'estrutura', 'pele', 'outro', 'estilo']
    for sweep in ([0.25, 0.5, 1.0, 2.0, 4.0, 8.0, 16.0], [0.7, 0.85, 1.0, 1.15, 1.35]):
        for k in range(5):
            best_v = ctl[k]
            for mult in sweep:
                cand_v = mult if sweep[0] == 0.25 else best_v * mult
                if cand_v < 0.05 or cand_v > 64.0:
                    continue
                ctl[k] = cand_v
                lib.Int4Net_SetControls(ctx, *ctl)
                m = eval_all(False)
                if m['score'] < best_score - 1e-6:
                    best_score = m['score']
                    best_m = m
                    best_v = cand_v
            ctl[k] = best_v
            lib.Int4Net_SetControls(ctx, *ctl)
    history.append({'round': 0.5, **best_m})
    print(f'[Etapa 1 - Vetores Neurais block0] ctl={dict(zip(ctl_names, [round(x,3) for x in ctl]))} | Score={best_m["score"]:.5f} | PSNR={best_m["psnr"]:.2f} dB | MS-SSIM={best_m["ms_ssim"]:.4f} | dE2000={best_m["de2000"]:.2f}')

    so = ctypes.c_int()
    tune_idx = []
    for i in range(n_params - 1, -1, -1):
        lib.Int4Net_GetLayerDims(ctx, i, None, None, ctypes.byref(so))
        nm = names[i]
        if so.value == 1 or nm.startswith(('post70', 'up', 'head', 'block0.')):
            tune_idx.append(i)
    order = tune_idx
    print(f'Parametros selecionados para ajuste perceptual global: {len(order)}/{n_params}')
    margins = [0.10, 0.04]

    for rnd in range(1, args.rounds + 1):
        margin = margins[min(rnd - 1, len(margins) - 1)]
        t_rnd = time.perf_counter()
        improved = 0
        for step, idx in enumerate(order, 1):
            cur = lib.Int4Net_GetParamMult(ctx, idx)
            best_c = cur
            for sign in (+1.0, -1.0):
                cand = cur * (1.0 + sign * margin)
                lib.Int4Net_SetParamMult(ctx, idx, cand)
                m = eval_all(False)
                if m['score'] < best_score - 1e-6:
                    best_score = m['score']
                    best_m = m
                    best_c = cand
                    improved += 1
            lib.Int4Net_SetParamMult(ctx, idx, best_c)
            if step % 40 == 0 or step == len(order):
                print(f'  [Rodada {rnd}/{args.rounds} | {step}/{len(order)} ({names[idx]})] Score={best_score:.5f} aceitos={improved}')

        preds_r, _ = run_all_full(False)
        for item, pr in zip(prep, preds_r):
            Image.fromarray((np.clip(pr, 0, 1) * 255 + 0.5).astype(np.uint8)).save(OUT_DIR / f'{rnd:02d}_rodada{rnd}_{item["name"]}.png')

        prev_s = history[-1]['score']
        prog_pct = (prev_s - best_m['score']) / max(prev_s, 1e-9) * 100.0
        history.append({'round': rnd, 'improved': improved, **best_m})
        print(f'[Rodada {rnd}/{args.rounds} CONCLUIDA] {time.perf_counter() - t_rnd:.1f}s | Aceitos={improved}/{n_params} | Score={best_m["score"]:.5f} (melhora {prog_pct:+.2f}%) | PSNR={best_m["psnr"]:.2f} dB')
        print(f'   LPIPS={best_m["lpips"]:.4f} DISTS={best_m["dists"]:.4f} MS-SSIM={best_m["ms_ssim"]:.4f} dLuma={best_m["dluma"]:.2f} dE2000={best_m["de2000"]:.2f}')
        print(f'   Vec={json.dumps({k: round(v, 4) for k, v in best_m["vec"].items()})}')

    final_preds, dt_net_final = run_all_full(True)
    st_final = ' '.join(f'{n}={stage_ms[i]:.2f}' for i, n in enumerate(st_names))
    print(f'[FINAL INT4 W4A4] Rede={dt_net_final:.2f} ms ({st_final}) | Score={best_m["score"]:.5f} | PSNR={best_m["psnr"]:.2f} dB')
    for item, p0, pf in zip(prep, preds0, final_preds):
        save_comparison(item['inp'], p0, pf, item['ref'], item['rois'], OUT_DIR / f'comparativo_{item["name"]}_nvidia.png')
    save_evolution_chart(history, OUT_DIR / 'evolucao_calibracao.png')
    calib_bin = OUT_DIR / 'calib_int4.bin'
    assert lib.Int4Net_SaveCalib(ctx, str(calib_bin).encode()) == 1
    assert lib.Int4Net_SaveCalib(ctx, str(ASSETS_DIR / 'calib_int4.bin').encode()) == 1
    scales = {names[i]: float(lib.Int4Net_GetParamMult(ctx, i)) for i in range(n_params)}
    (OUT_DIR / 'calibrated_scales.json').write_text(json.dumps({'history': history, 'scales': scales}, indent=2), encoding='utf-8')
    print('PNGs, calib_int4.bin e grafico salvos em:', OUT_DIR)
    lib.Int4Net_Destroy(ctx)

    # Verifica auto-load de calib_int4.bin via Win32 env
    ctypes.windll.kernel32.SetEnvironmentVariableA(b'INT4_NO_AUTOCALIB', None)
    os.environ.pop('INT4_NO_AUTOCALIB', None)
    ctx_chk = lib.Int4Net_Create(str(ASSETS_DIR), str(HSACO_PATH).encode())
    assert ctx_chk and lib.Int4Net_Resize(ctx_chk, nw, nh) == 1
    out_chk = np.empty((nh, nw, 3), dtype=np.float32)
    assert lib.Int4Net_Run(ctx_chk, prep[0]['rgba'].ctypes.data_as(ctypes.c_void_p), out_chk.ctypes.data_as(ctypes.c_void_p), args.passes, None) == 1
    m_chk = prep[0]['ev'].score(prep[0]['upscaler'].apply(prep[0]['inp'], prep[0]['inp_net'], out_chk))
    print(f'[Verificacao AutoLoad calib_int4.bin ({prep[0]["name"]})] Score={m_chk["score"]:.5f} | PSNR={m_chk["psnr"]:.2f} dB | MS-SSIM={m_chk["ms_ssim"]:.4f}')
    lib.Int4Net_Destroy(ctx_chk)


if __name__ == '__main__':
    main()
