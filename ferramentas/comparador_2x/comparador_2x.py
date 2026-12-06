"""Comparador em tempo real em 1 janela visual única:
  1. ORIGINAL (A) | 2. NVIDIA 2X (B) | 3. OVERLAY AO VIVO (C) | 4. MAPA DIFF (C vs B)

O DLSS5Overlay roda em tempo real (Captura de Vídeo) diretamente sobre o slot da
Coluna 3 ("Comparador 2X - Alvo Overlay"), sem cobrir controles nem as outras colunas.
O rodapé exibe continuamente o mostrador tipo FPS (Vetor Δ e Decomposição A->B vs A->C)
e grava osd_monitor.json / osd_historico.jsonl para monitoramento em tempo real.
"""

from __future__ import annotations

import json
import os
import subprocess
import threading
import time
import tkinter as tk
from pathlib import Path
from tkinter import filedialog, ttk
from typing import Dict, Optional, Tuple

import cv2
import numpy as np

from captura_win32 import (
    ativar_dpi_aware,
    capturar_cliente_hwnd,
    obter_area_trabalho,
    obter_hwnd_topo,
    posicionar_acoplada,
    preparar_janela_alvo,
)
from metricas import (
    ParAlinhado,
    calcular_metricas,
    carregar_par_alinhado,
    gerar_mapa_visual,
    juntar_pares_vertical,
    salvar_relatorio_atomico,
)

PASTA_ATUAL = Path(__file__).resolve().parent
RAIZ_PROJETO = PASTA_ATUAL.parent.parent
PASTA_BIN = RAIZ_PROJETO / "bin"
EXE_OVERLAY = PASTA_BIN / "DLSS5Overlay.exe"
CFG_PADRAO_NVIDIA_4K_2X = PASTA_ATUAL / "padrao_nvidia_4k_2x.json"

CENA_PADRAO_2X = Path(r"C:\Users\natael\Downloads\2x.png")
CENA_PADRAO_2XB = Path(r"C:\Users\natael\Downloads\2xb.png")


def _arr_para_photoimage(rgb: np.ndarray) -> tk.PhotoImage:
    """Converte numpy uint8 HxWx3 RGB em tk.PhotoImage via PPM binário."""
    h, w = rgb.shape[:2]
    cab = f"P6 {w} {h} 255\n".encode("ascii")
    return tk.PhotoImage(data=cab + np.ascontiguousarray(rgb).tobytes(), format="PPM")


