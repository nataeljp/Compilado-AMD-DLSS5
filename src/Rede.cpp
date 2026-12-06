#include "Rede.h"
#include <algorithm>
#include <filesystem>
#include <set>

namespace ov {

bool Rede::Erro(int32_t s, const char* onde)
{
    if (s == LMXXF_NR_OK)
        return false;
    Log("rede", Fmt("%s: status %d: %s", onde, s, UltimoErro().c_str()));
    return true;
}

std::string Rede::UltimoErro()
{
    char b[2048] = {};
    if (api.GetLastError)
        api.GetLastError(b, sizeof b);
    return b;
}

std::string Rede::Status()
{
    char b[2048] = {};
    if (slots[colIdx].ctx && api.GetStatus)
        api.GetStatus(slots[colIdx].ctx, b, sizeof b);
    else if (slots[0].ctx && api.GetStatus)
        api.GetStatus(slots[0].ctx, b, sizeof b);
    return b;
}

// Pasta de assets da rede pequena: hardlinks dos assets da grande (copia se o hardlink falhar), menos os pesos que a
// pequena troca (runtime\pequena, com o network-layout.txt: blocos ausentes e deslocamentos). Refeita so quando o
// conteudo de runtime\pequena muda (nome, tamanho e data de cada arquivo: pesos trocados sem mexer no layout tambem).
static bool MontaAssetsPequena(const std::wstring& pasta, std::wstring& saida)
{
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path base = fs::path(pasta) / L"native-game-tiled-assets", peq = fs::path(pasta) / L"pequena",
                   dst = fs::path(pasta) / L"native-game-tiled-assets-pequena";
    if (!fs::exists(peq / L"network-layout.txt") || !fs::exists(base))
        return false;
    saida = dst.wstring();
    const auto marca = dst / L"montagem.txt";
    std::vector<std::string> linhas;
    for (auto& e : fs::directory_iterator(peq, ec))
        if (e.is_regular_file())
            linhas.push_back(Fmt("%s %llu %lld\n", Utf8(e.path().filename().wstring()).c_str(),
                                 (unsigned long long)e.file_size(ec),
                                 (long long)e.last_write_time(ec).time_since_epoch().count()));
    std::sort(linhas.begin(), linhas.end());
    std::string assinatura;
    for (const auto& l : linhas)
        assinatura += l;
    {
        std::string atual;
        if (FILE* f = _wfopen(marca.c_str(), L"rb"))
        {
            char b[4096];
            for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;)
                atual.append(b, n);
            fclose(f);
        }
        if (atual == assinatura && fs::exists(dst / L"network-layout.txt"))
            return true;
    }
    fs::remove_all(dst, ec);
    fs::create_directories(dst, ec);
    std::set<std::wstring> proprios; // nomes (sem .f16/.f32) que a pequena traz: o da grande nao entra em nenhuma extensao
    for (auto& e : fs::directory_iterator(peq, ec))
        if (e.is_regular_file())
            proprios.insert(e.path().stem().wstring());
    for (auto it = fs::recursive_directory_iterator(base, ec); it != fs::recursive_directory_iterator(); it.increment(ec))
    {
        const auto rel = fs::relative(it->path(), base, ec);
        const auto alvo = dst / rel;
        if (it->is_directory())
        {
            fs::create_directories(alvo, ec);
            continue;
        }
        const auto ext = it->path().extension().wstring();
        if (rel.parent_path().empty() && (ext == L".f16" || ext == L".f32") && proprios.count(it->path().stem().wstring()))
            continue;
        fs::create_hard_link(it->path(), alvo, ec);
        if (ec)
        {
            ec.clear();
            fs::copy_file(it->path(), alvo, fs::copy_options::none, ec); // nunca por cima: o que ficou pode ser um hardlink
        }
    }
    // remove antes de copiar: se o destino for um hardlink da grande, sobrescrever alteraria a grande tambem
    for (auto& e : fs::directory_iterator(peq, ec))
        if (e.is_regular_file())
        {
            fs::remove(dst / e.path().filename(), ec);
            if (fs::exists(dst / e.path().filename()))
            {
                Log("rede", "nao troquei " + Utf8(e.path().filename().wstring()) + " na rede pequena (arquivo preso por outro overlay?)");
                return false; // copiar por cima alteraria a rede grande, se ele for um hardlink dela
            }
            fs::copy_file(e.path(), dst / e.path().filename(), fs::copy_options::none, ec);
        }
    if (FILE* f = _wfopen(marca.c_str(), L"wb"))
    {
        fwrite(assinatura.data(), 1, assinatura.size(), f);
        fclose(f);
    }
    Log("rede", "assets da rede pequena montados: " + Utf8(saida));
    return fs::exists(dst / L"network-layout.txt");
}

