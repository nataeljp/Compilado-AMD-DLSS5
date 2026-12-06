import argparse
import ctypes
import json
import os
import pathlib
import time
import cv2
import numpy as np
from PIL import Image
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import calibra_int4_nvidia as cal

ROOT = pathlib.Path(r'D:\AI_Claude\DLSS5-Overlay')
ORIG_ASSETS = ROOT / 'bin' / 'runtime' / 'native-game-tiled-assets-orig'
LIVE_ASSETS = ROOT / 'bin' / 'runtime' / 'native-game-tiled-assets'
OUT_DIR = ROOT / 'bin' / 'runtime' / 'hip_int4'

lib = cal.lib
lib.Int4Net_GetOrigFloat.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p]
lib.Int4Net_SetLayerWeights.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p]


def export_assets(layer_map):
    """Exporta matrizes otimizadas (com margem +-10%) de volta para .f32/.f16 no runtime live."""
    # Agrupa modificacoes por arquivo de origem
    by_stem = {}
    for name, w in layer_map.items():
        if name == 'post70.scales':
            by_stem.setdefault('post70-scales', []).append((0, w))
        elif name == 'post70.head':
            by_stem.setdefault('post70-head', []).append((0, w))
        elif name.startswith('up'):
            # up66, up62, up56, up48, up39
            file_map = {
                'up39': 'decoder39-weights', 'up48': 'block48-weights',
                'up56': 'block56-weights', 'up62': 'block62-weights', 'up66': 'block66-weights'
            }
            base = name.split('.')[0]
            stem = file_map[base]
            if name.endswith('.skipScale'):
                # offset = outN * inK
                dims = {'up39': 512*1024, 'up48': 256*512, 'up56': 128*256, 'up62': 64*128, 'up66': 32*64}
                by_stem.setdefault(stem, []).append((dims[base], w))
            else:
                by_stem.setdefault(stem, []).append((0, w))
        elif '.' in name:
            block, part = name.split('.', 1)
            if part in ('wMat', 'wExp', 'wCon', 'wProj', 'ffnScale'):
                if block == 'block0' or block in ('block1', 'block2', 'block3', 'block4', 'block66', 'block67', 'block68', 'block69', 'post70'):
                    offs = {'wMat': 0, 'wExp': 512, 'wCon': 512 + 4096, 'ffnScale': 512 + 8192}
                    by_stem.setdefault(f'{block}-ffn', []).append((offs[part], w))
                else:
                    # Mh blocks
                    C = w.size if part == 'ffnScale' else int(round((w.size / (4 if part in ('wExp','wCon') else 1)) ** 0.5))
                    CC = C * C
                    offs = {'wExp': 0, 'wCon': 4 * CC, 'wProj': 8 * CC, 'ffnScale': 9 * CC}
                    by_stem.setdefault(f'{block}-ffn', []).append((offs[part], w))
            elif part in ('wQkv', 'wAttnProj', 'attnScale'):
                if block in ('block0', 'block1', 'block2', 'block3', 'block4', 'block66', 'block67', 'block68', 'block69', 'post70'):
                    offs = {'wQkv': 0, 'wAttnProj': 3072, 'attnScale': 8193}
                    by_stem.setdefault(f'{block}-attention', []).append((offs[part], w))
                else:
                    C = w.size if part == 'attnScale' else (w.size if part == 'wAttnProj' else int(round((w.size / 3) ** 0.5)))
                    if part == 'wAttnProj': C = int(round(w.size ** 0.5))
                    CC = C * C
                    offs = {'wQkv': 0, 'wAttnProj': 3 * CC, 'attnScale': 4 * CC + (C // 32) * 4096 + (C // 32)}
                    by_stem.setdefault(f'{block}-attention', []).append((offs[part], w))

    updated = 0
    for stem, patches in by_stem.items():
        p32 = ORIG_ASSETS / f'{stem}.f32'
        p16 = ORIG_ASSETS / f'{stem}.f16'
        if p32.exists():
            arr = np.fromfile(p32, dtype=np.float32).copy()
            for off, w in patches:
                arr[off:off + w.size] = w.astype(np.float32)
            arr.tofile(LIVE_ASSETS / f'{stem}.f32')
            updated += 1
        elif p16.exists():
            arr = np.fromfile(p16, dtype=np.float16).astype(np.float32)
            for off, w in patches:
                arr[off:off + w.size] = w.astype(np.float32)
            arr.astype(np.float16).tofile(LIVE_ASSETS / f'{stem}.f16')
            updated += 1
    return updated


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--steps', type=int, default=120)
    ap.add_argument('--lr', type=float, default=0.015)
    ap.add_argument('--eps', type=float, default=0.025)
    ap.add_argument('--net_w', type=int, default=640)
    ap.add_argument('--net_h', type=int, default=704)
    args = ap.parse_args()

    os.environ['INT4_NO_AUTOCALIB'] = '1'
    pairs = cal.load_aligned_pairs(ROOT / 'referencia_nvidia' / 'separadas')
    H, W, _ = pairs[0][1].shape

    nw = (args.net_w + 63) & ~63
    nh = (args.net_h + 63) & ~63

    prep = []
    for name_p, inp, ref in pairs:
        inp_net = cv2.resize(inp, (nw, nh), interpolation=cv2.INTER_AREA)
        upscaler = cal.GuidedUpscaler(inp, inp_net)
        rgba_net = np.ones((nh, nw, 4), dtype=np.float32)
        rgba_net[:, :, :3] = inp_net
        rois = cal.extract_rois(ref)
        ev = cal.Evaluator(ref, rois)
        orig_mid = cv2.resize(inp, (960, 540), interpolation=cv2.INTER_AREA)
        prep.append({'name': name_p, 'inp': inp, 'ref': ref, 'inp_net': inp_net, 'rgba': rgba_net,
                     'upscaler': upscaler, 'rois': rois, 'ev': ev, 'orig_mid': orig_mid})

    ctx = lib.Int4Net_Create(str(ORIG_ASSETS), str(cal.HSACO_PATH).encode())
    assert ctx and lib.Int4Net_Resize(ctx, nw, nh) == 1
    n_params = lib.Int4Net_GetParamCount(ctx)
    names = [lib.Int4Net_GetParamName(ctx, i).decode() for i in range(n_params)]

    # Selecionar matrizes de peso reais (Margem +-10% do original)
    target_prefixes = ('block0.', 'block1.', 'block2.', 'block3.', 'block4.',
                       'block66.', 'block67.', 'block68.', 'block69.', 'post70.', 'up66', 'up62', 'up56', 'up48', 'up39')
    opt_layers = []
    outN, inK, so = ctypes.c_uint32(), ctypes.c_uint32(), ctypes.c_int()
    total_weights = 0
    for i, nm in enumerate(names):
        if nm.startswith(target_prefixes) or nm.endswith(('.ffnScale', '.attnScale', '.skipScale')):
            lib.Int4Net_GetLayerDims(ctx, i, ctypes.byref(outN), ctypes.byref(inK), ctypes.byref(so))
            sz = int(outN.value) if so.value == 1 else int(outN.value) * int(inK.value)
            w0 = np.empty(sz, dtype=np.float32)
            lib.Int4Net_GetOrigFloat(ctx, i, w0.ctypes.data_as(ctypes.c_void_p))
            margin = 0.10 * np.abs(w0)
            opt_layers.append({
                'idx': i, 'name': nm, 'w0': w0, 'w': w0.copy(),
                'w_min': w0 - margin, 'w_max': w0 + margin,
                'm': np.zeros_like(w0), 'v': np.zeros_like(w0)
            })
            total_weights += sz

    print(f'Matrizes selecionadas: {len(opt_layers)} ({total_weights:,} pesos) | Margem rigorosa: +-10% | SPSA steps={args.steps}')
    out_net = np.empty((nh, nw, 3), dtype=np.float32)

    def eval_loss():
        scores = []
        psnrs = []
        for item in prep:
            assert lib.Int4Net_Run(ctx, item['rgba'].ctypes.data_as(ctypes.c_void_p), out_net.ctypes.data_as(ctypes.c_void_p), 1, None) == 1
            mid, ph, pe, ps, pb = item['upscaler'].apply_fast(item['inp'], item['inp_net'], out_net, item['orig_mid'], item['rois'])
            m = item['ev'].score_fast(mid, ph, pe, ps, pb)
            scores.append(m['score'])
            psnrs.append(m['psnr'])
        return float(np.mean(scores)), float(np.mean(psnrs))

    s0, p0 = eval_loss()
    print(f'[Baseline SPSA] Score={s0:.5f} | PSNR={p0:.2f} dB')
    best_s = s0
    best_weights = {L['name']: L['w'].copy() for L in opt_layers}

    rng = np.random.default_rng(42)
    b1, b2, eps_adam = 0.9, 0.999, 1e-8
    t0 = time.perf_counter()

    for step in range(1, args.steps + 1):
        eps_t = args.eps * (0.985 ** step)
        lr_t = args.lr * (0.99 ** step)
        deltas = []
        # +eps
        for L in opt_layers:
            d = rng.choice([-1.0, 1.0], size=L['w'].shape).astype(np.float32)
            deltas.append(d)
            w_p = np.clip(L['w'] + eps_t * np.maximum(np.abs(L['w0']), 1e-4) * d, L['w_min'], L['w_max'])
            lib.Int4Net_SetLayerWeights(ctx, L['idx'], w_p.ctypes.data_as(ctypes.c_void_p))
        sp, _ = eval_loss()

        # -eps
        for L, d in zip(opt_layers, deltas):
            w_m = np.clip(L['w'] - eps_t * np.maximum(np.abs(L['w0']), 1e-4) * d, L['w_min'], L['w_max'])
            lib.Int4Net_SetLayerWeights(ctx, L['idx'], w_m.ctypes.data_as(ctypes.c_void_p))
        sm, _ = eval_loss()

        # Adam update
        diff = (sp - sm) / (2.0 * eps_t)
        for L, d in zip(opt_layers, deltas):
            g = diff * d / np.maximum(np.abs(L['w0']), 1e-4)
            L['m'] = b1 * L['m'] + (1.0 - b1) * g
            L['v'] = b2 * L['v'] + (1.0 - b2) * (g * g)
            m_hat = L['m'] / (1.0 - b1 ** step)
            v_hat = L['v'] / (1.0 - b2 ** step)
            L['w'] = np.clip(L['w'] - lr_t * np.maximum(np.abs(L['w0']), 1e-4) * m_hat / (np.sqrt(v_hat) + eps_adam), L['w_min'], L['w_max'])
            lib.Int4Net_SetLayerWeights(ctx, L['idx'], L['w'].ctypes.data_as(ctypes.c_void_p))

        sc, pc = eval_loss()
        if sc < best_s:
            best_s = sc
            best_weights = {L['name']: L['w'].copy() for L in opt_layers}
        if step % 15 == 0 or step == args.steps:
            print(f'  [SPSA {step:3d}/{args.steps}] {time.perf_counter()-t0:.1f}s | Score={sc:.5f} (best={best_s:.5f}) | PSNR={pc:.2f} dB')
        time.sleep(0.01)

    # Aplica melhores pesos e exporta para o runtime live (.f32/.f16)
    for L in opt_layers:
        w_best = best_weights[L['name']]
        lib.Int4Net_SetLayerWeights(ctx, L['idx'], w_best.ctypes.data_as(ctypes.c_void_p))

    n_exp = export_assets(best_weights)
    print(f'Exportados {n_exp} arquivos de pesos otimizados (+-10%) para {LIVE_ASSETS}')

    # Salva comparativos finais
    preds_f = []
    for item in prep:
        assert lib.Int4Net_Run(ctx, item['rgba'].ctypes.data_as(ctypes.c_void_p), out_net.ctypes.data_as(ctypes.c_void_p), 1, None) == 1
        pf = item['upscaler'].apply(item['inp'], item['inp_net'], out_net).copy()
        preds_f.append(pf)
        # Baseline original rapido para comparacao visual
        cal.save_comparison(item['inp'], item['inp'], pf, item['ref'], item['rois'], OUT_DIR / f'spsa_{item["name"]}_nvidia.png')

    lib.Int4Net_Destroy(ctx)


if __name__ == '__main__':
    main()
