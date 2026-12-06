"""Captura em tempo real da área renderizada pelo DLSS5Overlay via Win32/GDI."""

from __future__ import annotations

import ctypes
from ctypes import wintypes
from typing import Optional, Tuple

import numpy as np

user32 = ctypes.windll.user32
gdi32 = ctypes.windll.gdi32
dwmapi = ctypes.windll.dwmapi

SRCCOPY = 0x00CC0020
BI_RGB = 0
DIB_RGB_COLORS = 0
GA_ROOT = 2

GWL_STYLE = -16
GWL_EXSTYLE = -20
GWLP_HWNDPARENT = -8

WS_POPUP = 0x80000000
WS_CAPTION = 0x00C00000
WS_THICKFRAME = 0x00040000
WS_MINIMIZEBOX = 0x00020000
WS_MAXIMIZEBOX = 0x00010000
WS_SYSMENU = 0x00080000
WS_VISIBLE = 0x10000000
WS_EX_TRANSPARENT = 0x00000020
WS_EX_TOOLWINDOW = 0x00000080

SWP_NOSIZE = 0x0001
SWP_NOMOVE = 0x0002
SWP_NOZORDER = 0x0004
SWP_NOACTIVATE = 0x0010
SWP_FRAMECHANGED = 0x0020

SPI_GETWORKAREA = 0x0030
DWMWA_CLOAKED = 14


class BITMAPINFOHEADER(ctypes.Structure):
    _fields_ = [
        ("biSize", wintypes.DWORD),
        ("biWidth", wintypes.LONG),
        ("biHeight", wintypes.LONG),
        ("biPlanes", wintypes.WORD),
        ("biBitCount", wintypes.WORD),
        ("biCompression", wintypes.DWORD),
        ("biSizeImage", wintypes.DWORD),
        ("biXPelsPerMeter", wintypes.LONG),
        ("biYPelsPerMeter", wintypes.LONG),
        ("biClrUsed", wintypes.DWORD),
        ("biClrImportant", wintypes.DWORD),
    ]


class BITMAPINFO(ctypes.Structure):
    _fields_ = [
        ("bmiHeader", BITMAPINFOHEADER),
        ("bmiColors", wintypes.DWORD * 3),
    ]


# Tipagem explícita de ponteiros/handles 64 bits (evita truncamento em Python x64)
user32.GetDC.argtypes = [wintypes.HWND]
user32.GetDC.restype = wintypes.HDC
user32.ReleaseDC.argtypes = [wintypes.HWND, wintypes.HDC]
user32.ReleaseDC.restype = ctypes.c_int
user32.GetAncestor.argtypes = [wintypes.HWND, wintypes.UINT]
user32.GetAncestor.restype = wintypes.HWND
user32.IsWindow.argtypes = [wintypes.HWND]
user32.IsWindow.restype = wintypes.BOOL
user32.IsIconic.argtypes = [wintypes.HWND]
user32.IsIconic.restype = wintypes.BOOL
user32.IsWindowVisible.argtypes = [wintypes.HWND]
user32.IsWindowVisible.restype = wintypes.BOOL
user32.GetClientRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
user32.GetClientRect.restype = wintypes.BOOL
user32.GetWindowRect.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.RECT)]
user32.GetWindowRect.restype = wintypes.BOOL
user32.ClientToScreen.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.POINT)]
user32.ClientToScreen.restype = wintypes.BOOL
user32.GetWindowLongW.argtypes = [wintypes.HWND, ctypes.c_int]
user32.GetWindowLongW.restype = wintypes.LONG
user32.SetWindowLongW.argtypes = [wintypes.HWND, ctypes.c_int, wintypes.LONG]
user32.SetWindowLongW.restype = wintypes.LONG
user32.SetWindowPos.argtypes = [wintypes.HWND, wintypes.HWND, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, wintypes.UINT]
user32.SetWindowPos.restype = wintypes.BOOL
user32.GetClassNameW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
user32.GetClassNameW.restype = ctypes.c_int
user32.GetWindowTextW.argtypes = [wintypes.HWND, wintypes.LPWSTR, ctypes.c_int]
user32.GetWindowTextW.restype = ctypes.c_int
if hasattr(user32, "SetWindowLongPtrW"):
    user32.SetWindowLongPtrW.argtypes = [wintypes.HWND, ctypes.c_int, ctypes.c_ssize_t]
    user32.SetWindowLongPtrW.restype = ctypes.c_ssize_t