bool Rede::Inicia(Gpu& g, const std::wstring& pasta, bool pequena)
{
    // tamanho livre da rede (ate 3840x2176 de superficie): o tamanho que o overlay entrega e o que a rede roda
    SetEnvironmentVariableW(L"DLSS5_NETWORK_FREE_RES", L"1");
    // usa modulos -fast.hsaco (C32/C64/Deep/ViT) quando nao houver override explicito no ambiente
    if (!GetEnvironmentVariableW(L"DLSS5_FAST_NUMERIC", nullptr, 0))
        SetEnvironmentVariableW(L"DLSS5_FAST_NUMERIC", L"1");
    // o cache de recursos do HIP segura a memoria da rede que ja saiu: em 1080p depois de 2160p, 3271 MB contra 2347 MB sem ele, no
    // mesmo tempo de rede (28 ms). Lido quando o HIP carrega
    SetEnvironmentVariableW(L"GPU_RESOURCE_CACHE_SIZE", L"0");
    SetEnvironmentVariableW(L"GPU_MAX_RESOURCE_CACHE_SIZE", L"0");
    // a pasta do runtime na busca de DLLs so enquanto ele carrega (a busca e do processo inteiro); uma referencia so: a
    // troca de rede passa aqui de novo com a DLL ja carregada
    SetDllDirectoryW(pasta.c_str());
    struct Restaura
    {
        ~Restaura() { SetDllDirectoryW(nullptr); }
    } restaura;
    if (!mod)
        mod = LoadLibraryW((pasta + L"\\LmxxfNrRuntime.dll").c_str());
    if (!mod)
    {
        Log("rede", Fmt("LoadLibrary(LmxxfNrRuntime.dll) falhou: %lu", GetLastError()));
        return false;
    }
    auto get = reinterpret_cast<int32_t (*)(uint32_t, LmxxfNrApi*)>(GetProcAddress(mod, "LmxxfNrGetApi"));
    api.struct_size = sizeof(LmxxfNrApi);
    if (!get || get(LMXXF_NR_ABI_VERSION, &api) != LMXXF_NR_OK)
    {
        Log("rede", "LmxxfNrGetApi falhou");
        return false;
    }
    LmxxfNrCapabilities cap{};
    cap.struct_size = sizeof cap;
    if (api.QueryCapabilities && api.QueryCapabilities(&cap) == LMXXF_NR_OK)
        Log("rede", Fmt("runtime: entrada maxima %ux%u, hip_ready %u, gfx1201 %u", cap.max_input_width,
                        cap.max_input_height, cap.hip_ready, cap.gfx1201_target));
    setSkip = reinterpret_cast<int32_t (*)(void*, const uint32_t*, uint32_t)>(GetProcAddress(mod, "LmxxfNrSetDynamicSkip"));
    Log("rede", setSkip ? "profundidade dinamica disponivel (runtime v3)" : "runtime sem profundidade dinamica");
    setGuias = reinterpret_cast<int32_t (*)(void*, void*, void*, uint32_t)>(GetProcAddress(mod, "LmxxfNrSetHistoryGuides"));
    setForcaHist = reinterpret_cast<int32_t (*)(void*, float)>(GetProcAddress(mod, "LmxxfNrSetHistoryStrength"));
    setRecorteHist = reinterpret_cast<int32_t (*)(void*, float)>(GetProcAddress(mod, "LmxxfNrSetHistoryClip"));
    Log("rede", setGuias ? "guias do historico da rede disponiveis (LmxxfNrSetHistoryGuides)"
                         : "runtime sem LmxxfNrSetHistoryGuides: o historico da rede, se ligado, fica estatico");
    if (!setRecorteHist)
        Log("rede", "adaptador sem LmxxfNrSetHistoryClip: o historico da rede, se ligado, fica sem recorte pela vizinhanca");
    assets = pasta + L"\\native-game-tiled-assets";
    if (pequena && !MontaAssetsPequena(pasta, assets))
    {
        Log("rede", "rede pequena indisponivel (falta runtime\\pequena): usando a grande");
        assets = pasta + L"\\native-game-tiled-assets";
    }
    Log("rede", pequena ? "rede: pequena 310.9.16 (31 blocos)" : "rede: grande (71 blocos)");
    dev = g.dev.Get();
    if (!fila)
    {
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        Ck(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&fila)), "CreateCommandQueue(rede)");
        fila->SetName(L"fila da rede");
        Ck(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&cerca)), "CreateFence(rede)");
        evento = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        for (int i = 0; i < 4; ++i)
        {
            Ck(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al[i])), "allocator(rede)");
            Ck(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al[i].Get(), nullptr, IID_PPV_ARGS(&cl[i])),
               "list(rede)");
            cl[i]->Close();
        }
    }
    const int desejado = 1;
    numSlots = 0;
    envIdx = colIdx = 0;
    for (int s = 0; s < desejado; ++s)
    {
        slots[s] = Slot{};
        LmxxfNrCreateInfo ci{};
        ci.struct_size = sizeof ci;
        ci.device = g.dev.Get();
        ci.queue = fila.Get();
        ci.assets_directory = assets.c_str();
        if (Erro(api.Create(&ci, &slots[s].ctx), "Create"))
        {
            slots[s].ctx = nullptr;
            if (s == 0)
                return false;
            break;
        }
        if (Erro(api.PrepareSession(slots[s].ctx), "PrepareSession"))
        {
            api.Destroy(slots[s].ctx);
            slots[s].ctx = nullptr;
            if (s == 0)
                return false;
            break;
        }
        ++numSlots;
    }
    Log("rede", Fmt("runtime pronto (%d instancias HIP): %s", numSlots, Utf8(assets).c_str()));
    return true;
}

