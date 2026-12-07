import argparse
import os
import pathlib
import time
import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F
import torchvision.models as models
from PIL import Image

ROOT = pathlib.Path(r'D:\AI_Claude\DLSS5-Overlay')
ORIG_ASSETS = ROOT / 'bin' / 'runtime' / 'native-game-tiled-assets-orig'
LIVE_ASSETS = ROOT / 'bin' / 'runtime' / 'native-game-tiled-assets'
OUT_ASSETS = ROOT / 'bin' / 'runtime' / 'native-game-tiled-assets-treinado'  # o treino exporta aqui; A/B pelo --runtime
SEP_DIR = ROOT / 'referencia_nvidia' / 'separadas'
OUT_DIR = ROOT / 'bin' / 'runtime' / 'hip_int4'


FQ = True  # simula o FP8 E4M3 do runtime (satura em +-448); gradiente direto (STE)
def fq(x):
    if not FQ:
        return x
    q = torch.clamp(x, -448.0, 448.0).to(torch.float8_e4m3fn).to(x.dtype)
    return x + (q - x).detach()


def lin(x, w):
    return F.linear(fq(x), fq(w))


def read_asset(stem):
    p32 = ORIG_ASSETS / f'{stem}.f32'
    p16 = ORIG_ASSETS / f'{stem}.f16'
    if p32.exists():
        return np.fromfile(p32, dtype=np.float32).copy(), 'f32'
    if p16.exists():
        return np.fromfile(p16, dtype=np.float16).astype(np.float32), 'f16'
    raise FileNotFoundError(stem)


def ffn_act(x):
    gg = torch.clamp(x, -4.0, 4.0)
    q = torch.abs(gg) * (-0.055908203125) + 0.447265625
    poly = gg * q + 0.89453125
    return x * poly


def qkv_rmsnorm(qkv, qScale, C):
    # qkv: [..., 3*C]
    nH = C // 32
    q, k, v = torch.split(qkv, C, dim=-1)
    q = q.view(*q.shape[:-1], nH, 32)
    k = k.view(*k.shape[:-1], nH, 32)
    v = v.view(*v.shape[:-1], nH, 32)
    ss_q = torch.clamp((q * q).sum(dim=-1, keepdim=True), min=6.198883056640625e-5)
    ss_k = torch.clamp((k * k).sum(dim=-1, keepdim=True), min=6.198883056640625e-5)
    q = q * torch.rsqrt(ss_q) * qScale.view(*([1] * (q.ndim - 2)), nH, 1)
    k = k * torch.rsqrt(ss_k)
    return fq(q), fq(k), fq(v)


def spatial_pad_to_win(x, sx, sy):
    # x: [B, H, W, C] -> padded [B, hh, ww, C] -> [B, nH_w, nW_w, 64, C]
    B, H, W, C = x.shape
    ww = (W + sx + 7) & ~7
    hh = (H + sy + 7) & ~7
    pr = ww - (W + sx)
    pb = hh - (H + sy)
    xp = F.pad(x, (0, 0, sx, pr, sy, pb))  # pad W then H
    nHw, nWw = hh // 8, ww // 8
    xw = xp.view(B, nHw, 8, nWw, 8, C).permute(0, 1, 3, 2, 4, 5).reshape(B * nHw * nWw, 64, C)
    return xw, nHw, nWw, hh, ww


def spatial_unpad(xw, B, nHw, nWw, H, W, sx, sy):
    C = xw.shape[-1]
    xp = xw.view(B, nHw, nWw, 8, 8, C).permute(0, 1, 3, 2, 4, 5).reshape(B, nHw * 8, nWw * 8, C)
    return xp[:, sy:sy + H, sx:sx + W, :]