gdi32.CreateCompatibleDC.argtypes = [wintypes.HDC]
gdi32.CreateCompatibleDC.restype = wintypes.HDC
gdi32.DeleteDC.argtypes = [wintypes.HDC]
gdi32.DeleteDC.restype = wintypes.BOOL
gdi32.CreateDIBSection.argtypes = [
    wintypes.HDC,
    ctypes.POINTER(BITMAPINFO),
    wintypes.UINT,
    ctypes.POINTER(ctypes.c_void_p),
    wintypes.HANDLE,
    wintypes.DWORD,
]
gdi32.CreateDIBSection.restype = wintypes.HBITMAP
gdi32.SelectObject.argtypes = [wintypes.HDC, wintypes.HGDIOBJ]
gdi32.SelectObject.restype = wintypes.HGDIOBJ
gdi32.DeleteObject.argtypes = [wintypes.HGDIOBJ]
gdi32.DeleteObject.restype = wintypes.BOOL
gdi32.BitBlt.argtypes = [
    wintypes.HDC,
    ctypes.c_int,
    ctypes.c_int,
    ctypes.c_int,
    ctypes.c_int,
    wintypes.HDC,
    ctypes.c_int,
    ctypes.c_int,
    wintypes.DWORD,
]
gdi32.BitBlt.restype = wintypes.BOOL

dwmapi.DwmGetWindowAttribute.argtypes = [wintypes.HWND, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD]
dwmapi.DwmGetWindowAttribute.restype = ctypes.c_long


def ativar_dpi_aware() -> None:
    """Ativa Per-Monitor V2 para obter pixels físicos reais (3840x2160)."""
    try:
        user32.SetProcessDpiAwarenessContext.argtypes = [ctypes.c_void_p]
        user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))
    except Exception:
        try:
            user32.SetProcessDPIAware()
        except Exception:
            pass


def obter_hwnd_topo(widget) -> int:
    """Retorna o HWND top-level real de um widget/janela Tk (não o filho interno)."""
    wid = int(widget.winfo_id())
    raiz = int(user32.GetAncestor(wid, GA_ROOT) or 0)
    return raiz if raiz else wid


def obter_resolucao_tela() -> Tuple[int, int]:
    """Retorna largura e altura físicas da tela primária."""
    return int(user32.GetSystemMetrics(0)), int(user32.GetSystemMetrics(1))


def obter_area_trabalho() -> Tuple[int, int, int, int]:
    """Retorna (left, top, right, bottom) da área útil do monitor principal."""
    r = wintypes.RECT()
    if user32.SystemParametersInfoW(SPI_GETWORKAREA, 0, ctypes.byref(r), 0):
        return int(r.left), int(r.top), int(r.right), int(r.bottom)
    w, h = obter_resolucao_tela()
    return 0, 0, w, h


def retangulo_cliente_tela(hwnd: int) -> Optional[Tuple[int, int, int, int]]:
    """Retorna (x0, y0, largura, altura) físicos da área cliente de hwnd."""
    if not hwnd or not user32.IsWindow(hwnd) or user32.IsIconic(hwnd) or not user32.IsWindowVisible(hwnd):
        return None
    cli = wintypes.RECT()
    if not user32.GetClientRect(hwnd, ctypes.byref(cli)):
        return None
    pt = wintypes.POINT(0, 0)
    if not user32.ClientToScreen(hwnd, ctypes.byref(pt)):
        return None
    w = int(cli.right - cli.left)
    h = int(cli.bottom - cli.top)
    if w < 16 or h < 16:
        return None
    return int(pt.x), int(pt.y), w, h


def detectar_janela_cobrindo(hwnd_alvo: int, rect: Tuple[int, int, int, int]) -> str:
    """Verifica se alguma janela opaca (como o painel) está cobrindo a janela alvo."""
    x0, y0, w, h = rect
    x1, y1 = x0 + w, y0 + h
    achou = []

    ENUMPROC = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    def cb(hw: int, _lp: int) -> bool:
        if hw == hwnd_alvo:
            return False  # Chegamos no alvo na Z-order; abaixo dele não importa
        if not user32.IsWindowVisible(hw) or user32.IsIconic(hw):
            return True
        cloaked = wintypes.DWORD(0)
        dwmapi.DwmGetWindowAttribute(hw, DWMWA_CLOAKED, ctypes.byref(cloaked), ctypes.sizeof(cloaked))
        if cloaked.value:
            return True
        ex = user32.GetWindowLongW(hw, GWL_EXSTYLE)
        if ex & WS_EX_TRANSPARENT:
            return True  # O próprio overlay do DLSS5 é transparente a cliques
        cls_buf = ctypes.create_unicode_buffer(128)
        user32.GetClassNameW(hw, cls_buf, 128)
        if cls_buf.value in ("DLSS5Overlay", "SysShadow", "Windows.UI.Core.CoreWindow"):
            return True
        wr = wintypes.RECT()
        if not user32.GetWindowRect(hw, ctypes.byref(wr)):
            return True
        ix0 = max(x0, wr.left)
        iy0 = max(y0, wr.top)
        ix1 = min(x1, wr.right)
        iy1 = min(y1, wr.bottom)
        if ix1 - ix0 > 24 and iy1 - iy0 > 24:
            tit = ctypes.create_unicode_buffer(128)
            user32.GetWindowTextW(hw, tit, 128)
            if tit.value:
                achou.append(tit.value)
                return False
        return True

    user32.EnumWindows(ENUMPROC(cb), 0)
    return achou[0] if achou else ""