void Rede::GaranteGuias(UINT w, UINT h)
{
    if (guiaMov.w == w && guiaMov.h == h)
        return;
    guiaMov.Cria(dev, w, h, DXGI_FORMAT_R32G32_FLOAT, L"guia de movimento do historico da rede");
    guiaProf.Cria(dev, w, h, DXGI_FORMAT_R32_FLOAT, L"guia de profundidade do historico da rede");
}

void Rede::ZeraHistorico()
{
    if (!api.ResetHistory)
        return;
    for (int s = 0; s < numSlots; ++s)
        if (slots[s].ctx)
            Erro(api.ResetHistory(slots[s].ctx), "ResetHistory");
}

bool Rede::DefineProfundidade(const std::vector<uint32_t>& blocos)
{
    if (!setSkip || !slots[0].ctx)
        return false;
    bool ok = true;
    for (int s = 0; s < numSlots; ++s)
        if (slots[s].ctx)
            ok &= setSkip(slots[s].ctx, blocos.empty() ? nullptr : blocos.data(), (uint32_t)blocos.size()) == LMXXF_NR_OK;
    return ok;
}

void Rede::Encerra()
{
    Descarta();
    for (int s = 0; s < numSlots; ++s)
    {
        if (slots[s].ctx)
        {
            api.Drain(slots[s].ctx);
            api.Destroy(slots[s].ctx);
            slots[s].ctx = nullptr;
        }
        slots[s].emVoo = false;
    }
    numSlots = 0;
    envIdx = colIdx = 0;
}

bool Rede::EsperaChegar(DWORD ms)
{
    Slot& s = slots[colIdx];
    if (!s.emVoo || cerca->GetCompletedValue() >= s.valorJob)
        return true;
    Ck(cerca->SetEventOnCompletion(s.valorJob, evento), "SetEventOnCompletion(rede)");
    WaitForSingleObject(evento, ms);
    return cerca->GetCompletedValue() >= s.valorJob;
}

// so enquanto a GPU nao terminou: a resposta pronta que ninguem recolheu ainda (jogo pausado, sem quadro novo) nao e rede parada
double Rede::MsEmVoo() const
{
    const Slot& s = slots[colIdx];
    return s.emVoo && s.enviadoEm && cerca->GetCompletedValue() < s.valorJob ? double(GetTickCount64() - s.enviadoEm) : 0.0;
}

void Rede::Descarta()
{
    for (int k = 0; k < numSlots; ++k)
    {
        if (!slots[colIdx].emVoo)
            break;
        EsperaChegar();
        Aposenta();
    }
}

