#include "Overlay.h"
#include <atomic>

namespace ov {

// estado Painel da maquina de entrada: o overlay em tela cheia segura os cliques fora do painel (o jogo nao os ve)
static std::atomic<bool> g_captura{false}, g_cliqueFora{false};

static LRESULT CALLBACK ProcOverlay(HWND h, UINT m, WPARAM w, LPARAM l)
{
    switch (m)
    {
    case WM_NCHITTEST:
        return g_captura ? HTCLIENT : HTTRANSPARENT;
    case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_XBUTTONDOWN:
        g_cliqueFora = true;
        return 0;
    case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: case WM_XBUTTONUP: case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
        return 0;
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, IDC_ARROW));
        return TRUE;
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return 1;
    default:
        return DefWindowProcW(h, m, w, l);
    }
}

bool Overlay::Cria(Gpu& g, HINSTANCE inst)
{
    gpu = &g;
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = ProcOverlay;
    wc.hInstance = inst;
    wc.lpszClassName = L"DLSS5OverlayJanela";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);
    // estado Jogo: WS_EX_LAYERED + WS_EX_TRANSPARENT, o mouse atravessa para a janela de outro processo (o jogo). So o TRANSPARENT (ou
    // HTTRANSPARENT) vale apenas entre janelas da mesma thread: sem o LAYERED a janela em tela cheia engolia o mouse do jogo.
    // NOREDIRECTIONBITMAP: so o conteudo do DirectComposition
    hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TRANSPARENT |
                               WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                           wc.lpszClassName, L"DLSS5 Overlay", WS_POPUP, 0, 0, 64, 64, nullptr, nullptr, inst, nullptr);
    if (!hwnd)
    {
        Log("overlay", Fmt("CreateWindowEx falhou: %lu", GetLastError()));
        return false;
    }
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);
    Ck(DCompositionCreateDevice(nullptr, IID_PPV_ARGS(&dcomp)), "DCompositionCreateDevice");
    Ck(dcomp->CreateTargetForHwnd(hwnd, TRUE, &alvo), "CreateTargetForHwnd");
    Ck(dcomp->CreateVisual(&visual), "CreateVisual");
    Ck(alvo->SetRoot(visual.Get()), "SetRoot");
    return true;
}

void Overlay::OcultaDeGravacoes(bool sim)
{
    if (hwnd)
        SetWindowDisplayAffinity(hwnd, sim ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE);
}

void Overlay::Destroi()
{
    if (gpu)
        gpu->Espera();
    for (auto& b : buffers)
        b.Reset();
    visual.Reset();
    alvo.Reset();
    dcomp.Reset();
    sc.Reset();
    if (hwnd)
        DestroyWindow(hwnd);
    hwnd = nullptr;
}

void Overlay::CriaSwapchain(UINT w_, UINT h_, DXGI_FORMAT f)
{
    gpu->Espera();
    for (auto& b : buffers)
        b.Reset();
    if (sc)
    {
        Ck(sc->ResizeBuffers(2, w_, h_, f, 0), "ResizeBuffers");
    }
    else
    {
        DXGI_SWAP_CHAIN_DESC1 d{};
        d.Width = w_;
        d.Height = h_;
        d.Format = f;
        d.SampleDesc.Count = 1;
        d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        d.BufferCount = 2;
        d.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
        d.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
        d.Scaling = DXGI_SCALING_STRETCH;
        ComPtr<IDXGISwapChain1> s1;
        Ck(gpu->fabrica->CreateSwapChainForComposition(gpu->fila.Get(), &d, nullptr, &s1),
           "CreateSwapChainForComposition");
        Ck(s1.As(&sc), "IDXGISwapChain3");
        Ck(visual->SetContent(sc.Get()), "SetContent");
        Ck(dcomp->Commit(), "Commit");
    }
    // HDR: scRGB linear (1,0 = 80 nits); SDR: sRGB
    sc->SetColorSpace1(f == DXGI_FORMAT_R16G16B16A16_FLOAT ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709
                                                           : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    for (UINT i = 0; i < 2; ++i)
        Ck(sc->GetBuffer(i, IID_PPV_ARGS(&buffers[i])), "GetBuffer");
    w = w_;
    h = h_;
    fmt = f;
    Log("overlay", Fmt("swapchain %ux%u %s", w, h, f == DXGI_FORMAT_R16G16B16A16_FLOAT ? "HDR FP16" : "SDR"));
}

void Overlay::Posiciona(const RECT& r, bool hdr, UINT bw, UINT bh)
{
    const UINT nw = UINT(r.right - r.left), nh = UINT(r.bottom - r.top);
    const UINT sw = bw ? bw : nw, sh = bh ? bh : nh;
    const DXGI_FORMAT f = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
    if (sw != w || sh != h || f != fmt || !sc)
        CriaSwapchain(sw, sh, f);
    const float ex = float(nw) / float(sw), ey = float(nh) / float(sh);
    if (ex != escX || ey != escY)
    {
        D2D_MATRIX_3X2_F m{};
        m._11 = ex;
        m._22 = ey;
        visual->SetTransform(m);
        dcomp->Commit();
        escX = ex;
        escY = ey;
    }
    if (memcmp(&r, &ultimo, sizeof r) != 0)
    {
        SetWindowPos(hwnd, HWND_TOPMOST, r.left, r.top, int(nw), int(nh), SWP_NOACTIVATE | SWP_NOOWNERZORDER);
        ultimo = r;
    }
}

void Overlay::Ordena(HWND acima)
{
    if (!visivel)
        return;
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
    if (acima && IsWindowVisible(acima))
        SetWindowPos(acima, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
}

void Overlay::Mostra(bool sim)
{
    if (sim == visivel)
        return;
    ShowWindow(hwnd, sim ? SW_SHOWNOACTIVATE : SW_HIDE);
    visivel = sim;
}

ID3D12Resource* Overlay::Buffer() { return sc ? buffers[sc->GetCurrentBackBufferIndex()].Get() : nullptr; }

void Overlay::Apresenta()
{
    if (sc)
        sc->Present(0, 0);
}

} // namespace ov

namespace ov {

void Overlay::CapturaEntrada(bool sim)
{
    if (!hwnd || sim == g_captura.load())
        return;
    g_captura = sim;
    // so com o TRANSPARENT fora o Windows testa o clique nesta janela (e o WM_NCHITTEST decide)
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    ex = sim ? (ex & ~LONG_PTR(WS_EX_TRANSPARENT)) : (ex | WS_EX_TRANSPARENT);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    if (!sim)
        g_cliqueFora = false;
}

bool Overlay::PegaCliqueFora() { return g_cliqueFora.exchange(false); }

} // namespace ov