class ComparadorTempoRealApp:
    """Janela única integrada com Overlay ao vivo acoplado na Coluna 3."""

    def __init__(self) -> None:
        ativar_dpi_aware()
        self.work_rect = obter_area_trabalho()

        self.pares_base: Dict[str, ParAlinhado] = {}
        self._carregar_imagens_iniciais()

        self.cena_atual = (
            "Ambas juntas (2x + 2xb)"
            if "2x.png" in self.pares_base and "2xb.png" in self.pares_base
            else next(iter(self.pares_base))
        )
        self.par_ativo = self._obter_par_por_nome(self.cena_atual)

        self.zoom = 1.0
        self.pan_x = 0.5
        self.pan_y = 0.5
        self.escala_1_1 = False
        self.split_slider = 0.5

        self._photos: Dict[str, Optional[tk.PhotoImage]] = {"c1": None, "c2": None, "c3": None, "c4": None}
        self.alvo_crop_src: Tuple[int, int, int, int] = (0, 0, self.par_ativo.orig_rgb.shape[1], self.par_ativo.orig_rgb.shape[0])
        self.alvo_img_box: Tuple[int, int, int, int] = (0, 0, 1, 1)
        self._c4_box: Tuple[int, int, int, int] = (0, 0, 1, 1)
        self.overlay_capturado_full: Optional[np.ndarray] = None

        self._drag_origem: Optional[Tuple[int, int, float, float]] = None
        self._drag_slider = False
        self._calculando_metricas = False
        self._fechando = False
        self.ultimo_aviso_obstrucao = ""
        self.ultimo_salvamento = 0.0
        self.ultima_latencia_ms = 0.0
        self.proc_overlay: Optional[subprocess.Popen] = None

        # root = Janela Alvo (sem borda, GW_OWNER == 0 garantido para aparecer no combo JOGO do DLSS 5),
        # acoplada exatamente sobre o slot da Coluna 3 dentro da janela única!
        self.root = tk.Tk()
        self.root.title("Comparador 2X - Alvo Overlay")
        self.root.configure(bg="#0d0e11")
        self.root.protocol("WM_DELETE_WINDOW", self._ao_fechar)

        # Janela visual principal (única janela percebida pelo usuário)
        self.win = tk.Toplevel(self.root)
        self.win.title("Comparador 2X - DLSS 5 (Original | NVIDIA 2X | Overlay Ao Vivo | Diff)")
        self.win.configure(bg="#14161a")
        self.win.protocol("WM_DELETE_WINDOW", self._ao_fechar)

        self._montar_ui()
        self._posicionar_janela_inicial()
        self.win.update_idletasks()
        self.root.update_idletasks()

        self.hwnd_alvo = obter_hwnd_topo(self.root)
        self.hwnd_win = obter_hwnd_topo(self.win)
        preparar_janela_alvo(self.hwnd_alvo, sem_borda=True)

        self._sincronizar_slot_alvo()
        self._renderizar_imagens()
        self._agendar_loop()

    def _posicionar_janela_inicial(self) -> None:
        wl, wt, wr, wb = self.work_rect
        ww = wr - wl
        wh = wb - wt
        # Tamanho confortável (~74% x 82% da área útil) para nunca ocupar tudo nem cortar nada em DPI 175%
        jw = max(1120, int(ww * 0.74))
        jh = max(680, int(wh * 0.82))
        jx = wl + max(12, (ww - jw) // 2 - 120)
        jy = wt + max(12, (wh - jh) // 2)
        self.win.geometry(f"{jw}x{jh}+{jx}+{jy}")
        self.win.minsize(1060, 620)

    def _carregar_imagens_iniciais(self) -> None:
        if CENA_PADRAO_2X.exists():
            self.pares_base["2x.png"] = carregar_par_alinhado(str(CENA_PADRAO_2X), "2x.png")
        if CENA_PADRAO_2XB.exists():
            self.pares_base["2xb.png"] = carregar_par_alinhado(str(CENA_PADRAO_2XB), "2xb.png")
        if not self.pares_base:
            raise FileNotFoundError(f"Imagens não encontradas em {CENA_PADRAO_2X} ou {CENA_PADRAO_2XB}.")

    def _obter_par_por_nome(self, nome: str) -> ParAlinhado:
        if nome == "Ambas juntas (2x + 2xb)" and "2x.png" in self.pares_base and "2xb.png" in self.pares_base:
            return juntar_pares_vertical([self.pares_base["2x.png"], self.pares_base["2xb.png"]])
        return self.pares_base.get(nome) or next(iter(self.pares_base.values()))

    def _opcoes_cena(self) -> list[str]:
        opcoes = list(self.pares_base.keys())
        if "2x.png" in self.pares_base and "2xb.png" in self.pares_base:
            opcoes.insert(0, "Ambas juntas (2x + 2xb)")
        return opcoes

    def _listar_configs(self) -> list[str]:
        itens = ["Padrão NVIDIA 4K 2X", "bin/config.json (atual)"]
        perfis = PASTA_BIN / "perfis"
        if perfis.is_dir():
            for arq in sorted(perfis.glob("*.json")):
                if not arq.name.startswith("_"):
                    itens.append(f"perfil:{arq.stem}")
        return itens

    def _montar_ui(self) -> None:
        # Canvas da Janela Alvo (acoplada na Coluna 3; exibe SOMENTE Original limpa para o DLSS5Overlay capturar)
        self.canvas_alvo = tk.Canvas(self.root, bg="#0d0e11", highlightthickness=0, bd=0)
        self.canvas_alvo.pack(fill=tk.BOTH, expand=True)
        self.canvas_alvo.bind("<Configure>", lambda _e: self._renderizar_col3())
        self.canvas_alvo.bind("<MouseWheel>", self._on_wheel)
        self.canvas_alvo.bind("<ButtonPress-1>", self._on_drag_start)
        self.canvas_alvo.bind("<B1-Motion>", self._on_drag_move)

        style = ttk.Style(self.win)
        try:
            style.theme_use("clam")
        except Exception:
            pass
        bg = "#16181c"
        fg = "#e6e8ec"
        style.configure("TFrame", background=bg)
        style.configure("TLabel", background=bg, foreground=fg, font=("Segoe UI", 8))
        style.configure("TCheckbutton", background=bg, foreground=fg, font=("Segoe UI", 8))
        style.configure("TButton", font=("Segoe UI", 8, "bold"))

        # 1) TOPO (empacotado antes do centro para nunca ser cortado)
        topo = ttk.Frame(self.win, padding=(6, 4))
        topo.pack(side=tk.TOP, fill=tk.X)

        l1 = ttk.Frame(topo)
        l1.pack(fill=tk.X, pady=(0, 3))

        ttk.Label(l1, text="Cena:").pack(side=tk.LEFT, padx=(0, 3))
        self.var_cena = tk.StringVar(value=self.cena_atual)
        self.cb_cena = ttk.Combobox(l1, textvariable=self.var_cena, values=self._opcoes_cena(), state="readonly", width=20)
        self.cb_cena.pack(side=tk.LEFT, padx=(0, 6))
        self.cb_cena.bind("<<ComboboxSelected>>", self._ao_trocar_cena)

        ttk.Label(l1, text="Coluna 4:").pack(side=tk.LEFT, padx=(0, 3))
        self.var_mapa = tk.StringVar(value="Luz & Brilho (Verm=+ | Azul=-)")
        self.mapas = {
            "Luz & Brilho (Verm=+ | Azul=-)": "diff_luz",
            "Diferença Geral (|C-B|)": "diff_abs",
            "Sombras (L* < 25)": "diff_sombra",
            "Reflexos & Realces": "diff_reflexo",
            "Cor & Croma": "diff_cor",
            "Detalhes & Nitidez": "diff_detalhe",
            "Invented em C (fora A e B)": "diff_invented",
            "Slider (NVIDIA ↔ Overlay)": "slider",
        }
        cb_m = ttk.Combobox(l1, textvariable=self.var_mapa, values=list(self.mapas.keys()), state="readonly", width=25)
        cb_m.pack(side=tk.LEFT, padx=(0, 6))
        cb_m.bind("<<ComboboxSelected>>", lambda _e: self._renderizar_col4())

        ttk.Label(l1, text="Ganho:").pack(side=tk.LEFT)
        self.var_ganho = tk.DoubleVar(value=4.0)
        tk.Scale(
            l1,
            from_=1.0,
            to=10.0,
            resolution=0.5,
            orient=tk.HORIZONTAL,
            variable=self.var_ganho,
            bg=bg,
            fg=fg,
            troughcolor="#2b3038",
            highlightthickness=0,
            length=65,
            showvalue=True,
            command=lambda _v: self._renderizar_col4(),
        ).pack(side=tk.LEFT, padx=(2, 6))

        self.var_1_1 = tk.BooleanVar(value=False)
        ttk.Checkbutton(l1, text="1:1 (2160p)", variable=self.var_1_1, command=self._alternar_1_1).pack(side=tk.LEFT, padx=(0, 4))
        ttk.Button(l1, text="Reset", command=self._reset_zoom, width=6).pack(side=tk.LEFT, padx=(0, 4))
        ttk.Button(l1, text="Abrir PNG...", command=self._abrir_outra_imagem).pack(side=tk.LEFT)

        l2 = ttk.Frame(topo)
        l2.pack(fill=tk.X)

        ttk.Label(l2, text="Preset Overlay:").pack(side=tk.LEFT, padx=(0, 3))
        self.var_cfg = tk.StringVar(value="Padrão NVIDIA 4K 2X")
        ttk.Combobox(l2, textvariable=self.var_cfg, values=self._listar_configs(), state="readonly", width=21).pack(
            side=tk.LEFT, padx=(0, 6)
        )

        self.btn_overlay = ttk.Button(
            l2,
            text="▶ Ligar Overlay Ao Vivo (Padrão NVIDIA 4K 2X)",
            command=self._alternar_overlay_ao_vivo,
        )
        self.btn_overlay.pack(side=tk.LEFT, padx=(0, 8))

        ttk.Label(
            l2,
            text="Ou no painel DLSS5 já aberto: JOGO → 'Comparador 2X - Alvo Overlay' → Ligar",
            foreground="#9aa1ad",
        ).pack(side=tk.LEFT)

        # Barra de status
        self.var_status = tk.StringVar(value="Aguardando DLSS5Overlay na Coluna 3 (tempo real)...")
        tk.Label(
            self.win,
            textvariable=self.var_status,
            bg="#0e1013",
            fg="#76b900",
            anchor="w",
            padx=8,
            pady=3,
            font=("Segoe UI", 8, "bold"),
        ).pack(side=tk.TOP, fill=tk.X)

        # 2) RODAPÉ OSD (empacotado ANTES do centro para nunca ser cortado!)
        frame_osd = tk.Frame(self.win, bg="#0b0d11", highlightbackground="#2d333d", highlightthickness=1)
        frame_osd.pack(side=tk.BOTTOM, fill=tk.X, padx=6, pady=(2, 6))

        self.txt_osd_esq = tk.Text(
            frame_osd,
            height=6,
            width=52,
            bg="#0b0d11",
            fg="#e4e8ee",
            font=("Consolas", 8, "bold"),
            bd=0,
            padx=8,
            pady=4,
            highlightthickness=0,
            wrap=tk.NONE,
        )
        self.txt_osd_esq.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)

        self.txt_osd_dir = tk.Text(
            frame_osd,
            height=6,
            width=54,
            bg="#0b0d11",
            fg="#e4e8ee",
            font=("Consolas", 8, "bold"),
            bd=0,
            padx=8,
            pady=4,
            highlightthickness=0,
            wrap=tk.NONE,
        )
        self.txt_osd_dir.pack(side=tk.LEFT, fill=tk.BOTH, expand=True)

        for tw in (self.txt_osd_esq, self.txt_osd_dir):
            tw.tag_configure("hdr", foreground="#76b900")
            tw.tag_configure("sub", foreground="#58c4dc")
            tw.tag_configure("warn", foreground="#f0c440")
            tw.tag_configure("dim", foreground="#8b929e")
            tw.configure(state=tk.DISABLED)

        # 3) CENTRO: 4 colunas iguais dentro da mesma janela
        centro = ttk.Frame(self.win, padding=(6, 4))
        centro.pack(side=tk.TOP, fill=tk.BOTH, expand=True)
        for c in range(4):
            centro.columnconfigure(c, weight=1, uniform="col")
        centro.rowconfigure(1, weight=1)

        titulos = [
            "1. ORIGINAL (A)",
            "2. NVIDIA 2X (B)",
            "3. OVERLAY AO VIVO (C)",
            "4. MAPA DIFF (C vs B)",
        ]
        for idx, tit in enumerate(titulos):
            cor = "#76b900" if idx == 2 else "#d4dae4"
            tk.Label(centro, text=tit, bg="#16181c", fg=cor, font=("Segoe UI", 8, "bold")).grid(
                row=0, column=idx, sticky="ew", pady=(0, 2)
            )

        self.canvas_c1 = tk.Canvas(centro, bg="#0d0e11", highlightthickness=0, bd=0)
        self.canvas_c1.grid(row=1, column=0, sticky="nsew", padx=(0, 3))

        self.canvas_c2 = tk.Canvas(centro, bg="#0d0e11", highlightthickness=0, bd=0)
        self.canvas_c2.grid(row=1, column=1, sticky="nsew", padx=3)

        # Coluna 3: slot reservado onde self.root (Alvo Overlay) encaixa exatamente por cima!
        self.slot_c3 = tk.Frame(centro, bg="#0d0e11", highlightthickness=1, highlightbackground="#2e4d12")
        self.slot_c3.grid(row=1, column=2, sticky="nsew", padx=3)

        self.canvas_c4 = tk.Canvas(centro, bg="#0d0e11", highlightthickness=0, bd=0)
        self.canvas_c4.grid(row=1, column=3, sticky="nsew", padx=(3, 0))

        for cv_w in (self.canvas_c1, self.canvas_c2):
            cv_w.bind("<MouseWheel>", self._on_wheel)
            cv_w.bind("<ButtonPress-1>", self._on_drag_start)
            cv_w.bind("<B1-Motion>", self._on_drag_move)

        self.canvas_c4.bind("<MouseWheel>", self._on_wheel)
        self.canvas_c4.bind("<ButtonPress-1>", self._on_c4_press)
        self.canvas_c4.bind("<B1-Motion>", self._on_c4_motion)
        self.canvas_c4.bind("<ButtonRelease-1>", self._on_c4_release)

        # Eventos de janela para manter a Coluna 3 perfeitamente acoplada
        self.win.bind("<Configure>", lambda _e: self._on_win_configure())
        self.win.bind("<FocusIn>", lambda _e: self._sincronizar_slot_alvo())
        self.win.bind("<Unmap>", lambda _e: posicionar_acoplada(self.hwnd_alvo, 0, 0, 32, 32, mostrar=False))
        self.win.bind("<Map>", lambda _e: self._sincronizar_slot_alvo())

    def _on_win_configure(self) -> None:
        self._sincronizar_slot_alvo()
        self._renderizar_imagens()

    def _sincronizar_slot_alvo(self) -> None:
        if not hasattr(self, "hwnd_alvo"):
            return
        try:
            if self.win.state() == "iconic":
                posicionar_acoplada(self.hwnd_alvo, 0, 0, 32, 32, mostrar=False)
                return
            sx = self.slot_c3.winfo_rootx()
            sy = self.slot_c3.winfo_rooty()
            sw = self.slot_c3.winfo_width()
            sh = self.slot_c3.winfo_height()
            if sw >= 32 and sh >= 32:
                posicionar_acoplada(self.hwnd_alvo, sx, sy, sw, sh, mostrar=True)
        except Exception:
            pass

    def _ao_trocar_cena(self, _e=None) -> None:
        self.cena_atual = self.var_cena.get()
        self.par_ativo = self._obter_par_por_nome(self.cena_atual)
        self.overlay_capturado_full = None
        self._reset_zoom()

    def _abrir_outra_imagem(self) -> None:
        arq = filedialog.askopenfilename(
            title="Abrir imagem lado a lado (Original | NVIDIA 2X)",
            filetypes=[("Imagens", "*.png;*.jpg;*.jpeg;*.bmp"), ("Todos", "*.*")],
        )
        if not arq:
            return
        nome = os.path.basename(arq)
        try:
            self.pares_base[nome] = carregar_par_alinhado(arq, nome)
            self.cb_cena.configure(values=self._opcoes_cena())
            self.var_cena.set(nome)
            self._ao_trocar_cena()
        except Exception as exc:
            self.var_status.set(f"Erro ao abrir imagem: {exc}")

    def _alternar_1_1(self) -> None:
        self.escala_1_1 = bool(self.var_1_1.get())
        self._renderizar_imagens()

    def _reset_zoom(self) -> None:
        self.zoom = 1.0
        self.pan_x = 0.5
        self.pan_y = 0.5
        self.var_1_1.set(False)
        self.escala_1_1 = False
        self._renderizar_imagens()

    def _on_wheel(self, e) -> None:
        fator = 1.18 if e.delta > 0 else 1.0 / 1.18
        if self.escala_1_1:
            self.escala_1_1 = False
            self.var_1_1.set(False)
        self.zoom = float(np.clip(self.zoom * fator, 1.0, 10.0))
        self._renderizar_imagens()

    def _on_drag_start(self, e) -> None:
        self._drag_origem = (e.x, e.y, self.pan_x, self.pan_y)

    def _on_drag_move(self, e) -> None:
        if not self._drag_origem:
            return
        ox, oy, px0, py0 = self._drag_origem
        cw = max(1, self.canvas_c1.winfo_width())
        ch = max(1, self.canvas_c1.winfo_height())
        dx = (e.x - ox) / (cw * max(self.zoom, 1.0))
        dy = (e.y - oy) / (ch * max(self.zoom, 1.0))
        self.pan_x = float(np.clip(px0 - dx, 0.0, 1.0))
        self.pan_y = float(np.clip(py0 - dy, 0.0, 1.0))
        self._renderizar_imagens()

    def _on_c4_press(self, e) -> None:
        if self.mapas[self.var_mapa.get()] == "slider":
            self._drag_slider = True
            self._atualizar_slider(e.x)
        else:
            self._on_drag_start(e)

    def _on_c4_motion(self, e) -> None:
        if self._drag_slider:
            self._atualizar_slider(e.x)
        else:
            self._on_drag_move(e)

    def _on_c4_release(self, _e) -> None:
        self._drag_slider = False
        self._drag_origem = None

    def _atualizar_slider(self, mx: int) -> None:
        bx0, _, bw, _ = self._c4_box
        self.split_slider = float(np.clip((mx - bx0) / max(1, bw), 0.02, 0.98))
        self._renderizar_col4()

    def _calcular_recorte_e_destino(self, dst_w: int, dst_h: int) -> Tuple[Tuple[int, int, int, int], Tuple[int, int, int, int]]:
        ih, iw = self.par_ativo.orig_rgb.shape[:2]
        if self.escala_1_1:
            cw_src = min(iw, dst_w)
            ch_src = min(ih, dst_h)
            cx = int(round(self.pan_x * iw))
            cy = int(round(self.pan_y * ih))
            sx0 = int(np.clip(cx - cw_src // 2, 0, max(0, iw - cw_src)))
            sy0 = int(np.clip(cy - ch_src // 2, 0, max(0, ih - ch_src)))
            sx1 = sx0 + cw_src
            sy1 = sy0 + ch_src
            dx0 = (dst_w - cw_src) // 2
            dy0 = (dst_h - ch_src) // 2
            return (sx0, sy0, sx1, sy1), (dx0, dy0, cw_src, ch_src)

        if self.zoom <= 1.001:
            sx0, sy0, sx1, sy1 = 0, 0, iw, ih
        else:
            cw_src = max(64, int(round(iw / self.zoom)))
            ch_src = max(64, int(round(ih / self.zoom)))
            cx = int(round(self.pan_x * iw))
            cy = int(round(self.pan_y * ih))
            sx0 = int(np.clip(cx - cw_src // 2, 0, iw - cw_src))
            sy0 = int(np.clip(cy - ch_src // 2, 0, ih - ch_src))
            sx1 = sx0 + cw_src
            sy1 = sy0 + ch_src

        rw = sx1 - sx0
        rh = sy1 - sy0
        esc = min(dst_w / float(rw), dst_h / float(rh))
        dw = max(1, int(round(rw * esc)))
        dh = max(1, int(round(rh * esc)))
        dx0 = (dst_w - dw) // 2
        dy0 = (dst_h - dh) // 2
        return (sx0, sy0, sx1, sy1), (dx0, dy0, dw, dh)

    def _desenhar_em_canvas(self, canvas: tk.Canvas, chave: str, img_full: np.ndarray) -> Tuple[int, int, int, int]:
        cw = canvas.winfo_width()
        ch = canvas.winfo_height()
        if cw < 24 or ch < 24:
            return 0, 0, 1, 1
        (sx0, sy0, sx1, sy1), (dx0, dy0, dw, dh) = self._calcular_recorte_e_destino(cw, ch)
        rec = img_full[sy0:sy1, sx0:sx1]
        if rec.shape[1] != dw or rec.shape[0] != dh:
            interp = cv2.INTER_AREA if dw < rec.shape[1] else cv2.INTER_CUBIC
            rec = cv2.resize(rec, (dw, dh), interpolation=interp)
        ph = _arr_para_photoimage(rec)
        self._photos[chave] = ph
        canvas.delete("all")
        canvas.create_image(dx0, dy0, anchor=tk.NW, image=ph)
        return dx0, dy0, dw, dh

    def _renderizar_col3(self) -> None:
        cw = self.canvas_alvo.winfo_width()
        ch = self.canvas_alvo.winfo_height()
        if cw < 24 or ch < 24:
            return
        crop, box = self._calcular_recorte_e_destino(cw, ch)
        self.alvo_crop_src = crop
        self.alvo_img_box = box
        self._desenhar_em_canvas(self.canvas_alvo, "c3", self.par_ativo.orig_rgb)

    def _renderizar_col4(self) -> None:
        cw = self.canvas_c4.winfo_width()
        ch = self.canvas_c4.winfo_height()
        if cw < 24 or ch < 24:
            return
        (sx0, sy0, sx1, sy1), (dx0, dy0, dw, dh) = self._calcular_recorte_e_destino(cw, ch)
        orig = self.par_ativo.orig_rgb[sy0:sy1, sx0:sx1]
        nv = self.par_ativo.nvidia_rgb[sy0:sy1, sx0:sx1]
        ov = self.overlay_capturado_full
        if ov is None or ov.shape[:2] != orig.shape[:2]:
            ov = orig
        mapa = gerar_mapa_visual(orig, nv, ov, self.mapas[self.var_mapa.get()], float(self.var_ganho.get()), self.split_slider)
        if mapa.shape[1] != dw or mapa.shape[0] != dh:
            interp = cv2.INTER_AREA if dw < mapa.shape[1] else cv2.INTER_CUBIC
            mapa = cv2.resize(mapa, (dw, dh), interpolation=interp)
        ph = _arr_para_photoimage(mapa)
        self._photos["c4"] = ph
        self._c4_box = (dx0, dy0, dw, dh)
        self.canvas_c4.delete("all")
        self.canvas_c4.create_image(dx0, dy0, anchor=tk.NW, image=ph)

    def _renderizar_imagens(self) -> None:
        self._desenhar_em_canvas(self.canvas_c1, "c1", self.par_ativo.orig_rgb)
        self._desenhar_em_canvas(self.canvas_c2, "c2", self.par_ativo.nvidia_rgb)
        self._renderizar_col3()
        self._renderizar_col4()

    def _capturar_overlay_ao_vivo(self) -> None:
        cap, aviso = capturar_cliente_hwnd(self.hwnd_alvo)
        self.ultimo_aviso_obstrucao = aviso
        if cap is None:
            return
        dx0, dy0, dw, dh = self.alvo_img_box
        ch_cap, cw_cap = cap.shape[:2]
        if dx0 + dw > cw_cap or dy0 + dh > ch_cap or dw < 16 or dh < 16:
            return
        regiao = np.ascontiguousarray(cap[dy0 : dy0 + dh, dx0 : dx0 + dw])
        sx0, sy0, sx1, sy1 = self.alvo_crop_src
        src_w, src_h = sx1 - sx0, sy1 - sy0
        if regiao.shape[1] != src_w or regiao.shape[0] != src_h:
            regiao = cv2.resize(regiao, (src_w, src_h), interpolation=cv2.INTER_CUBIC)
        self.overlay_capturado_full = regiao

    def _caminho_config_escolhido(self) -> Path:
        sel = self.var_cfg.get()
        if sel == "Padrão NVIDIA 4K 2X":
            return CFG_PADRAO_NVIDIA_4K_2X
        if sel.startswith("perfil:"):
            return PASTA_BIN / "perfis" / f"{sel.split(':', 1)[1]}.json"
        return PASTA_BIN / "config.json"

    def _alternar_overlay_ao_vivo(self) -> None:
        if self.proc_overlay is not None and self.proc_overlay.poll() is None:
            self.proc_overlay.terminate()
            self.proc_overlay = None
            self.btn_overlay.configure(text="▶ Ligar Overlay Ao Vivo (Padrão NVIDIA 4K 2X)")
            self.var_status.set("DLSS5Overlay encerrado.")
            return
        if not EXE_OVERLAY.exists():
            self.var_status.set(f"Não encontrado: {EXE_OVERLAY}")
            return
        self._sincronizar_slot_alvo()
        cfg_arq = self._caminho_config_escolhido()
        cmd = [
            str(EXE_OVERLAY),
            "--alvo",
            "Comparador 2X - Alvo Overlay",
            "--config",
            str(cfg_arq),
            "--ignora-foco",
            "--teclas-teste",
        ]
        try:
            self.proc_overlay = subprocess.Popen(cmd, cwd=str(PASTA_BIN))
            self.btn_overlay.configure(text="■ Parar Overlay Ao Vivo")
            self.var_status.set(f"Iniciando DLSS5Overlay ao vivo na Coluna 3 ({cfg_arq.name})...")
        except Exception as exc:
            self.var_status.set(f"Erro ao iniciar DLSS5Overlay: {exc}")

    def _atualizar_hud_osd(self, m: Dict, lat_ms: float) -> None:
        g = m["geral"]
        vd = m["vetor_delta"]
        bb = m["blackbox_abc"]
        lz = m["luz"]
        sb = m["sombras"]
        rf = m["realces_e_reflexos"]
        cr = m["cor"]
        dt = m["detalhes"]
        dr, dg, db = cr["desvio_rgb_255"]
        st = "OVERLAY ATIVO" if m["overlay_ativo"] else "AGUARDANDO OVERLAY"

        self.txt_osd_esq.configure(state=tk.NORMAL)
        self.txt_osd_esq.delete("1.0", tk.END)
        self.txt_osd_esq.insert(tk.END, f"VETOR Δ = g(B, C)  [{st}]\n", "hdr" if m["overlay_ativo"] else "warn")
        self.txt_osd_esq.insert(
            tk.END, f"  pele/tons : {vd['pele_microcontraste']:+.3f} microcontr.  {vd['pele_subsurface']:+.3f} subsurface\n"
        )
        self.txt_osd_esq.insert(
            tk.END, f"  fios/det. : {vd['fios_finos']:+.3f} fios finos   {vd['nitidez_bordas']:+.3f} bordas  {vd['ruido_residual']:+.3f} ruido\n"
        )
        self.txt_osd_esq.insert(
            tk.END, f"  luz/refl. : {vd['luz_global']:+.3f} luz global   {vd['brilho_especular']:+.3f} espec.  {vd['sombras']:+.3f} sombras\n"
        )
        self.txt_osd_esq.insert(
            tk.END, f"  cor/croma : {vd['cor_saturacao']:+.3f} saturacao    RGB({dr:+.1f}, {dg:+.1f}, {db:+.1f})\n"
        )
        self.txt_osd_esq.insert(
            tk.END, f"  L*(C-B)   : Luz={lz['delta_L_overlay_menos_nvidia']:+.2f} | Somb={sb['delta_L']:+.2f} | Top3%={rf['delta_top3_reflexo']:+.2f}",
            "dim",
        )
        self.txt_osd_esq.configure(state=tk.DISABLED)

        self.txt_osd_dir.configure(state=tk.NORMAL)
        self.txt_osd_dir.delete("1.0", tk.END)
        self.txt_osd_dir.insert(
            tk.END, f"A→B (NVIDIA) vs A→C (Overlay) | Alvo {self.alvo_img_box[2]}x{self.alvo_img_box[3]} | {lat_ms:.0f}ms\n", "sub"
        )
        self.txt_osd_dir.insert(
            tk.END, f"  Lost(A→B): {bb['lost_A_para_B_pct']:5.1f}%  |  Recovered(C): {bb['recovered_B_para_C_pct']:5.1f}%\n"
        )
        self.txt_osd_dir.insert(
            tk.END,
            f"  Aligned  : {bb['aligned_B_inter_C_pct']:5.1f}%  |  Invented(C) : {bb['invented_em_C_pct']:5.1f}%\n",
            "warn" if bb["invented_em_C_pct"] > 50.0 else "hdr",
        )
        self.txt_osd_dir.insert(
            tk.END, f"  PSNR C/B : {g['psnr_overlay_vs_nvidia_db']:5.2f} dB (OFF:{g['psnr_original_vs_nvidia_db']:5.2f}) | ΔE: {g['deltaE_overlay_vs_nvidia']:5.2f}\n"
        )
        self.txt_osd_dir.insert(
            tk.END, f"  Corr/Gan : {g['corr_edicao']:5.3f} / {g['ganho_edicao']:5.3f}x  |  Fino Ov/Nv: {dt['razao_fino_ov_nv']:.3f}x\n"
        )
        self.txt_osd_dir.insert(tk.END, f"  Cena     : {self.cena_atual}", "dim")
        self.txt_osd_dir.configure(state=tk.DISABLED)

        aviso = f"  |  ⚠ Coberto por '{self.ultimo_aviso_obstrucao}'" if self.ultimo_aviso_obstrucao else ""
        self.var_status.set(
            f"{st} | Col3 {self.alvo_img_box[2]}x{self.alvo_img_box[3]} | PSNR {g['psnr_overlay_vs_nvidia_db']:.2f} dB | "
            f"ΔE {g['deltaE_overlay_vs_nvidia']:.2f} | Corr {g['corr_edicao']:.3f} | Aligned {bb['aligned_B_inter_C_pct']:.1f}% | Invented {bb['invented_em_C_pct']:.1f}%{aviso}"
        )

    def _gravar_stream(self, m: Dict, ctx: str, lat_ms: float) -> None:
        payload = {"timestamp": time.strftime("%Y-%m-%d %H:%M:%S"), "contexto": ctx, "latencia_ms": round(lat_ms, 1), **m}
        mon = PASTA_ATUAL / "osd_monitor.json"
        tmp = PASTA_ATUAL / "osd_monitor.json.tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(payload, f, ensure_ascii=False, indent=2)
        os.replace(tmp, mon)
        if m["overlay_ativo"]:
            salvar_relatorio_atomico(str(PASTA_ATUAL), "ultimo_relatorio", m, ctx)
            hist = PASTA_ATUAL / "osd_historico.jsonl"
            with open(hist, "a", encoding="utf-8") as f:
                f.write(
                    json.dumps(
                        {"t": payload["timestamp"], "ctx": ctx, "delta": m["vetor_delta"], "abc": m["blackbox_abc"], "geral": m["geral"]},
                        ensure_ascii=False,
                    )
                    + "\n"
                )

    def _agendar_loop(self) -> None:
        try:
            self._capturar_overlay_ao_vivo()
            self._renderizar_col4()

            if not self._calculando_metricas:
                sx0, sy0, sx1, sy1 = self.alvo_crop_src
                orig = self.par_ativo.orig_rgb[sy0:sy1, sx0:sx1]
                nv = self.par_ativo.nvidia_rgb[sy0:sy1, sx0:sx1]
                mask = self.par_ativo.mascara[sy0:sy1, sx0:sx1]
                ov = self.overlay_capturado_full
                if ov is None or ov.shape[:2] != orig.shape[:2]:
                    ov = orig
                ctx = f"{self.cena_atual} | Ao Vivo ({self.alvo_img_box[2]}x{self.alvo_img_box[3]})"
                self._calculando_metricas = True

                def worker() -> None:
                    try:
                        t0 = time.perf_counter()
                        m = calcular_metricas(orig, nv, ov, mask, max_lado_analise=720)
                        lat = (time.perf_counter() - t0) * 1000.0
                        agora = time.time()
                        salvou = False
                        if agora - self.ultimo_salvamento >= 1.0:
                            self._gravar_stream(m, ctx, lat)
                            salvou = True

                        def aplica() -> None:
                            if self._fechando:
                                return
                            if salvou:
                                self.ultimo_salvamento = agora
                            self.ultima_latencia_ms = lat
                            self._atualizar_hud_osd(m, lat)
                            self._calculando_metricas = False

                        if not self._fechando:
                            try:
                                self.root.after(0, aplica)
                            except RuntimeError:
                                pass
                    except Exception:
                        if not self._fechando:
                            try:
                                self.root.after(0, lambda: setattr(self, "_calculando_metricas", False))
                            except RuntimeError:
                                pass

                threading.Thread(target=worker, daemon=True).start()
        except Exception as exc:
            self.var_status.set(f"Erro loop: {exc}")
        if not self._fechando:
            self.root.after(180, self._agendar_loop)

    def _pulso_wgc(self) -> None:
        if self._fechando:
            return
        try:
            self._pulso_tick = getattr(self, "_pulso_tick", 0) ^ 1
            cor = "#000001" if self._pulso_tick else "#000000"
            if getattr(self, "_pulso_id", None) is None:
                self._pulso_id = self.canvas_alvo.create_rectangle(0, 0, 1, 1, fill=cor, outline="")
            else:
                self.canvas_alvo.itemconfigure(self._pulso_id, fill=cor)
        except Exception:
            pass
        if not self._fechando:
            self.root.after(16, self._pulso_wgc)

    def _ao_fechar(self) -> None:
        self._fechando = True
        if self.proc_overlay is not None and self.proc_overlay.poll() is None:
            try:
                self.proc_overlay.terminate()
            except Exception:
                pass
        self.root.destroy()

    def executar(self) -> None:
        self.root.after(32, self._pulso_wgc)
        self.root.mainloop()


if __name__ == "__main__":
    ComparadorTempoRealApp().executar()