void Rede::CopiaEntrada(ID3D12GraphicsCommandList* c, Tex& fed)
{
    Slot& s = slots[envIdx];
    if (s.emVoo)
        return;
    if (s.entrada.w != fed.w || s.entrada.h != fed.h || s.entrada.fmt != fed.fmt)
        s.entrada.Cria(dev, fed.w, fed.h, fed.fmt, L"entrada da rede", true, true);
    const auto antes = fed.estado;
    fed.Para(c, D3D12_RESOURCE_STATE_COPY_SOURCE);
    s.entrada.Para(c, D3D12_RESOURCE_STATE_COPY_DEST);
    c->CopyResource(s.entrada.r.Get(), fed.r.Get());
    s.entrada.Para(c, D3D12_RESOURCE_STATE_COMMON); // a fila da rede pega daqui
    fed.Para(c, antes);
}

bool Rede::Envia(ID3D12Fence* cercaOverlay, UINT64 valorOverlay, const ParamsRede& p)
{
    const int idx = envIdx;
    Slot& s = slots[idx];
    if (!Pronta() || s.emVoo || !s.entrada.r)
        return false;
    const D3D12_RESOURCE_STATES SRV =
        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    Ck(fila->Wait(cercaOverlay, valorOverlay), "Wait(overlay)");
    // guias do historico da rede: as deste envio, ou nenhuma (o runtime volta ao historico estatico)
    const bool comMov = setGuias && usaMov && guiaMov.r, comProf = comMov && usaProf && guiaProf.r;
    if (setGuias)
    {
        const int32_t r = setGuias(s.ctx, comMov ? guiaMov.r.Get() : nullptr, comProf ? guiaProf.r.Get() : nullptr, 1);
        if (r == LMXXF_NR_NOT_IMPLEMENTED)
        {
            Log("rede", "lmxxf_upstream.dll sem LmxxfNrSetHistoryGuides: o historico da rede fica estatico");
            setGuias = nullptr;
        }
        else if (!avisouGuias && (r != LMXXF_NR_OK || comMov))
        {
            avisouGuias = true;
            if (r != LMXXF_NR_OK)
                Erro(r, "SetHistoryGuides");
            else
                Log("rede", comProf ? "historico da rede: guias de movimento e profundidade entregues ao adaptador"
                                    : "historico da rede: guia de movimento entregue ao adaptador");
        }
    }
    if (setForcaHist)
    {
        const int32_t r = setForcaHist(s.ctx, std::clamp(p.forcaHistorico, 0.f, 2.f));
        if (r == LMXXF_NR_NOT_IMPLEMENTED)
        {
            Log("rede", "lmxxf_upstream.dll sem LmxxfNrSetHistoryStrength: forca do historico fixa em 1");
            setForcaHist = nullptr;
        }
        else if (r != LMXXF_NR_OK)
            Erro(r, "SetHistoryStrength");
    }
    if (setRecorteHist)
    {
        const int32_t r = setRecorteHist(s.ctx, std::clamp(p.recorteHistorico, 0.f, 8.f));
        if (r == LMXXF_NR_NOT_IMPLEMENTED)
        {
            Log("rede", "lmxxf_upstream.dll sem LmxxfNrSetHistoryClip: historico da rede sem recorte pela vizinhanca "
                        "(recompile runtime\\lmxxf e runtime\\adaptador)");
            setRecorteHist = nullptr;
        }
        else if (r != LMXXF_NR_OK)
            Erro(r, "SetHistoryClip");
    }
    auto* al0 = al[idx * 2].Get();
    auto* cl0 = cl[idx * 2].Get();
    auto* al1 = al[idx * 2 + 1].Get();
    auto* cl1 = cl[idx * 2 + 1].Get();
    // entrada
    Ck(al0->Reset(), "reset(rede0)");
    Ck(cl0->Reset(al0, nullptr), "list(rede0)");
    s.entrada.Para(cl0, SRV);
    if (comMov)
        guiaMov.Para(cl0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (comProf)
        guiaProf.Para(cl0, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (!Prepara(idx, cl0, p))
    {
        cl0->Close();
        s.entrada.estado = D3D12_RESOURCE_STATE_COMMON;
        guiaMov.estado = guiaProf.estado = D3D12_RESOURCE_STATE_COMMON;
        return false;
    }
    s.entrada.Para(cl0, D3D12_RESOURCE_STATE_COMMON);
    Ck(cl0->Close(), "close(rede0)");
    ID3D12CommandList* l0[] = {cl0};
    fila->ExecuteCommandLists(1, l0);
    // HIP
    if (Erro(api.EnqueueHip(s.ctx, s.job.handle, fila.Get()), "EnqueueHip"))
    {
        api.AbandonJob(s.ctx, s.job.handle);
        s.emVoo = false;
        return false;
    }
    // saida
    Ck(al1->Reset(), "reset(rede1)");
    Ck(cl1->Reset(al1, nullptr), "list(rede1)");
    if (Erro(api.RecordOutputs(s.ctx, s.job.handle, cl1), "RecordOutputs"))
    {
        cl1->Close();
        api.AbandonJob(s.ctx, s.job.handle);
        s.emVoo = false;
        return false;
    }
    auto* out = static_cast<ID3D12Resource*>(s.job.private_output);
    const auto d = out->GetDesc();
    if (s.resposta.w != d.Width || s.resposta.h != d.Height || s.resposta.fmt != d.Format)
        s.resposta.Cria(dev, UINT(d.Width), d.Height, d.Format, L"resposta da rede", false);
    Barreira(cl1, out, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE);
    s.resposta.Para(cl1, D3D12_RESOURCE_STATE_COPY_DEST);
    cl1->CopyResource(s.resposta.r.Get(), out);
    s.resposta.Para(cl1, D3D12_RESOURCE_STATE_COMMON);
    Barreira(cl1, out, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    if (comMov)
        guiaMov.Para(cl1, D3D12_RESOURCE_STATE_COMMON);
    if (comProf)
        guiaProf.Para(cl1, D3D12_RESOURCE_STATE_COMMON);
    Ck(cl1->Close(), "close(rede1)");
    ID3D12CommandList* l1[] = {cl1};
    fila->ExecuteCommandLists(1, l1);
    Ck(fila->Signal(cerca.Get(), ++valor), "Signal(rede)");
    s.valorJob = valor;
    s.enviadoEm = GetTickCount64();
    envIdx = (idx + 1) % numSlots;
    return true;
}

bool Rede::Prepara(int idx, ID3D12GraphicsCommandList* c, const ParamsRede& p)
{
    Slot& s = slots[idx];
    if (!Pronta() || s.emVoo)
        return false;
    ++quadro;
    LmxxfNrFrameInfo fi{};
    fi.struct_size = sizeof fi;
    fi.session_id = uint64_t(idx + 1);
    fi.frame_id = quadro;
    fi.list_generation = quadro;
    fi.command_list = c;
    fi.color_width = s.entrada.w;
    fi.color_height = s.entrada.h;
    fi.color = s.entrada.r.Get();
    fi.color_state = (uint32_t)s.entrada.estado;
    fi.model_scale = 1.f;
    fi.transfer_strength = std::clamp(p.detalhe, 0.f, 1.f);
    fi.color_strength = std::clamp(p.cor, 0.f, 1.f);
    if (fi.transfer_strength != 1.f || fi.color_strength != 1.f)
        fi.flags |= LMXXF_NR_FRAME_FLAG_STRENGTH;
    fi.passes = (uint32_t)std::clamp(p.passes, 1, 3);
    if (p.redeCompleta)
        fi.flags |= LMXXF_NR_FRAME_FLAG_FULL_NETWORK;
    fi.control_tone = std::clamp(p.tom, -1.f, 4.f);
    fi.control_structure = std::clamp(p.estrutura, -1.f, 4.f);
    fi.control_skin = std::clamp(p.pele, -1.f, 4.f);
    fi.control_other = std::clamp(p.outro, -1.f, 4.f);
    fi.control_style = std::clamp(p.estilo, -1.f, 4.f);
    if (fi.control_tone != 1.f || fi.control_structure != 1.f || fi.control_skin != 1.f || fi.control_other != 1.f ||
        fi.control_style != 1.f)
        fi.flags |= LMXXF_NR_FRAME_FLAG_CONTROLS;
    fi.history_reset = 1;
    s.job = {};
    s.job.struct_size = sizeof s.job;
    if (Erro(api.PrepareFrame(s.ctx, &fi, &s.job), "PrepareFrame"))
        return false;
    if (Erro(api.RecordInputs(s.ctx, s.job.handle, c), "RecordInputs"))
    {
        api.CancelUnsubmitted(s.ctx, s.job.handle);
        return false;
    }
    s.emVoo = true;
    return true;
}

void Rede::Aposenta()
{
    Slot& s = slots[colIdx];
    if (!s.emVoo)
        return;
    Erro(api.Retire(s.ctx, s.job.handle), "Retire");
    s.emVoo = false;
    colIdx = (colIdx + 1) % numSlots;
}

} // namespace ov
