"""Mede pesos no runtime real: entrada OFF da NVIDIA -> rede do runtime (codec normal, saida linear -> sRGB) -> PSNR contra a ON.
Uso: python avalia_runtime.py <pasta_assets> [<pasta_assets> ...]   (cada pasta = um native-game-tiled-assets)
Monta para cada pasta um runtime de teste (as duas DLLs do bin\runtime + a pasta de pesos) e roda o DLSS5Overlay --runtime."""
import sys, os, shutil, subprocess, pathlib, tempfile, json
import numpy as np
from PIL import Image

ROOT = pathlib.Path(r'D:\AI_Claude\DLSS5-Overlay')
SEP = ROOT / 'referencia_nvidia' / 'separadas'
EXE = ROOT / 'bin' / 'DLSS5Overlay.exe'
TMP = pathlib.Path(os.environ.get('AVALIA_TMP', tempfile.gettempdir())) / 'dlss5_avalia'
W, H = 1920, 1080
# recorte (y0 depois de escalar a largura para 1920) e regioes (y0, y1, x0, x1) no recorte: rosto/olho/cabelo
PARES = {'2x': (300, {'olho': (220, 420, 760, 990), 'testa': (100, 290, 520, 980), 'cabelo': (0, 230, 360, 1130)}),
         '2xb': (0, {'olho': (180, 340, 1700, 1860), 'testa': (170, 260, 1660, 1810), 'cabelo': (80, 230, 1610, 1860)})}
CFG = {"fonte": 0, "alturaRede": 1080, "redePequena": False, "redeCompleta": True, "passes": 1, "temporalRede": 0,
       "dnAtivo": False, "modo": 0, "modelo": 1, "tomLocal": 1, "estruturaLocal": 1, "estruturaPele": 1, "mascara": False}


def prepara(nome, y0):
    def carrega(lado):
        im = Image.open(SEP / f'{nome}_{lado}_aligned.png').convert('RGB')
        im = im.resize((W, round(im.size[1] * W / im.size[0])), Image.LANCZOS)
        return im.crop((0, y0, W, y0 + H))
    TMP.mkdir(parents=True, exist_ok=True)
    ent = TMP / f'{nome}_off.png'
    carrega('off').save(ent)
    ref = np.asarray(carrega('on'), np.float32) / 255
    return ent, ref


def roda(assets, ent, tag):
    rt = TMP / f'rt_{tag}'
    if rt.exists():
        shutil.rmtree(rt)
    rt.mkdir(parents=True)
    for d in ('LmxxfNrRuntime.dll', 'lmxxf_upstream.dll'):
        shutil.copy2(ROOT / 'bin' / 'runtime' / d, rt / d)
    dst = rt / 'native-game-tiled-assets'  # a pasta ativa (HIP\, codec) com os pesos testados por cima
    shutil.copytree(ROOT / 'bin' / 'runtime' / 'native-game-tiled-assets', dst, ignore=shutil.ignore_patterns('logs', 'shader-cache'))
    for p in pathlib.Path(assets).glob('*.f*'):
        if p.suffix in ('.f32', '.f16'):
            shutil.copy2(p, dst / p.name)
    cfg = TMP / 'cfg.json'
    cfg.write_text(json.dumps(dict(CFG, modelo=int(os.environ.get('AVALIA_MODELO', '1')))))
    dump = TMP / f'dump_{tag}'
    dump.mkdir(exist_ok=True)
    env = {k: v for k, v in os.environ.items() if k != 'DLSS5_CODEC_SRGB'}  # codec normal do produto (linear -> sRGB na rede -> linear)
    if os.environ.get('AVALIA_SRGB') == '1':
        env['DLSS5_CODEC_SRGB'] = '1'
    subprocess.run([str(EXE), '--config', str(cfg), '--imagem', str(ent), '--quadros', '4', '--dump', str(dump),
                    '--sem-painel', '--runtime', str(rt)], env=env, check=True, timeout=300)
    out = np.fromfile(dump / 'resposta_rede.bin', np.float16).astype(np.float32).reshape(H, W, 4)[..., :3]
    shutil.rmtree(rt)
    out = np.clip(out, 0, 1)  # o overlay lineariza o PNG antes da rede: volta para sRGB para comparar com a captura
    return np.where(out <= 0.0031308, out * 12.92, 1.055 * np.power(out, 1 / 2.4) - 0.055)


def psnr(a, b):
    return 10 * np.log10(1 / max(float(((a - b) ** 2).mean()), 1e-12))


if __name__ == '__main__':
    for i, a in enumerate(sys.argv[1:]):
        a = pathlib.Path(a)
        res = {}
        for nome, (y0, rois) in PARES.items():
            ent, ref = prepara(nome, y0)
            out = roda(a, ent, f'{i}_{nome}')
            entrada = np.asarray(Image.open(ent), np.float32) / 255
            res[nome] = {'total': round(psnr(out, ref), 2), 'entrada_total': round(psnr(entrada, ref), 2),
                         **{k: round(psnr(out[y0_:y1, x0:x1], ref[y0_:y1, x0:x1]), 2) for k, (y0_, y1, x0, x1) in rois.items()}}
            Image.fromarray((out * 255 + .5).astype(np.uint8)).save(TMP / f'saida_{a.name}_{nome}.png')
        print(a.name, json.dumps(res), flush=True)