class SwinBlock(nn.Module):
    def __init__(self, stem, C, is_c32=False):
        super().__init__()
        self.C = C
        self.is_c32 = is_c32
        v, _ = read_asset(f'{stem}-ffn')
        if is_c32:
            if stem == 'block0':
                self.wMat = nn.Parameter(torch.from_numpy(v[:512].reshape(32, 16)))
            self.wExp = nn.Parameter(torch.from_numpy(v[512:512 + 4096].reshape(128, 32)))
            self.wCon = nn.Parameter(torch.from_numpy(v[512 + 4096:512 + 8192].reshape(32, 128)))
            self.ffnScale = nn.Parameter(torch.from_numpy(v[512 + 8192:512 + 8224]))
        else:
            CC = C * C
            self.wExp = nn.Parameter(torch.from_numpy(v[:4 * CC].reshape(4 * C, C)))
            self.wCon = nn.Parameter(torch.from_numpy(v[4 * CC:8 * CC].reshape(C, 4 * C)))
            self.wProj = nn.Parameter(torch.from_numpy(v[8 * CC:9 * CC].reshape(C, C)))
            self.ffnScale = nn.Parameter(torch.from_numpy(v[9 * CC:9 * CC + C]))

        va, _ = read_asset(f'{stem}-attention')
        CC = C * C
        nH = C // 32
        self.wQkv = nn.Parameter(torch.from_numpy(va[:3 * CC].reshape(3 * C, C)))
        self.wAttnProj = nn.Parameter(torch.from_numpy(va[3 * CC:4 * CC].reshape(C, C)))
        tail = 4 * CC
        self.register_buffer('relBias', torch.from_numpy(va[tail:tail + nH * 4096].reshape(nH, 64, 64)))
        self.register_buffer('qScale', torch.from_numpy(va[tail + nH * 4096:tail + nH * 4096 + nH]))
        self.attnScale = nn.Parameter(torch.from_numpy(va[tail + nH * 4096 + nH:tail + nH * 4096 + nH + C]))

    def forward(self, x, shift):
        B, H, W, C = x.shape
        sx = 4 if (shift & 1) else 0
        sy = 4 if (shift & 2) else 0
        xw, nHw, nWw, _, _ = spatial_pad_to_win(x, sx, sy)

        y = lin(xw, self.wExp)
        y = ffn_act(y)
        y = lin(y, self.wCon)
        if not self.is_c32:
            y = lin(y, self.wProj)
        feat = y + xw * self.ffnScale

        qkv = lin(feat, self.wQkv)
        q, k, v = qkv_rmsnorm(qkv, self.qScale, C)  # [BW, 64, nH, 32]
        q = q.permute(0, 2, 1, 3)  # [BW, nH, 64, 32]
        k = k.permute(0, 2, 3, 1)  # [BW, nH, 32, 64]
        v = v.permute(0, 2, 1, 3)
        sc = torch.clamp(torch.matmul(q, k) + self.relBias.unsqueeze(0), -6.0, 6.0)
        probs = fq(F.softmax(sc, dim=-1))
        av = torch.matmul(probs, v).permute(0, 2, 1, 3).reshape(xw.shape[0], 64, C)
        out = lin(av, self.wAttnProj) + feat * self.attnScale
        return fq(spatial_unpad(out, B, nHw, nWw, H, W, sx, sy))