def capturar_regiao_tela(x: int, y: int, w: int, h: int) -> Optional[np.ndarray]:
    """Captura região (x, y, w, h) da tela composta pelo DWM em RGB uint8."""
    if w <= 0 or h <= 0:
        return None
    hdc_tela = user32.GetDC(0)
    if not hdc_tela:
        return None
    hdc_mem = gdi32.CreateCompatibleDC(hdc_tela)
    if not hdc_mem:
        user32.ReleaseDC(0, hdc_tela)
        return None
    bmi = BITMAPINFO()
    bmi.bmiHeader.biSize = ctypes.sizeof(BITMAPINFOHEADER)
    bmi.bmiHeader.biWidth = w
    bmi.bmiHeader.biHeight = -h  # top-down
    bmi.bmiHeader.biPlanes = 1
    bmi.bmiHeader.biBitCount = 32
    bmi.bmiHeader.biCompression = BI_RGB
    bits = ctypes.c_void_p()
    hbmp = gdi32.CreateDIBSection(hdc_mem, ctypes.byref(bmi), DIB_RGB_COLORS, ctypes.byref(bits), None, 0)
    if not hbmp or not bits.value:
        if hbmp:
            gdi32.DeleteObject(hbmp)
        gdi32.DeleteDC(hdc_mem)
        user32.ReleaseDC(0, hdc_tela)
        return None
    antigo = gdi32.SelectObject(hdc_mem, hbmp)
    ok = gdi32.BitBlt(hdc_mem, 0, 0, w, h, hdc_tela, x, y, SRCCOPY)
    arr = None
    if ok:
        buf = (ctypes.c_ubyte * (w * h * 4)).from_address(bits.value)
        bgra = np.frombuffer(buf, dtype=np.uint8).reshape((h, w, 4))
        arr = np.ascontiguousarray(bgra[:, :, 2::-1])
    gdi32.SelectObject(hdc_mem, antigo)
    gdi32.DeleteObject(hbmp)
    gdi32.DeleteDC(hdc_mem)
    user32.ReleaseDC(0, hdc_tela)
    return arr


def capturar_cliente_hwnd(hwnd: int) -> Tuple[Optional[np.ndarray], str]:
    """Captura a área cliente de hwnd na tela composta (incluindo DLSS5Overlay por cima)."""
    rect = retangulo_cliente_tela(hwnd)
    if rect is None:
        return None, "Janela alvo minimizada ou fechada"
    obstruida_por = detectar_janela_cobrindo(hwnd, rect)
    img = capturar_regiao_tela(*rect)
    if img is None:
        return None, "Falha no BitBlt de captura"
    return img, obstruida_por


def preparar_janela_alvo(hwnd: int, sem_borda: bool) -> None:
    """Garante ausência de GW_OWNER e WS_EX_TOOLWINDOW para aparecer no DLSS 5, com ou sem borda."""
    if not hwnd or not user32.IsWindow(hwnd):
        return
    if hasattr(user32, "SetWindowLongPtrW"):
        user32.SetWindowLongPtrW(hwnd, GWLP_HWNDPARENT, 0)
    else:
        user32.SetWindowLongW(hwnd, GWLP_HWNDPARENT, 0)
    ex = user32.GetWindowLongW(hwnd, GWL_EXSTYLE)
    if ex & WS_EX_TOOLWINDOW:
        user32.SetWindowLongW(hwnd, GWL_EXSTYLE, ex & ~WS_EX_TOOLWINDOW)

    estilo = user32.GetWindowLongW(hwnd, GWL_STYLE)
    estilo_decor = WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU
    if sem_borda:
        novo = (estilo & ~estilo_decor) | WS_POPUP | WS_VISIBLE
    else:
        novo = (estilo & ~WS_POPUP) | estilo_decor | WS_VISIBLE
    if novo != estilo:
        user32.SetWindowLongW(hwnd, GWL_STYLE, novo)
        user32.SetWindowPos(hwnd, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED)


def posicionar_acoplada(hwnd_alvo: int, x: int, y: int, w: int, h: int, mostrar: bool = True) -> None:
    """Posiciona a janela alvo exatamente sobre o slot da Coluna 3 sem ativar/roubar foco."""
    if not hwnd_alvo or not user32.IsWindow(hwnd_alvo):
        return
    flags = SWP_NOACTIVATE | (0x0040 if mostrar else 0x0080)  # SWP_SHOWWINDOW : SWP_HIDEWINDOW
    user32.SetWindowPos(hwnd_alvo, 0, int(x), int(y), max(32, int(w)), max(32, int(h)), flags)
