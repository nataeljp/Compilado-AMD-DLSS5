"""Saida FINAL do overlay em SDR e em HDR (o mesmo quadro em luz linear x branco de papel, como um jogo HDR entrega),
contra a foto ON da NVIDIA. Com o caminho HDR certo, as duas saem iguais (o branco de papel volta a 1).
Uso: python avalia_hdr.py   (depois de avalia_runtime.py, que deixa <AVALIA_TMP>/dlss5_avalia/<par>_off.png)"""
import os, subprocess, pathlib, tempfile, json
import numpy as np
from PIL import Image

ROOT = pathlib.Path(r'D:\AI_Claude\DLSS5-Overlay')
EXE = ROOT / 'bin' / 'DLSS5Overlay.exe'
TMP = pathlib.Path(os.environ.get('AVALIA_TMP', tempfile.gettempdir())) / 'dlss5_avalia'
SEP = ROOT / 'referencia_nvidia' / 'separadas'
W, H, NITS = 1920, 1080, 240.0
CFG = {"alturaRede": 1080, "temporalRede": 0, "modo": 0, "modelo": 0, "mascara": False}
Y0 = {'2x': 300, '2xb': 0}


def srgb(x):
    x = np.clip(x, 0, 1)
    return np.where(x <= 0.0031308, x * 12.92, 1.055 * np.power(x, 1 / 2.4) - 0.055)


def roda(ent, tag, hdr):
    dump = TMP / f'dump_{tag}'
    dump.mkdir(parents=True, exist_ok=True)
    cfg = TMP / 'cfg_hdr.json'
    cfg.write_text(json.dumps(CFG))
    args = [str(EXE), '--config', str(cfg), '--imagem', str(ent), '--quadros', '4', '--dump', str(dump), '--sem-painel']
    if hdr:
        args += ['--hdr-sintetico', str(NITS)]
    subprocess.run(args, check=True, timeout=300)
    raw = (dump / 'saida.rgba').read_bytes()
    if hdr:
        return srgb(np.frombuffer(raw, np.float16).astype(np.float32).reshape(H, W, 4)[..., :3] / (NITS / 80))
    return np.frombuffer(raw, np.uint8).reshape(H, W, 4)[..., :3].astype(np.float32) / 255


def psnr(a, b):
    return round(10 * np.log10(1 / max(float(((a - b) ** 2).mean()), 1e-12)), 2)


if __name__ == '__main__':
    for nome, y0 in Y0.items():
        on = Image.open(SEP / f'{nome}_on_aligned.png').convert('RGB')
        on = on.resize((W, round(on.size[1] * W / on.size[0])), Image.LANCZOS).crop((0, y0, W, y0 + H))
        ref = np.asarray(on, np.float32) / 255
        s, h = roda(TMP / f'{nome}_off.png', f'sdr_{nome}', False), roda(TMP / f'{nome}_off.png', f'hdr_{nome}', True)
        print(nome, json.dumps({'sdr_vs_nvidia': psnr(s, ref), 'hdr_vs_nvidia': psnr(h, ref), 'hdr_vs_sdr': psnr(h, s)}), flush=True)