class C512Block(nn.Module):
    def __init__(self, stem):
        super().__init__()
        v, _ = read_asset(f'{stem}-ffwd')
        self.wMix = nn.Parameter(torch.from_numpy(v[:262144].reshape(512, 512)))
        # 8 grupos de [256, 64] e [64, 256]
        self.wExpG = nn.Parameter(torch.from_numpy(v[262144:262144 + 8 * 16384].reshape(8, 256, 64)))
        self.wConG = nn.Parameter(torch.from_numpy(v[393216:393216 + 8 * 16384].reshape(8, 64, 256)))

        vp, _ = read_asset(f'{stem}-ffwd-projection')
        self.wProj = nn.Parameter(torch.from_numpy(vp[:262144].reshape(512, 512)))
        self.ffnScale = nn.Parameter(torch.from_numpy(vp[262144:262144 + 512]))

        va, _ = read_asset(f'{stem}-attention')
        CC = 512 * 512
        self.wQkv = nn.Parameter(torch.from_numpy(va[:3 * CC].reshape(1536, 512)))
        self.wAttnProj = nn.Parameter(torch.from_numpy(va[3 * CC:4 * CC].reshape(512, 512)))
        tail = 4 * CC
        self.register_buffer('relBias', torch.from_numpy(va[tail:tail + 16 * 4096].reshape(16, 64, 64)))
        self.register_buffer('qScale', torch.from_numpy(va[tail + 16 * 4096:tail + 16 * 4096 + 16]))
        self.attnScale = nn.Parameter(torch.from_numpy(va[tail + 16 * 4096 + 16:tail + 16 * 4096 + 16 + 512]))

    def forward(self, x, shift):
        B, H, W, C = x.shape
        sx = 4 if (shift & 1) else 0
        sy = 4 if (shift & 2) else 0
        xw, nHw, nWw, _, _ = spatial_pad_to_win(x, sx, sy)  # [BW, 64, 512]
        M = xw.shape[0]

        y = lin(xw, self.wMix).view(M, 64, 8, 64)
        # batched group matmul: [8, M*64, 64] @ [8, 64, 256]
        yg = y.permute(2, 0, 1, 3).reshape(8, M * 64, 64)
        yg = torch.bmm(yg, self.wExpG.transpose(1, 2))
        yg = ffn_act(yg)
        yg = torch.bmm(yg, self.wConG.transpose(1, 2))
        y = yg.view(8, M, 64, 64).permute(1, 2, 0, 3).reshape(M, 64, 512)
        y = lin(y, self.wProj)
        feat = y + xw * self.ffnScale

        qkv = lin(feat, self.wQkv)
        q, k, v = qkv_rmsnorm(qkv, self.qScale, 512)
        q = q.permute(0, 2, 1, 3)
        k = k.permute(0, 2, 3, 1)
        v = v.permute(0, 2, 1, 3)
        sc = torch.clamp(torch.matmul(q, k) + self.relBias.unsqueeze(0), -6.0, 6.0)
        probs = fq(F.softmax(sc, dim=-1))
        av = torch.matmul(probs, v).permute(0, 2, 1, 3).reshape(M, 64, 512)
        out = lin(av, self.wAttnProj) + feat * self.attnScale
        return fq(spatial_unpad(out, B, nHw, nWw, H, W, sx, sy))


class VitBlock(nn.Module):
    def __init__(self, stem):
        super().__init__()
        ve, _ = read_asset(f'{stem}-expand')
        self.wExp = nn.Parameter(torch.from_numpy(ve.reshape(4096, 1024)))
        vc, _ = read_asset(f'{stem}-contract')
        self.wCon = nn.Parameter(torch.from_numpy(vc[:4194304].reshape(1024, 4096)))
        self.ffnScale = nn.Parameter(torch.from_numpy(vc[4194304:4194304 + 1024]))
        vq, _ = read_asset(f'{stem}-qkv')
        self.wQkv = nn.Parameter(torch.from_numpy(vq[:3145728].reshape(3072, 1024)))
        self.register_buffer('qScale', torch.from_numpy(vq[3145728:3145728 + 32]))
        vp, _ = read_asset(f'{stem}-projection')
        self.wAttnProj = nn.Parameter(torch.from_numpy(vp[:1048576].reshape(1024, 1024)))
        self.attnScale = nn.Parameter(torch.from_numpy(vp[1048576:1048576 + 1024]))

    def forward(self, x):
        # x: [B, M, 1024]
        y = lin(x, self.wExp)
        y = ffn_act(y)
        y = lin(y, self.wCon)
        feat = y + x * self.ffnScale

        qkv = lin(feat, self.wQkv)
        q, k, v = qkv_rmsnorm(qkv, self.qScale * 5.65625, 1024)  # ViT: q normalizado x sqrt(32) x escala (native_vit_qkv_reference)  # [B, M, 32, 32]
        q = q.permute(0, 2, 1, 3)  # [B, 32, M, 32]
        k = k.permute(0, 2, 3, 1)  # [B, 32, 32, M]
        v = v.permute(0, 2, 1, 3)
        sc = torch.clamp(torch.matmul(q, k), -3.0, 3.0)
        probs = fq(F.softmax(sc, dim=-1))
        av = torch.matmul(probs, v).permute(0, 2, 1, 3).reshape(*x.shape)
        return fq(lin(av, self.wAttnProj) + feat * self.attnScale)


def down2x(x):
    # x: [B, H, W, C] -> [B, H//2, W//2, C]
    B, H, W, C = x.shape
    return x.view(B, H // 2, 2, W // 2, 2, C).mean(dim=(2, 4))


def up2x_skip(x, skip, s):
    # x: [B, h, w, C], skip: [B, 2h, 2w, C]
    up = x.repeat_interleave(2, dim=1).repeat_interleave(2, dim=2)
    return fq(up + skip * s)


def pcg_noise(H, W, device):
    ys, xs = np.meshgrid(np.arange(H, dtype=np.uint32), np.arange(W, dtype=np.uint32), indexing='ij')
    s = (xs * np.uint32(0x8da6b343)) ^ (ys * np.uint32(0xd8163841)) ^ np.uint32(0x243f6a88)
    w = ((s >> ((s >> np.uint32(28)) + np.uint32(4))) ^ s) * np.uint32(0x108ef2d9)
    h = (w >> np.uint32(22)) ^ w

    def uni(mul, add):
        st = h * np.uint32(mul) + np.uint32(add)
        wu = ((st >> ((st >> np.uint32(28)) + np.uint32(4))) ^ st) * np.uint32(0x108ef2d9)
        return (((wu >> np.uint32(30)) ^ (wu >> np.uint32(8))) + np.uint32(1)).astype(np.float32) * 5.9604644775390625e-8

    a = uni(0xcaa5b80d, 0x21dd796b)
    b = uni(0x2c9277b5, 0xac564b05)
    c = uni(0x83232c31, 0x3463e0ac)
    d = uni(0xfa6dc5f9, 0x4712a88e)
    r0 = np.sqrt(-2.0 * np.log(a))
    r1 = np.sqrt(-2.0 * np.log(b))
    g0 = r0 * np.cos(6.283185307179586 * c)
    g1 = r1 * np.cos(6.283185307179586 * d)
    g2 = r1 * np.sin(6.283185307179586 * d)
    return torch.from_numpy(np.stack([g0, g1, g2], axis=-1)).to(device)


class DLSS5Net71(nn.Module):
    def __init__(self):
        super().__init__()
        self.blocks = nn.ModuleDict()
        self.blocks['block0'] = SwinBlock('block0', 32, True)
        for i in range(1, 5):
            self.blocks[f'block{i}'] = SwinBlock(f'block{i}', 32, True)
        for i in range(5, 9):
            self.blocks[f'block{i}'] = SwinBlock(f'block{i}', 64, False)
        for i in range(9, 15):
            self.blocks[f'block{i}'] = SwinBlock(f'block{i}', 128, False)
        for i in range(15, 23):
            self.blocks[f'block{i}'] = SwinBlock(f'block{i}', 256, False)
        for i in range(23, 31):
            self.blocks[f'block{i}'] = C512Block(f'block{i}')
        for i in range(31, 39):
            self.blocks[f'block{i}'] = VitBlock(f'block{i}')
        for i in range(40, 48):
            self.blocks[f'block{i}'] = C512Block(f'block{i}')
        for i in range(48, 56):
            self.blocks[f'block{i}'] = SwinBlock(f'block{i}', 256, False)
        for i in range(56, 62):
            self.blocks[f'block{i}'] = SwinBlock(f'block{i}', 128, False)
        for i in range(62, 66):
            self.blocks[f'block{i}'] = SwinBlock(f'block{i}', 64, False)
        for i in range(66, 70):
            self.blocks[f'block{i}'] = SwinBlock(f'block{i}', 32, True)
        self.blocks['post70'] = SwinBlock('post70', 32, True)

        def reg_mat(key, file, oC, iC, has_s):
            v, _ = read_asset(file)
            setattr(self, f'{key}_w', nn.Parameter(torch.from_numpy(v[:oC * iC].reshape(oC, iC))))
            if has_s:
                setattr(self, f'{key}_s', nn.Parameter(torch.from_numpy(v[oC * iC:oC * iC + oC])))

        reg_mat('ds4', 'block4-ds', 64, 32, False)
        reg_mat('ds8', 'block8-ds', 128, 64, False)
        reg_mat('ds14', 'block14-ds', 256, 128, False)
        reg_mat('ds22', 'block22-ds', 512, 256, False)
        reg_mat('head', 'head-matrix', 1024, 512, False)
        reg_mat('up39', 'decoder39-weights', 512, 1024, True)
        reg_mat('up48', 'block48-weights', 256, 512, True)
        reg_mat('up56', 'block56-weights', 128, 256, True)
        reg_mat('up62', 'block62-weights', 64, 128, True)
        reg_mat('up66', 'block66-weights', 32, 64, True)

        ps, _ = read_asset('post70-scales')
        self.post70_scales = nn.Parameter(torch.from_numpy(ps[:64]))
        ph, _ = read_asset('post70-head')
        self.post70_head = nn.Parameter(torch.from_numpy(ph[:96].reshape(3, 32)))

    def forward(self, rgb, noise_g3=None):
        # rgb: [B, H, W, 3]
        B, H, W, _ = rgb.shape
        if noise_g3 is None:
            noise_g3 = pcg_noise(H, W, rgb.device).unsqueeze(0).expand(B, -1, -1, -1)
        g0, g1, g2 = noise_g3[..., 0], noise_g3[..., 1], noise_g3[..., 2]
        r = (rgb[..., 0] - 0.5) * 0.125
        g = (rgb[..., 1] - 0.5) * 0.125
        b = (rgb[..., 2] - 0.5) * 0.125
        ones = torch.ones_like(r)
        zeros = torch.zeros_like(r)
        c0078 = ones * 0.0078125
        f = torch.stack([g1, g2, g, b, g0, ones, c0078, ones, r, g, ones, ones, b, r, ones, zeros], dim=-1)
        x = lin(f, self.blocks['block0'].wMat)
        x = self.blocks['block0'](x, 0)
        skip0 = x

        encSh = [0, 3, 1, 2, 0, 3, 1, 2]
        x = down2x(x)
        for i in range(1, 5):
            x = self.blocks[f'block{i}'](x, encSh[i - 1])
        skip0_half = x
        x = lin(down2x(x), self.ds4_w)
        skip1 = x

        for i in range(5, 9):
            x = self.blocks[f'block{i}'](x, encSh[i - 5])
        skip1 = x
        x = lin(down2x(x), self.ds8_w)

        for i in range(9, 15):
            x = self.blocks[f'block{i}'](x, encSh[i - 9])
        skip2 = x
        x = lin(down2x(x), self.ds14_w)

        for i in range(15, 23):
            x = self.blocks[f'block{i}'](x, encSh[i - 15])
        skip3 = x
        x = lin(down2x(x), self.ds22_w)

        for i in range(23, 31):
            x = self.blocks[f'block{i}'](x, encSh[i - 23])
        skip4 = x

        # ViT stage with vit_gather_grid
        xv = lin(down2x(x), self.head_w)  # [B, h64, w64, 1024]
        h64, w64 = xv.shape[1], xv.shape[2]
        vw = (w64 + 3) & ~3
        vh = (h64 + 3) & ~3
        xvp = F.pad(xv, (0, 0, 0, vw - w64, 0, vh - h64)).reshape(B, vh * vw, 1024)
        # Gather permutation (exact inverse in ungather)
        t = torch.arange(vh * vw, device=rgb.device)
        raster = (t & ~15) | ((t & 1) << 3) | ((t & 14) >> 1)
        c = torch.arange(1024, device=rgb.device)
        ch = c if os.environ.get('VIT_CH', '0') == '0' else (c & ~31) | ((c & 1) << 1) | ((c & 2) >> 1) | ((c & 4) << 2) | ((c & 24) >> 1)
        xg = xvp[:, raster][:, :, ch]
        for i in range(31, 39):
            xg = self.blocks[f'block{i}'](xg)
        # Ungather
        xung = torch.empty_like(xvp)
        xung[:, raster.unsqueeze(-1), ch.unsqueeze(0)] = xg
        x_vit = xung.view(B, vh, vw, 1024)[:, :h64, :w64, :]

        x = up2x_skip(lin(x_vit, self.up39_w), skip4, self.up39_s)
        for i in range(40, 48):
            x = self.blocks[f'block{i}'](x, encSh[i - 40])

        decSh = [0, 3, 1, 2, 0, 3, 1, 2, 1, 2, 0, 3, 1, 2, 0, 3, 1, 2]
        sh_i = 0
        x = up2x_skip(lin(x, self.up48_w), skip3, self.up48_s)
        for i in range(48, 56):
            x = self.blocks[f'block{i}'](x, decSh[sh_i]); sh_i += 1
        x = up2x_skip(lin(x, self.up56_w), skip2, self.up56_s)
        for i in range(56, 62):
            x = self.blocks[f'block{i}'](x, decSh[sh_i]); sh_i += 1
        x = up2x_skip(lin(x, self.up62_w), skip1, self.up62_s)
        for i in range(62, 66):
            x = self.blocks[f'block{i}'](x, decSh[sh_i]); sh_i += 1
        x = up2x_skip(lin(x, self.up66_w), skip0_half, self.up66_s)
        for i in range(66, 70):
            x = self.blocks[f'block{i}'](x, encSh[i - 66])

        up_post = x.repeat_interleave(2, dim=1).repeat_interleave(2, dim=2)
        x = up_post * self.post70_scales[:32] + skip0 * self.post70_scales[32:64]
        x = self.blocks['post70'](x, 3)
        acc = F.linear(x, self.post70_head)
        return torch.clamp(acc * 0.25 + rgb, 0.0, 1.0)


class VGGLoss(nn.Module):
    def __init__(self, device):
        super().__init__()
        vgg = models.vgg16(weights=models.VGG16_Weights.DEFAULT).features[:16].eval().to(device)
        for p in vgg.parameters():
            p.requires_grad_(False)
        self.slices = nn.ModuleList([vgg[:4], vgg[4:9], vgg[9:16]])
        self.register_buffer('mean', torch.tensor([0.485, 0.456, 0.406], device=device).view(1, 3, 1, 1))
        self.register_buffer('std', torch.tensor([0.229, 0.224, 0.225], device=device).view(1, 3, 1, 1))

    def forward(self, pred_hwc, ref_hwc):
        xp = (pred_hwc.permute(0, 3, 1, 2) - self.mean) / self.std
        xr = (ref_hwc.permute(0, 3, 1, 2) - self.mean) / self.std
        loss = 0.0
        for s in self.slices:
            xp = s(xp)
            xr = s(xr)
            loss = loss + F.l1_loss(xp, xr)
        return loss / 3.0


def export_model_to_assets(model, out_dir=None):
    # nunca no lugar: pasta nova = copia inteira do -orig (pesos, HIP\, codec) + so os arquivos treinados por cima
    import shutil
    out = pathlib.Path(out_dir) if out_dir else OUT_ASSETS
    if out.exists():
        shutil.rmtree(out)
    shutil.copytree(LIVE_ASSETS, out, ignore=shutil.ignore_patterns('logs', 'shader-cache'))  # HIP\ e codec da pasta ativa
    for p in ORIG_ASSETS.iterdir():  # pesos sempre a partir do original
        shutil.copy2(p, out / p.name)

    def save_stem(stem, patches):
        p32 = ORIG_ASSETS / f'{stem}.f32'
        p16 = ORIG_ASSETS / f'{stem}.f16'
        if p32.exists():
            arr = np.fromfile(p32, dtype=np.float32).copy()
            for off, t in patches:
                d = t.detach().float()
                if d.dim() >= 2 and stem != 'post70-head':  # o runtime exige matriz em FP8 E4M3 exato
                    d = d.clamp(-448.0, 448.0).to(torch.float8_e4m3fn).float()
                d = d.cpu().numpy().ravel()
                arr[off:off + d.size] = d
            arr.tofile(out / f'{stem}.f32')
        elif p16.exists():
            arr = np.fromfile(p16, dtype=np.float16).astype(np.float32)
            for off, t in patches:
                d = t.detach().float()
                if d.dim() >= 2 and stem != 'post70-head':  # o runtime exige matriz em FP8 E4M3 exato
                    d = d.clamp(-448.0, 448.0).to(torch.float8_e4m3fn).float()
                d = d.cpu().numpy().ravel()
                arr[off:off + d.size] = d
            arr.astype(np.float16).tofile(out / f'{stem}.f16')

    for i in range(70):
        if i == 39:  # nao existe block39 (o decoder39 e up39_w/up39_s)
            continue
        stem = f'block{i}'
        b = model.blocks[stem]
        if i <= 4 or i >= 66:
            pts = [(512, b.wExp), (512 + 4096, b.wCon), (512 + 8192, b.ffnScale)]
            if i == 0:
                pts.insert(0, (0, b.wMat))
            save_stem(f'{stem}-ffn', pts)
            save_stem(f'{stem}-attention', [(0, b.wQkv), (3072, b.wAttnProj), (8193, b.attnScale)])
        elif 23 <= i <= 30 or 40 <= i <= 47:
            save_stem(f'{stem}-ffwd', [(0, b.wMix), (262144, b.wExpG), (393216, b.wConG)])
            save_stem(f'{stem}-ffwd-projection', [(0, b.wProj), (262144, b.ffnScale)])
            save_stem(f'{stem}-attention', [(0, b.wQkv), (3 * 262144, b.wAttnProj), (4 * 262144 + 16 * 4096 + 16, b.attnScale)])
        elif 31 <= i <= 38:
            save_stem(f'{stem}-expand', [(0, b.wExp)])
            save_stem(f'{stem}-contract', [(0, b.wCon), (4194304, b.ffnScale)])
            save_stem(f'{stem}-qkv', [(0, b.wQkv)])
            save_stem(f'{stem}-projection', [(0, b.wAttnProj), (1048576, b.attnScale)])
        else:
            CC = b.C * b.C
            save_stem(f'{stem}-ffn', [(0, b.wExp), (4 * CC, b.wCon), (8 * CC, b.wProj), (9 * CC, b.ffnScale)])
            save_stem(f'{stem}-attention', [(0, b.wQkv), (3 * CC, b.wAttnProj), (4 * CC + (b.C // 32) * 4096 + (b.C // 32), b.attnScale)])

    p70 = model.blocks['post70']
    save_stem('post70-ffn', [(512, p70.wExp), (512 + 4096, p70.wCon), (512 + 8192, p70.ffnScale)])
    save_stem('post70-attention', [(0, p70.wQkv), (3072, p70.wAttnProj), (8193, p70.attnScale)])
    save_stem('post70-scales', [(0, model.post70_scales)])
    save_stem('post70-head', [(0, model.post70_head)])

    for key, file, oC, iC, hs in [
        ('ds4', 'block4-ds', 64, 32, False), ('ds8', 'block8-ds', 128, 64, False),
        ('ds14', 'block14-ds', 256, 128, False), ('ds22', 'block22-ds', 512, 256, False),
        ('head', 'head-matrix', 1024, 512, False),
        ('up39', 'decoder39-weights', 512, 1024, True), ('up48', 'block48-weights', 256, 512, True),
        ('up56', 'block56-weights', 128, 256, True), ('up62', 'block62-weights', 64, 128, True),
        ('up66', 'block66-weights', 32, 64, True),
    ]:
        pts = [(0, getattr(model, f'{key}_w'))]
        if hs:
            pts.append((oC * iC, getattr(model, f'{key}_s')))
        save_stem(file, pts)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--parity_only', action='store_true')
    ap.add_argument('--rounds', type=int, default=5)
    ap.add_argument('--steps_per_round', type=int, default=100)
    ap.add_argument('--patch', type=int, default=384)
    ap.add_argument('--lr', type=float, default=3e-4)
    ap.add_argument('--margin', type=float, default=0.10)
    args = ap.parse_args()

    device = torch.device('cuda')
    model = DLSS5Net71().to(device)
    print(f'Modelo 71 blocos carregado na GPU: {torch.cuda.get_device_name(0)} | Params={sum(p.numel() for p in model.parameters()):,}')

    # Carrega pares alinhados 2x e 2xb
    pairs = []
    for n in ('2x', '2xb'):
        inp = torch.from_numpy(np.asarray(Image.open(SEP_DIR / f'{n}_off_aligned.png').convert('RGB'), dtype=np.float32) / 255.0).to(device)
        ref = torch.from_numpy(np.asarray(Image.open(SEP_DIR / f'{n}_on_aligned.png').convert('RGB'), dtype=np.float32) / 255.0).to(device)
        pairs.append((n, inp, ref))

    if args.parity_only:
        with torch.no_grad():
            inp_s = F.interpolate(pairs[0][1].permute(2, 0, 1).unsqueeze(0), size=(256, 256), mode='area').permute(0, 2, 3, 1)
            out_s = model(inp_s)
            print('Parity forward OK! shape=', out_s.shape, 'mean=', float(out_s.mean()))
        return

    vgg_loss = VGGLoss(device)
    rois_focus = {
        '2x':  [(400, 500), (500, 750), (120, 500)],   # testa/rosto, olho, cabelo
        '2xb': [(250, 450), (150, 1550), (120, 1550)], # testa/rosto homem, olho/rosto mulher, cabelo
    }

    rng = np.random.default_rng(123)
    H, W, _ = pairs[0][1].shape
    patch = args.patch
    t0 = time.perf_counter()

    def eval_val():
        with torch.no_grad():
            psnrs = []
            for name_p, inp, ref in pairs:
                mse = 0.0
                for ry, rx in rois_focus[name_p]:  # recortes fixos de 512 nas regioes de rosto/olho/cabelo
                    y0 = max(0, min(H - 512, ry)); x0 = max(0, min(W - 512, rx))
                    pr = model(inp[y0:y0 + 512, x0:x0 + 512].unsqueeze(0))
                    mse += float(F.mse_loss(pr, ref[y0:y0 + 512, x0:x0 + 512].unsqueeze(0)).item()) / 3
                psnrs.append(10.0 * np.log10(1.0 / max(mse, 1e-12)))
            return psnrs

    ps_init = eval_val()
    print(f'[Inicial FP32/FP8] PSNR_2x={ps_init[0]:.2f} dB | PSNR_2xb={ps_init[1]:.2f} dB')

    for rnd in range(1, args.rounds + 1):
        w_base_list = [p.detach().clone() for p in model.parameters()]
        lr_rnd = args.lr * (0.85 ** (rnd - 1))
        opt = torch.optim.AdamW(model.parameters(), lr=lr_rnd, weight_decay=0.0)
        sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, T_max=args.steps_per_round, eta_min=lr_rnd * 0.2)

        for step in range(1, args.steps_per_round + 1):
            opt.zero_grad(set_to_none=True)
            total_loss = 0.0
            for name_p, inp, ref in pairs:
                if step % 2 == 1:
                    ry, rx = rois_focus[name_p][step % 3]
                    y0 = max(0, min(H - patch, ry + int(rng.integers(-64, 65))))
                    x0 = max(0, min(W - patch, rx + int(rng.integers(-64, 65))))
                else:
                    y0 = int(rng.integers(0, H - patch + 1))
                    x0 = int(rng.integers(0, W - patch + 1))

                pin = inp[y0:y0 + patch, x0:x0 + patch].unsqueeze(0)
                pref = ref[y0:y0 + patch, x0:x0 + patch].unsqueeze(0)
                pred = model(pin)

                l1 = F.l1_loss(pred, pref)
                gx_p = pred[:, :, 1:] - pred[:, :, :-1]
                gx_r = pref[:, :, 1:] - pref[:, :, :-1]
                gy_p = pred[:, 1:, :] - pred[:, :-1, :]
                gy_r = pref[:, 1:, :] - pref[:, :-1, :]
                grad_l = F.l1_loss(gx_p, gx_r) + F.l1_loss(gy_p, gy_r)
                vl = vgg_loss(pred, pref)
                loss = l1 + 0.35 * grad_l + 0.15 * vl
                loss.backward()
                total_loss += float(loss.item())

            torch.nn.utils.clip_grad_norm_(model.parameters(), 1.0)
            opt.step()
            sched.step()
            with torch.no_grad():
                for p, wb in zip(model.parameters(), w_base_list):
                    m = args.margin * wb.abs()
                    p.clamp_(wb - m, wb + m)

            if step % 50 == 0 or step == args.steps_per_round:
                ps = eval_val()
                print(f'  [Rodada {rnd}/{args.rounds} | Step {step:3d}/{args.steps_per_round}] {time.perf_counter()-t0:.1f}s | Loss={total_loss/2:.4f} | PSNR_2x={ps[0]:.2f} dB | PSNR_2xb={ps[1]:.2f} dB')

        ck = ROOT / 'bin' / 'runtime' / 'treino_ckpt'; ck.mkdir(parents=True, exist_ok=True)
        torch.save(model.state_dict(), ck / f'rodada{rnd}.pt')
        export_model_to_assets(model, ck / f'assets_rodada{rnd}')  # cada rodada vira uma pasta de pesos testavel no runtime

    # Exportar para o runtime FP8 (native-game-tiled-assets)
    export_model_to_assets(model)
    print(f'Pesos treinados ({args.rounds}x +-{int(args.margin*100)}%) exportados para {OUT_ASSETS}')



if __name__ == '__main__':
    main()
