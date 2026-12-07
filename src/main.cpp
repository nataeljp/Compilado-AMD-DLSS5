// DLSS5 Overlay: captura a janela do jogo (Windows Graphics Capture), roda a rede DLSS 5 (lmxxf, MIT) sobre a imagem e
// mostra o resultado num overlay por cima da janela. Nada e injetado no jogo.
//
// Atalhos:  Ctrl+Shift+D  liga/desliga no jogo em primeiro plano
//           Ctrl+Shift+N  modo: rede -> original -> comparacao -> so a edicao
//           Ctrl+Shift+S  estilo 0 -> 1 -> 2
//           Ctrl+Shift+G  grava os proximos quadros em bruto (bin\gravacoes\), para analise
//           Ctrl+Shift+Q  sai
// Teste:    DLSS5Overlay.exe --alvo "titulo" --quadros N --grava saida.rgba
#include <DirectXPackedVector.h>
#include "Comum.h"
#include <psapi.h>
#include "Abertura.h"
#include "Captura.h"
#include "Config.h"
#include "Fluxo.h"
#include "Temporal.h"
#include "Overlay.h"
#include "Painel.h"
#include "Rede.h"
#include "Shaders.h"
#include <shellapi.h>
#include <wincodec.h>
#include <winrt/base.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cwctype>
#include <deque>
#include <mutex>
#include <thread>

using namespace ov;

namespace {

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
// espera curta com precisao de fracao de milissegundo. O Sleep (e o sleep_for) acorda no passo do timer do processo,
// 15,6 ms por padrao desde o Windows 10 2004 (o timeBeginPeriod de outro programa nao vale mais aqui): o teto de fps
// chegava a segurar o quadro ate ~15 ms a mais que o pedido.
void EsperaPrecisa(std::chrono::steady_clock::duration d)
{
    if (d <= std::chrono::steady_clock::duration::zero())
        return;
    static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    LARGE_INTEGER prazo{};
    prazo.QuadPart = -std::max<LONGLONG>(1, LONGLONG(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count() / 100));
    if (timer && SetWaitableTimer(timer, &prazo, 0, nullptr, nullptr, FALSE))
        WaitForSingleObject(timer, INFINITE);
    else
        std::this_thread::sleep_for(d); // sem o timer de alta resolucao (anterior ao Windows 10 1803)
}

std::wstring PastaDoExe()
{
    wchar_t b[MAX_PATH];
    GetModuleFileNameW(nullptr, b, MAX_PATH);
    std::wstring s(b);
    return s.substr(0, s.find_last_of(L"\\/"));
}

struct Busca
{
    std::wstring titulo;
    HWND achou = nullptr;
};

BOOL CALLBACK PorTitulo(HWND h, LPARAM l)
{
    auto* b = reinterpret_cast<Busca*>(l);
    if (!IsWindowVisible(h))
        return TRUE;
    wchar_t t[512] = {};
    GetWindowTextW(h, t, 512);
    if (wcsstr(t, b->titulo.c_str()))
    {
        b->achou = h;
        return FALSE;
    }
    return TRUE;
}

struct App
{
    Gpu gpu;
    Descritores desc;
    Rede rede;
    Fluxo fluxo;
    Temporal temporal;
    ParamsRede ParamsDaRede() const
    {
        ParamsRede p = cfg.Rede();
        p.redeCompleta = sessao.redeCompleta;
        return p;
    }
    Captura cap;
    Captura::Quadro ultimoQ;              // o ultimo quadro da captura de video, para reprocessar com a tela parada
    ComPtr<ID3D12Resource> ultimoTex;
    ULONGLONG reprocessaAte = 0;
    Overlay ov;
    Painel painel;
    bool comPainel = true;
    double fps = 0, msMedio = 0;
    std::chrono::steady_clock::time_point marcaFps = std::chrono::steady_clock::now();
    UINT64 quadrosMarca = 0;
    Config cfg;
    Passe pInteiro, pReduz, pCompoe, pGuias;
    ULONGLONG proxCheckHdr = 0;
    bool capFp16Negado = false;
    DWORD pidRecusado = 0;      // desligado pelo usuario: nao reconecta sozinho nesse processo
    int gravaEm = 0;            // --grava-em N: comeca a gravar no quadro N (testes)
    bool Ligado() const { return cap.Ativa(); }
    HWND Alvo() const { return cap.Alvo(); }
    bool fedAntValido = false; // fedAnt tem o quadro anterior (sem copia, nao tem)
    Tex inteiro, orig, fed, saida, fedAnt, saidaAnt; // orig: quadro no tamanho da rede; fed: o proxy dele
    std::wstring dumpPasta;
    std::wstring pastaRuntime; // --runtime: outra pasta do runtime (testes)
    std::vector<uint32_t> pulaTeste; // --pula 1,2,3: blocos pulados fixos (medicao de custo por bloco)
    bool temPulaTeste = false;
    int alternaAltura = 0; // --alterna 720: modo imagem troca a altura da rede a cada 4 quadros e registra cada quadro
    int trocaRedeNoQuadro = -1; // --troca-rede N: modo imagem troca grande <-> pequena no quadro N (teste da troca ao vivo)
    bool redePequenaAtiva = false;
    int temporalSessao = 0;     // DLSS5_TEMPORAL_MODE passado ao runtime ao abrir (so muda ao reabrir o programa)
    // historico da propria rede com as guias (modo 1 e um runtime com LmxxfNrSetHistoryGuides)
    bool HistoricoRede() const { return temporalSessao == 1 && rede.TemGuias(); }
    std::wstring PastaRede() const { return pastaRuntime.empty() ? pasta + L"\\runtime" : pastaRuntime; }
    // A rede da sessao: tamanho, rede grande ou pequena e rede completa valem do Liga ate o proximo Liga; mudar
    // no painel vale ao religar. Durante o jogo nada disso muda: cada tamanho novo de rede prende buffers que o driver
    // HIP da AMD nunca devolve (hip_d3d12_bridge.h do lmxxf, 44 bytes por pixel da rede, ate o overlay fechar), e
    // trocar de rede recarrega os pesos com a GPU parada (travada de segundos).
    struct Sessao
    {
        int alturaRede = 1080;
        bool redePequena = false;
        bool redeCompleta = true;
    } sessao;
    Sessao SessaoDoConfig() const
    {
        return {cfg.alturaRede, cfg.redePequena, cfg.rede.redeCompleta};
    }
    // ao ligar: os valores do painel (e do perfil do jogo) passam a valer; a rede e recriada so se a escolha grande /
    // pequena mudou ou se ela tinha sido desligada (emergencia de memoria)
    void IniciaSessao()
    {
        sessao = SessaoDoConfig();
        if (!redeOk || sessao.redePequena != redePequenaAtiva)
            TrocaRede();
        emergenciaMemoria.clear();
        Log("rede", Fmt("sessao: rede %s, altura %d, rede completa %d", sessao.redePequena ? "pequena" : "grande",
                        sessao.alturaRede, sessao.redeCompleta ? 1 : 0));
    }
    // troca grande <-> pequena (so ao ligar): a rede e recriada (o historico recomeca)
    void TrocaRede()
    {
        gpu.Espera();
        rede.Encerra();
        SetEnvironmentVariableW(L"DLSS5_STYLE", std::to_wstring(std::clamp(cfg.ngx.modelo, 0, 2)).c_str());
        redeOk = rede.Inicia(gpu, PastaRede(), sessao.redePequena);
        redeSolta = false;
        redePequenaAtiva = sessao.redePequena;
        nivelAtual = -1;
        zeraHistorico = true;
        temporal.Reinicia();
        Log("rede", redeOk ? "rede trocada" : "a rede nao subiu depois da troca");
    }
    std::wstring configArq;    // --config: outro config.json (comparacoes); nao e regravado
    ComPtr<ID3D12CommandAllocator> al[2];
    ComPtr<ID3D12GraphicsCommandList> cl[2];
    std::wstring pasta;
    bool redeOk = false;
    bool zeraHistorico = true;
    UINT64 quadros = 0;
    // teste
    int quadrosTeste = 0;
    std::wstring gravaArquivo;

    Abertura* abertura = nullptr; // tela de abertura (so no uso normal; nos testes fica nula)
    void Etapa(const wchar_t* t)
    {
        if (abertura)
            abertura->Etapa(t);
    }
    void Inicia()
    {
        const auto t0 = std::chrono::steady_clock::now();
        auto marca = [&](const char* o) {
            Log("app", Fmt("%s em %.1f s", o, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count()));
        };
        pasta = PastaDoExe();
        LogAbre(pasta);
        MigraPerfisAntigos(); // perfis\<exe>\<nome>.json (formato anterior) -> perfis\<nome>.json
        Etapa(L"Iniciando a GPU...");
        cfg.Carrega(configArq.empty() ? pasta + L"\\config.json" : configArq);
        gpu.Cria();
        desc.Cria(gpu.dev.Get(), 512);
        marca("GPU pronta");
        Etapa(L"Compilando os shaders...");
        for (int i = 0; i < 2; ++i)
        {
            Ck(gpu.dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&al[i])), "allocator");
            Ck(gpu.dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, al[i].Get(), nullptr, IID_PPV_ARGS(&cl[i])),
               "list");
            cl[i]->Close();
        }
        const std::string prepara = std::string(hlsl::Comum) + hlsl::Prepara;
        const std::string compoe = std::string(hlsl::Comum) + hlsl::Compoe;
        pInteiro.Cria(gpu.dev.Get(), prepara.c_str(), "CSInteiro", 1, 2, 11, "inteiro");
        pReduz.Cria(gpu.dev.Get(), prepara.c_str(), "CSReduz", 1, 2, 11, "reduz");
        pCompoe.Cria(gpu.dev.Get(), compoe.c_str(), "CSCompoe", 4, 1, 31, "compoe");
        pGuias.Cria(gpu.dev.Get(), hlsl::Guias, "CSGuias", 1, 2, 4, "guias do historico da rede");
        fluxo.Cria(gpu.dev.Get());
        temporal.Cria(gpu.dev.Get());
        EsperaPasses();
        if (cfg.ModoHistorico() > 0)
        {
            // historico temporal da propria rede (o runtime le o ambiente que copiou ao carregar: tem de vir antes)
            temporalSessao = std::clamp(cfg.ModoHistorico(), 0, 3);
            SetEnvironmentVariableW(L"DLSS5_TEMPORAL_MODE", std::to_wstring(temporalSessao).c_str());
            SetEnvironmentVariableW(L"DLSS5_TEMPORAL_ENHANCE_STRENGTH",
                                    std::to_wstring(std::clamp(cfg.realceTemporal, 0.f, 2.f)).c_str());
        }
        textoSalvo = cfg.Texto(); // os ajustes de config.json: o ponto de partida do "alterado"
        marca("shaders prontos");
        Etapa(cfg.redePequena ? L"Carregando a rede DLSS 5 (pequena)..." : L"Carregando a rede DLSS 5...");
        SetEnvironmentVariableW(L"DLSS5_STYLE", std::to_wstring(std::clamp(cfg.ngx.modelo, 0, 2)).c_str());
        redeOk = rede.Inicia(gpu, PastaRede(), cfg.redePequena);
        marca(redeOk ? "rede carregada" : "rede falhou");
        Etapa(L"Preparando a captura e o painel...");
        redePequenaAtiva = cfg.redePequena;
        sessao = SessaoDoConfig();
        if (!redeOk)
            Log("app", "a rede nao subiu: o overlay mostra o quadro original");
        cap.Cria(gpu);
        if (!ov.Cria(gpu, GetModuleHandleW(nullptr)))
            throw std::runtime_error("overlay nao foi criado");
        ov.OcultaDeGravacoes(cfg.ocultaDeGravacoes);
        if (comPainel && !painel.Cria(gpu, GetModuleHandleW(nullptr), pasta))
            throw std::runtime_error("painel nao foi criado");
    }

    void Encerra()
    {
        gpu.Espera();
        EncerraGravacao();
        rede.Encerra();
        cap.Para();
        ultimoTex.Reset();
        painel.Destroi();
        ov.Destroi();
        GravaDestino();
    }

    // ---- perfis (como o ReShade): bin\perfis\<nome>.json, um arquivo por perfil, todos na mesma pasta. Cada jogo tem o
    // perfil dele -- o nome do exe, ou o nome que o usuario der (bin\perfis\_jogos.ini, exe=nome) --, carregado ao ligar
    // e para onde vao os ajustes ao salvar, ao sair do programa e ao trocar de jogo. Qualquer perfil pode ser carregado em
    // qualquer jogo (os ajustes do TLOU2 no Gears, por exemplo): carregar so traz os ajustes; o destino continua sendo o
    // perfil do jogo ligado. Sem jogo, o destino e config.json, o padrao do programa (de onde parte um jogo sem perfil). ----
    std::wstring exeAlvo;          // processo do jogo capturado ("" = nenhum)
    std::wstring exePerfis;        // o exe dos ajustes em uso (o ultimo para o qual o perfil foi aplicado)
    std::wstring perfilJogo;       // o perfil do jogo ligado: o destino dos ajustes ("" = config.json)
    std::wstring perfilBase;       // de onde vieram os ajustes em uso ("" = config.json)
    std::string textoSalvo;        // o que esta gravado no destino (cfg.Texto() dele): diferente = alterado
    std::vector<std::wstring> perfisCache; // a lista, lida do disco so depois de uma mudanca (o painel a pede todo quadro)
    bool perfisSujos = true;
    std::map<std::wstring, std::wstring> vinculos; // exe (minusculas) -> nome do perfil dele
    bool vinculosLidos = false;
    static std::wstring NomeExe(HWND h)
    {
        DWORD pid = 0;
        GetWindowThreadProcessId(h, &pid);
        std::wstring r;
        if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid))
        {
            wchar_t b[MAX_PATH];
            DWORD n = MAX_PATH;
            if (QueryFullProcessImageNameW(p, 0, b, &n))
            {
                r.assign(b, n);
                r = r.substr(r.find_last_of(L"\\/") + 1);
            }
            CloseHandle(p);
        }
        return r;
    }
    static std::wstring SemExtensao(std::wstring n)
    {
        const auto pt = n.find_last_of(L'.');
        if (pt != std::wstring::npos)
            n.resize(pt);
        return n;
    }
    static std::wstring Minusculas(std::wstring s)
    {
        for (auto& c : s)
            c = towlower(c);
        return s;
    }
    std::wstring PastaPerfis() const { return pasta + L"\\perfis"; }
    std::wstring PerfilArq(const std::wstring& nome) const { return PastaPerfis() + L"\\" + nome + L".json"; }
    std::wstring ConfigArq() const { return pasta + L"\\config.json"; }
    std::wstring ArqDestino() const { return perfilJogo.empty() ? ConfigArq() : PerfilArq(perfilJogo); }
    static bool Existe(const std::wstring& arq) { return GetFileAttributesW(arq.c_str()) != INVALID_FILE_ATTRIBUTES; }
    // nome de arquivo valido: sem \ / : * ? " < > |, sem espaco ou ponto nas pontas (o Windows os corta), ate 60
    // caracteres, e sem os nomes de dispositivo do Windows (CON, NUL, COM1...: o arquivo nao seria criado, mas o
    // dispositivo "existe"); "" se nao sobrar nada. Nome comecado por "_" e dos arquivos do programa (_jogos.ini).
    static std::wstring NomeValido(const std::wstring& n)
    {
        std::wstring r;
        for (wchar_t c : n)
            r += (c < 32 || wcschr(L"\\/:*?\"<>|", c)) ? L'_' : c;
        while (!r.empty() && (r.back() == L' ' || r.back() == L'.'))
            r.pop_back();
        while (!r.empty() && (r.front() == L' ' || r.front() == L'.' || r.front() == L'_'))
            r.erase(r.begin());
        if (r.size() > 60)
            r.resize(60);
        std::wstring m = r;
        for (auto& c : m)
            c = towupper(c);
        static const wchar_t* const reservados[] = {L"CON", L"PRN", L"AUX", L"NUL"};
        bool reservado = false;
        for (const wchar_t* x : reservados)
            reservado |= m == x;
        if (m.size() == 4 && (m.compare(0, 3, L"COM") == 0 || m.compare(0, 3, L"LPT") == 0) && m[3] >= L'0' && m[3] <= L'9')
            reservado = true;
        return reservado ? r + L"_" : r;
    }
    // o texto de um arquivo (UTF-8, sem o BOM do Bloco de Notas); "" sem o arquivo
    static std::string LeTexto(const std::wstring& arq)
    {
        std::string s;
        if (FILE* f = _wfopen(arq.c_str(), L"rb"))
        {
            char b[4096];
            size_t n;
            while ((n = fread(b, 1, sizeof b, f)) > 0)
                s.append(b, n);
            fclose(f);
        }
        if (s.size() >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF)
            s.erase(0, 3);
        return s;
    }
    static std::string Apara(std::string s)
    {
        while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
            s.pop_back();
        size_t i = 0;
        while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
            ++i;
        return s.substr(i);
    }
    // bin\perfis\_jogos.ini: uma linha exe=perfil por jogo (o arquivo pode ser editado a mao, como o ReShade.ini)
    void LeVinculos()
    {
        if (vinculosLidos)
            return;
        vinculosLidos = true;
        vinculos.clear();
        const std::string t = LeTexto(PastaPerfis() + L"\\_jogos.ini");
        size_t i = 0;
        while (i < t.size())
        {
            size_t f = t.find('\n', i);
            if (f == std::string::npos)
                f = t.size();
            const std::string l = Apara(t.substr(i, f - i));
            i = f + 1;
            const size_t ig = l.find('=');
            if (l.empty() || l[0] == ';' || l[0] == '#' || l[0] == '[' || ig == std::string::npos)
                continue;
            const std::wstring exe = Minusculas(Largo(Apara(l.substr(0, ig)))), nome = NomeValido(Largo(Apara(l.substr(ig + 1))));
            if (!exe.empty() && !nome.empty())
                vinculos[exe] = nome;
        }
    }
    void GravaVinculos()
    {
        CreateDirectoryW(PastaPerfis().c_str(), nullptr);
        std::string t = "; DLSS5 Overlay: o perfil de cada jogo (exe=nome), em perfis\\<nome>.json\n[jogos]\n";
        for (const auto& v : vinculos)
            t += Utf8(v.first) + "=" + Utf8(v.second) + "\n";
        if (FILE* f = _wfopen((PastaPerfis() + L"\\_jogos.ini").c_str(), L"wb"))
        {
            fwrite(t.data(), 1, t.size(), f);
            fclose(f);
        }
    }
    // o perfil de um exe: o nome dado a ele em _jogos.ini, ou o nome do exe
    std::wstring NomePerfilDoJogo(const std::wstring& exe)
    {
        LeVinculos();
        const auto it = vinculos.find(Minusculas(exe));
        return it != vinculos.end() ? it->second : NomeValido(SemExtensao(exe));
    }
    const std::vector<std::wstring>& Perfis()
    {
        if (!perfisSujos)
            return perfisCache;
        perfisSujos = false;
        perfisCache.clear();
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((PastaPerfis() + L"\\*.json").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            do
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'_')
                    perfisCache.push_back(SemExtensao(fd.cFileName));
            while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        std::sort(perfisCache.begin(), perfisCache.end(),
                  [](const std::wstring& x, const std::wstring& y) { return Minusculas(x) < Minusculas(y); });
        return perfisCache;
    }
    // o formato anterior (perfis\<exe>\<nome>.json, com _ao_ligar.txt e _nome.txt): o perfil "ao ligar" (ou o unico)
    // vira o perfil do jogo, com o nome que o jogo tinha; os outros ficam como "<exe> - <nome>". A pasta velha (com os
    // .txt) vai para perfis\_antigos. Roda ao abrir o programa.
    void MigraPerfisAntigos()
    {
        if (!configArq.empty())
            return;
        std::vector<std::wstring> pastas;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((PastaPerfis() + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE)
            return;
        do
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.' && fd.cFileName[0] != L'_')
                pastas.push_back(fd.cFileName);
        while (FindNextFileW(h, &fd));
        FindClose(h);
        if (pastas.empty())
            return;
        LeVinculos();
        auto linha = [](const std::string& t) { return Apara(t.substr(0, t.find_first_of("\r\n"))); };
        for (const std::wstring& p : pastas)
        {
            const std::wstring dir = PastaPerfis() + L"\\" + p;
            const std::wstring exeChave = Minusculas(p + L".exe");
            const std::wstring nomeJogo = NomeValido(Largo(linha(LeTexto(dir + L"\\_nome.txt"))));
            const std::wstring aoLigar = NomeValido(Largo(linha(LeTexto(dir + L"\\_ao_ligar.txt"))));
            std::vector<std::wstring> jsons;
            HANDLE hj = FindFirstFileW((dir + L"\\*.json").c_str(), &fd);
            if (hj != INVALID_HANDLE_VALUE)
            {
                do
                    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                        jsons.push_back(SemExtensao(fd.cFileName));
                while (FindNextFileW(hj, &fd));
                FindClose(hj);
            }
            std::wstring principal = std::find(jsons.begin(), jsons.end(), aoLigar) != jsons.end() ? aoLigar : std::wstring();
            if (principal.empty() && jsons.size() == 1)
                principal = jsons[0];
            for (const std::wstring& j : jsons)
            {
                // o principal fica com o nome que o usuario deu a ele; so os nomes automaticos de antes ("Principal",
                // "Perfil N") viram o nome do jogo (ou o do exe)
                const bool automatico = j == L"Principal" || (j.rfind(L"Perfil ", 0) == 0 && j.size() <= 10);
                const std::wstring base =
                    j == principal ? (automatico ? (nomeJogo.empty() ? p : nomeJogo) : j) : p + L" - " + j;
                std::wstring alvo = NomeValido(base);
                if (alvo.empty())
                    alvo = NomeValido(p);
                for (int k = 2; Existe(PerfilArq(alvo)); ++k)
                    alvo = NomeValido(base + L" (" + std::to_wstring(k) + L")");
                if (!MoveFileW((dir + L"\\" + j + L".json").c_str(), PerfilArq(alvo).c_str()))
                {
                    Log("perfil", Fmt("migracao: nao moveu (%lu) ", GetLastError()) + Utf8(dir + L"\\" + j + L".json"));
                    continue;
                }
                if (j == principal && !vinculos.count(exeChave))
                    vinculos[exeChave] = alvo;
                Log("perfil", "migrado: " + Utf8(p + L"\\" + j) + " -> " + Utf8(alvo) + ".json");
            }
            // so o nome do jogo (sem perfil salvo): o primeiro salvar ja usa esse nome
            if (principal.empty() && jsons.empty() && !nomeJogo.empty() && !vinculos.count(exeChave))
                vinculos[exeChave] = nomeJogo;
            CreateDirectoryW((PastaPerfis() + L"\\_antigos").c_str(), nullptr);
            std::wstring destino = PastaPerfis() + L"\\_antigos\\" + p;
            for (int k = 2; Existe(destino); ++k)
                destino = PastaPerfis() + L"\\_antigos\\" + p + L" (" + std::to_wstring(k) + L")";
            if (!MoveFileW(dir.c_str(), destino.c_str()))
                Log("perfil", Fmt("migracao: pasta antiga nao saiu (%lu) ", GetLastError()) + Utf8(dir));
        }
        GravaVinculos();
        perfisSujos = true;
    }
    void AplicaConfig(const Config& c)
    {
        cfg = c;
        zeraHistorico = true;
        temporal.Reinicia();
    }
    // o cfg.Texto() do que esta gravado num arquivo ("" sem o arquivo: tudo conta como alterado ate salvar)
    static std::string TextoDe(const std::wstring& arq)
    {
        if (!Existe(arq))
            return std::string();
        Config c;
        c.Carrega(arq);
        return c.Texto();
    }
    // traz os ajustes de um perfil (de qualquer jogo; "" = config.json). O destino nao muda: salvar continua indo para o
    // perfil do jogo ligado
    bool CarregaDe(const std::wstring& nome)
    {
        const std::wstring arq = nome.empty() ? ConfigArq() : PerfilArq(nome);
        if (!nome.empty() && !Existe(arq))
            return false;
        Config c;
        c.Carrega(arq);
        AplicaConfig(c);
        perfilBase = nome;
        textoSalvo = TextoDe(ArqDestino());
        Log("perfil", "carregado: " + Utf8(arq) + (arq == ArqDestino() ? "" : " (salvar vai para " + Utf8(ArqDestino()) + ")"));
        return true;
    }
    void SalvaPerfil()
    {
        if (!configArq.empty()) // --config (testes): nao e regravado
            return;
        CreateDirectoryW(PastaPerfis().c_str(), nullptr);
        cfg.Salva(ArqDestino());
        perfilBase = perfilJogo;
        textoSalvo = cfg.Texto();
        perfisSujos = true;
        Log("perfil", "salvo: " + Utf8(ArqDestino()));
    }
    // o perfil do jogo ligado ganha outro nome (o arquivo e o vinculo do exe)
    void RenomeiaPerfilJogo(const std::wstring& novo)
    {
        if (exeAlvo.empty() || novo.empty() || novo == perfilJogo)
            return;
        if (Existe(PerfilArq(novo)))
        {
            Log("perfil", "renomear: ja existe " + Utf8(PerfilArq(novo)));
            return;
        }
        if (Existe(PerfilArq(perfilJogo)) && !MoveFileW(PerfilArq(perfilJogo).c_str(), PerfilArq(novo).c_str()))
        {
            Log("perfil", Fmt("renomear falhou (%lu): ", GetLastError()) + Utf8(PerfilArq(perfilJogo)));
            return;
        }
        LeVinculos();
        for (auto& v : vinculos) // outro jogo que usava o mesmo arquivo segue com ele
            if (v.second == perfilJogo)
                v.second = novo;
        vinculos[Minusculas(exeAlvo)] = novo;
        GravaVinculos();
        if (perfilBase == perfilJogo)
            perfilBase = novo;
        Log("perfil", "renomeado: " + Utf8(perfilJogo) + " -> " + Utf8(novo));
        perfilJogo = novo;
        perfisSujos = true;
    }
    // vai para a Lixeira (da para recuperar). Os ajustes em uso ficam na tela; se era o perfil do jogo, o proximo salvar
    // (ou a saida) o cria de novo
    void ApagaPerfil(const std::wstring& nome)
    {
        if (nome.empty() || !Existe(PerfilArq(nome)))
            return;
        std::wstring dupla = PerfilArq(nome);
        dupla.push_back(L'\0'); // SHFileOperation quer a lista terminada em dois nulos
        SHFILEOPSTRUCTW op{};
        op.wFunc = FO_DELETE;
        op.pFrom = dupla.c_str();
        op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
        if (SHFileOperationW(&op) != 0 || Existe(PerfilArq(nome)))
        {
            Log("perfil", "apagar falhou: " + Utf8(PerfilArq(nome)));
            return;
        }
        if (nome == perfilJogo)
            textoSalvo.clear();
        if (nome == perfilBase)
            perfilBase = perfilJogo == nome ? std::wstring() : perfilBase;
        perfisSujos = true;
        Log("perfil", "apagado (Lixeira): " + Utf8(PerfilArq(nome)));
    }
    // ao sair do programa ou trocar de jogo: os ajustes vao para o perfil do jogo (ou para config.json sem jogo)
    void GravaDestino()
    {
        if (!configArq.empty()) // --config (testes): nao e regravado
            return;
        CreateDirectoryW(PastaPerfis().c_str(), nullptr);
        cfg.Salva(ArqDestino());
        textoSalvo = cfg.Texto();
        perfisSujos = true;
    }
    // ao ligar: num exe diferente do anterior, os ajustes do anterior vao para o perfil dele e o perfil deste jogo e
    // carregado; jogo sem perfil ainda parte do padrao do programa (config.json) e o perfil dele nasce no primeiro salvar.
    // Religar o mesmo jogo mantem os ajustes da tela (inclusive os que so valem ao religar).
    void CarregaPerfil(HWND h)
    {
        const std::wstring exe = NomeExe(h);
        if (!configArq.empty()) // testes com --config: o config do teste manda
        {
            exeAlvo = exe;
            perfisSujos = true;
            return;
        }
        if (exe != exePerfis)
            GravaDestino(); // os ajustes de antes (do jogo anterior, ou o padrao sem jogo) ficam no destino deles
        exeAlvo = exe;
        perfisSujos = true;
        if (exeAlvo == exePerfis)
            return;
        exePerfis = exeAlvo;
        perfilJogo = NomePerfilDoJogo(exeAlvo);
        const bool temPerfil = CarregaDe(perfilJogo);
        if (!temPerfil)
            CarregaDe(L"");
        if (temPerfil)
            return;
        Log("perfil", Utf8(exeAlvo) + " ainda sem perfil: padrao do programa, salvo em " + Utf8(PerfilArq(perfilJogo)));
    }

    // ---- como a Game Bar: o overlay e o painel so com o jogo (ou o proprio painel) em foco ----
    bool pausado = false;
    bool JogoEmFoco() const
    {
        HWND alvo = Alvo();
        if (!alvo || !IsWindow(alvo) || IsIconic(alvo) || !IsWindowVisible(alvo))
            return false;
        HWND fg = GetForegroundWindow();
        if (fg == alvo || fg == painel.Janela() || fg == ov.Janela())
            return true;
        if (!fg)
            return false;
        DWORD pa = 0, pf = 0;
        GetWindowThreadProcessId(alvo, &pa);
        GetWindowThreadProcessId(fg, &pf);
        return pa == pf; // outra janela do proprio jogo
    }
    // fora de foco (Alt+Tab, minimizado): o overlay some e nada e processado (a GPU fica para o que estiver na frente)
    void Pausa()
    {
        if (pausado)
            return;
        pausado = true;
        SoltaPendente();
        ov.Mostra(false);
    }
    // de volta: o que estava em voo e o historico sao de antes da pausa (o movimento parou de ser medido)
    void Retoma()
    {
        if (!pausado)
            return;
        pausado = false;
        fluxo.Reinicia();
        temporal.Reinicia();
        quadroCorte = quadros;
        zeraHistorico = true;
    }
    // o overlay acompanha a janela mesmo sem quadro novo (jogo parado, arrastando a janela); redimensionando (o quadro
    // ainda e do tamanho velho) ele some ate chegar o quadro do tamanho novo
    void SegueJanela()
    {
        RECT r{};
        if (imagem || !inteiro.w || !Captura::RetanguloCliente(Alvo(), r))
            return;
        const LONG cw = r.right - r.left, ch = r.bottom - r.top;
        if (cw < 16 || ch < 16)
        {
            ov.Mostra(false);
            return;
        }
        ov.Posiciona(r, hdr, inteiro.w, inteiro.h);
    }

    void Liga(HWND h)
    {
        if (!h || h == ov.Janela() || h == painel.Janela())
            return;
        // janela que ja fechou
        if (!IsWindow(h))
        {
            Log("app", "nao conectou: a janela escolhida nao existe mais (o jogo fechou). Escolha de novo ou use Ctrl+Shift+D no jogo");
            return;
        }
        CarregaPerfil(h);
        IniciaSessao();
        painel.Ancora(h);
        painel.DefineJogo(h);
        float esc = 1.f;
        const bool desejaHdr = ResolveHdrVideo(h, esc);
        escalaSdr = esc;
        proxCheckHdr = GetTickCount64() + 1000;
        if (cap.Inicia(h, desejaHdr))
            zeraHistorico = true;
        hdr = cap.Hdr();
        capFp16Negado = desejaHdr && !hdr;
        Log("app", hdr ? Fmt("monitor em HDR: branco SDR = %.0f nits", esc * 80.f) : std::string("monitor em SDR"));
    }
    bool hdr = false;
    float escalaSdr = 1.f;
    float escalaUsada = 1.f;

    void Desliga()
    {
        // o que o usuario desligou fica desligado: nem o modulo dentro dele nem o exe escolhido religam sozinhos
        if (HWND h = Alvo())
        {
            DWORD p = 0;
            GetWindowThreadProcessId(h, &p);
            if (p)
                pidRecusado = p;
        }
        cap.Para();
        ultimoTex.Reset();
        SoltaPendente();
        proxCheckHdr = 0;
        ov.Mostra(false);
        // desligado: a sessao da rede fica (solta-la custava ~2,8 s ate a primeira resposta ao religar:
        // modulos, pesos e a primeira execucao de novo); so os quadros no tamanho da rede saem. A VRAM fica no registro a cada
        // desligar (2026-11-06, Gears: o uso cresceu com liga/desliga e so voltou ao fechar o processo; causa ainda nao provada)
        gpu.Espera();
        UINT64 antes = 0, depois = 0, orc = 0, ram = 0;
        gpu.Memoria(antes, orc, ram);
        for (Tex* t : {&inteiro, &inteiroA, &orig, &fed, &fedAnt})
            t->Solta();
        fedAntValido = false;
        gpu.Memoria(depois, orc, ram);
        Log("memoria", Fmt("desligado: quadros soltos, rede mantida, VRAM do processo %llu -> %llu MB",
                           (unsigned long long)(antes >> 20), (unsigned long long)(depois >> 20)));
    }
    // o executavel escolhido no painel: o overlay conecta sozinho quando ele abrir, sem Ctrl+Shift+D (o que o usuario
    // desligou fica desligado)
    void ProcuraJogo()
    {
        static auto ultima = std::chrono::steady_clock::now();
        const auto agora = std::chrono::steady_clock::now();
        if (Ligado() || agora - ultima < std::chrono::seconds(1))
            return;
        ultima = agora;
        if (!exeEscolhido.empty())
            if (const DWORD pid = ProcessoDoExe(exeEscolhido, pidRecusado))
                if (HWND h = JanelaDoProcesso(pid))
                {
                    Log("app", Fmt("%s aberto (pid %lu): ligando", Utf8(exeEscolhido).c_str(), (unsigned long)pid));
                    Liga(h);
                    if (!Ligado())
                        pidRecusado = pid;
                    return;
                }
    }
    std::wstring exeEscolhido; // bin\jogo_escolhido.txt: fora do config (que muda com o perfil do jogo)
    void LeExeEscolhido() { exeEscolhido = Largo(LeTexto(pasta + L"\\jogo_escolhido.txt")); }
    void DefineExeEscolhido(const std::wstring& exe)
    {
        exeEscolhido = exe;
        pidRecusado = 0;
        if (FILE* f = _wfopen((pasta + L"\\jogo_escolhido.txt").c_str(), L"wb"))
        {
            const std::string t = Utf8(exe);
            fwrite(t.data(), 1, t.size(), f);
            fclose(f);
        }
        Log("app", exe.empty() ? std::string("exe esquecido") : "exe escolhido: " + Utf8(exe));
    }
    static HWND JanelaDoProcesso(DWORD pid)
    {
        struct Busca
        {
            DWORD pid;
            HWND achou;
        } b{pid, nullptr};
        EnumWindows(
            [](HWND h, LPARAM l) -> BOOL {
                auto* b = reinterpret_cast<Busca*>(l);
                DWORD p = 0;
                GetWindowThreadProcessId(h, &p);
                RECT r{};
                if (p == b->pid && IsWindowVisible(h) && !GetWindow(h, GW_OWNER) && GetClientRect(h, &r) &&
                    r.right - r.left >= 320 && r.bottom - r.top >= 200)
                {
                    b->achou = h;
                    return FALSE;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&b));
        return b.achou;
    }
    bool ResolveHdrVideo(HWND h, float& esc)
    {
        esc = 1.f;
        return MonitorHdr(gpu, h, esc);
    }
    bool AtualizaHdrVideo(HWND h)
    {
        const ULONGLONG agora = GetTickCount64();
        if (agora < proxCheckHdr)
            return false;
        proxCheckHdr = agora + 1000;
        float esc = escalaSdr;
        const bool desejaHdr = ResolveHdrVideo(h, esc) && !capFp16Negado;
        escalaSdr = esc;
        if (desejaHdr != hdr || (!hdr && cap.Hdr()))
        {
            zeraHistorico = true;
            cap.Inicia(h, desejaHdr);
            hdr = cap.Hdr();
            if (desejaHdr && !hdr)
                capFp16Negado = true;
            Log("app", hdr ? Fmt("HDR dinamico ativo: branco SDR = %.0f nits", esc * 80.f)
                           : std::string("HDR dinamico desligado (SDR)"));
            return true;
        }
        return false;
    }

    // tamanho em que a rede roda: altura escolhida no painel (360..2160), largura pela proporcao, pares
    void TamanhoRede(UINT fw, UINT fh, UINT& dw, UINT& dh) const
    {
        const UINT alvo = (UINT)std::clamp(sessao.alturaRede, 360, 2160);
        dh = std::min<UINT>(alvo & ~1u, 2176);
        dw = (UINT)std::lround(double(fw) * dh / std::max(1u, fh));
        dw = std::min<UINT>(std::max<UINT>(dw & ~1u, 2u), 3840);
    }

    void Garante(UINT fw, UINT fh)
    {
        if (!alternaAltura)
            sessao.alturaRede = cfg.alturaRede;
        UINT dw, dh;
        TamanhoRede(fw, fh, dw, dh);
        const DXGI_FORMAT fmtSaida = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R8G8B8A8_UNORM;
        const FormatosCor ff = FormatosAgora();
        if (inteiro.w == fw && inteiro.h == fh && fed.w == dw && fed.h == dh && saida.fmt == fmtSaida && inteiro.fmt == ff.inteiro &&
            (inteiroA.r != nullptr) == ff.alfaFora)
            return;
        formatos = ff;
        gpu.Espera();
        rede.Descarta(); // a resposta em voo e do tamanho antigo
        // a sessao HIP fica com os buffers de todo tamanho que ja rodou (2160p -> 720p seguia com 2,3 GB): so o Destroy devolve
        if (redeOk && fed.w && (fed.w != dw || fed.h != dh))
            RecriaSessaoRede();
        inteiro.Cria(gpu.dev.Get(), fw, fh, ff.inteiro, L"inteiro"); // a GPU parada: a textura velha sai antes de a nova entrar
        if (ff.alfaFora)
            inteiroA.Cria(gpu.dev.Get(), fw, fh, DXGI_FORMAT_R8_UNORM, L"inteiro: folga");
        else
            inteiroA.Solta();
        orig.Cria(gpu.dev.Get(), dw, dh, DXGI_FORMAT_R16G16B16A16_FLOAT, L"original no tamanho da rede");
        fed.Cria(gpu.dev.Get(), dw, dh, DXGI_FORMAT_R16G16B16A16_FLOAT, L"proxy (alimentado)", true, true);
        saida.Cria(gpu.dev.Get(), fw, fh, fmtSaida, L"saida");
        if (!dumpPasta.empty())
            saidaAnt.Cria(gpu.dev.Get(), fw, fh, fmtSaida, L"saida anterior", false);
        // o movimento e alocado no quadro que precisar dele (PrecisaMovimento), ja no tamanho novo
        fedAnt.Solta();
        fluxo.Libera();
        temporal.Garante(gpu.dev.Get(), dw, dh);
        temporal.Reinicia();
        zeraHistorico = true;
        Log("app", Fmt("janela %ux%u, rede %ux%u", fw, fh, dw, dh));
    }
    // Os formatos escolhidos no painel. A cor (quadro inteiro e o que o jogo exporta) e a edicao que vai para o jogo.
    // Quadro com realce (HDR): os UNORM cortariam acima de 1, a cor fica em float
    struct FormatosCor
    {
        DXGI_FORMAT inteiro, inteiroUav, inteiroSrv;
        bool alfaFora, srgb;
    };
    FormatosCor formatos{DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, false,
                         false};
    Tex inteiroA; // a folga do quadro inteiro quando ele nao tem alfa (R11G11B10_FLOAT)
    FormatosCor FormatosAgora() const
    {
        const DXGI_FORMAT f16 = DXGI_FORMAT_R16G16B16A16_FLOAT;
        return {f16, f16, f16, false, false};
    }
    void RecriaSessaoRede()
    {
        const auto t0 = std::chrono::steady_clock::now();
        rede.Encerra();
        SetEnvironmentVariableW(L"DLSS5_STYLE", std::to_wstring(std::clamp(cfg.ngx.modelo, 0, 2)).c_str());
        redeOk = rede.Inicia(gpu, PastaRede(), redePequenaAtiva);
        nivelAtual = -1;
        Log("rede", redeOk ? Fmt("sessao recriada para o tamanho novo em %.2f s",
                                 std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count())
                           : std::string("a rede nao subiu depois de mudar de tamanho"));
    }

    // ---- modo imagem (comparacao com as fotos da NVIDIA): um arquivo no lugar da captura, sem overlay ----
    ComPtr<ID3D12Resource> imagem;
    UINT imgW = 0, imgH = 0;
    DXGI_FORMAT imgFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    // ---- reproducao (--reproduz pasta): os quadros gravados (Ctrl+Shift+G) entram como entrada, um por quadro ----
    bool reproducao = false;
    std::wstring pastaReproducao;
    int quadrosReproducao = 0;
    ComPtr<ID3D12Resource> uploadReproducao;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpReproducao{};
    bool AbreReproducao(const std::wstring& p)
    {
        FILE* f = nullptr;
        _wfopen_s(&f, (p + L"\\meta.jsonl").c_str(), L"r");
        if (!f)
            return false;
        char linha[1024];
        std::string cab = fgets(linha, sizeof linha, f) ? linha : "";
        int n = 0;
        while (fgets(linha, sizeof linha, f))
            ++n;
        fclose(f);
        auto num = [&](const char* chave) {
            const auto i = cab.find(chave);
            return i == std::string::npos ? 0.0 : std::atof(cab.c_str() + i + strlen(chave));
        };
        imgW = UINT(num("\"rede_w\":"));
        imgH = UINT(num("\"rede_h\":"));
        if (!imgW || !imgH || !n)
            return false;
        hdr = num("\"hdr\":") > 0;
        escalaSdr = float(num("\"escala\":"));
        quadrosReproducao = n;
        pastaReproducao = p;
        reproducao = true;
        imgFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = imgW;
        rd.Height = imgH;
        rd.DepthOrArraySize = rd.MipLevels = 1;
        rd.Format = imgFmt;
        rd.SampleDesc.Count = 1;
        Ck(gpu.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                            IID_PPV_ARGS(&imagem)),
           "textura(reproducao)");
        UINT64 total = 0;
        gpu.dev->GetCopyableFootprints(&rd, 0, 1, 0, &fpReproducao, nullptr, nullptr, &total);
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        Ck(gpu.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                            IID_PPV_ARGS(&uploadReproducao)),
           "upload(reproducao)");
        Log("reproducao", Fmt("%d quadros %ux%u de %s", n, imgW, imgH, Utf8(p).c_str()));
        return true;
    }
    // carrega o quadro gravado i na textura de entrada (GPU ociosa)
    void CarregaQuadroReproducao(int i)
    {
        wchar_t arq[64];
        swprintf(arq, 64, L"\\%04d_orig.raw", i);
        FILE* f = nullptr;
        _wfopen_s(&f, (pastaReproducao + arq).c_str(), L"rb");
        if (!f)
            throw std::runtime_error("quadro gravado nao encontrado");
        unsigned char* m = nullptr;
        uploadReproducao->Map(0, nullptr, (void**)&m);
        for (UINT y = 0; y < imgH; ++y)
            fread(m + fpReproducao.Offset + size_t(y) * fpReproducao.Footprint.RowPitch, 1, size_t(imgW) * 8, f);
        uploadReproducao->Unmap(0, nullptr);
        fclose(f);
        Ck(al[0]->Reset(), "reset");
        Ck(cl[0]->Reset(al[0].Get(), nullptr), "list");
        Barreira(cl[0].Get(), imagem.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dst{imagem.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION src{uploadReproducao.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        src.PlacedFootprint = fpReproducao;
        cl[0]->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        Barreira(cl[0].Get(), imagem.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        cl[0]->Close();
        ID3D12CommandList* l[] = {cl[0].Get()};
        gpu.fila->ExecuteCommandLists(1, l);
        gpu.Espera();
    }
    float hdrSintetico = 0; // --hdr-sintetico <nits>: a foto vira scRGB como um jogo HDR entrega (luz linear x branco de papel)
    bool CarregaImagem(const std::wstring& arq)
    {
        ComPtr<IWICImagingFactory> f;
        ComPtr<IWICBitmapDecoder> dec;
        ComPtr<IWICBitmapFrameDecode> fr;
        ComPtr<IWICFormatConverter> conv;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) ||
            FAILED(f->CreateDecoderFromFilename(arq.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec)) ||
            FAILED(dec->GetFrame(0, &fr)) || FAILED(f->CreateFormatConverter(&conv)) ||
            FAILED(conv->Initialize(fr.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0,
                                    WICBitmapPaletteTypeCustom)) ||
            FAILED(conv->GetSize(&imgW, &imgH)))
        {
            Log("imagem", "nao consegui ler " + Utf8(arq));
            return false;
        }
        std::vector<unsigned char> px(size_t(imgW) * imgH * 4);
        Ck(conv->CopyPixels(nullptr, imgW * 4, UINT(px.size()), px.data()), "CopyPixels");
        UINT bpp = 4;
        if (hdrSintetico > 0)
        {
            // HDR sintetico: o SDR em luz linear x branco de papel em scRGB, como um jogo em HDR entrega
            const float esc = hdrSintetico / 80.f;
            std::vector<unsigned char> h(size_t(imgW) * imgH * 8);
            auto lin = [](float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); };
            for (size_t i = 0; i < size_t(imgW) * imgH; ++i)
            {
                float c[3];
                for (int k = 0; k < 3; ++k)
                    c[k] = lin(px[i * 4 + k] / 255.f);
                uint16_t* d = reinterpret_cast<uint16_t*>(&h[i * 8]);
                for (int k = 0; k < 3; ++k)
                    d[k] = DirectX::PackedVector::XMConvertFloatToHalf(c[k] * esc);
                d[3] = DirectX::PackedVector::XMConvertFloatToHalf(1.f);
            }
            px.swap(h);
            bpp = 8;
            imgFmt = DXGI_FORMAT_R16G16B16A16_FLOAT;
        }
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = imgW;
        rd.Height = imgH;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = imgFmt;
        rd.SampleDesc.Count = 1;
        Ck(gpu.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&imagem)),
           "textura(imagem)");
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 total = 0;
        gpu.dev->GetCopyableFootprints(&rd, 0, 1, 0, &fp, nullptr, nullptr, &total);
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> up;
        Ck(gpu.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                            IID_PPV_ARGS(&up)),
           "upload(imagem)");
        unsigned char* m = nullptr;
        up->Map(0, nullptr, (void**)&m);
        for (UINT y = 0; y < imgH; ++y)
            memcpy(m + fp.Offset + size_t(y) * fp.Footprint.RowPitch, px.data() + size_t(y) * imgW * bpp, size_t(imgW) * bpp);
        up->Unmap(0, nullptr);
        Ck(al[0]->Reset(), "reset");
        Ck(cl[0]->Reset(al[0].Get(), nullptr), "list");
        D3D12_TEXTURE_COPY_LOCATION dst{imagem.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION src{up.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        src.PlacedFootprint = fp;
        cl[0]->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        Barreira(cl[0].Get(), imagem.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        cl[0]->Close();
        ID3D12CommandList* l[] = {cl[0].Get()};
        gpu.fila->ExecuteCommandLists(1, l);
        gpu.Espera();
        hdr = hdrSintetico > 0;
        escalaSdr = hdr ? hdrSintetico / 80.f : 1.f;
        Log("imagem", Fmt("imagem %ux%u%s: %s", imgW, imgH, hdr ? " (HDR sintetico)" : "", Utf8(arq).c_str()));
        return true;
    }

    // ---- profundidade da rede: niveis de blocos residuais pulados (do mais barato de perder ao mais caro) ----
    // 0 = 71 blocos, 1 = 68, 2 = 63, 3 = 55, 4 = 47. O runtime (SetDynamicSkip) exige um bloco vivo em cada cadeia C32
    // (1..4, 66..69); o adaptador aceita a lista e so a reenvia, entao um nivel recusado nao avisa: o teto fica aqui.
    int NivelMaximo() const { return 4; }
    static std::vector<uint32_t> BlocosDoNivel(int n)
    {
        std::vector<uint32_t> v;
        auto faixa = [&](uint32_t a, uint32_t b) { for (uint32_t i = a; i <= b; ++i) v.push_back(i); };
        if (n >= 1 && n < 2)
            v = {42, 43, 46};
        if (n >= 2)
            faixa(40, 47);
        if (n >= 3)
            faixa(23, 30);
        if (n >= 4)
            faixa(31, 38);
        return v;
    }
    int nivelAtual = -1, nivelAlvo = 0, quadrosNoNivel = 0;
    bool redeSolta = false; // a rede foi solta pelo desligar (o painel nao avisa falha; Liga sobe de novo)
    void AjustaProfundidade(bool temMov)
    {
        // a rede pequena ja vem com os blocos dela (network-layout.txt); os niveis de profundidade sao da grande
        if (!rede.TemProfundidade() || redePequenaAtiva)
            return;
        if (temPulaTeste)
        {
            if (nivelAtual < 0 && !rede.DefineProfundidade(pulaTeste))
                Log("rede", "--pula recusado pelo runtime");
            nivelAtual = 99;
            return;
        }
        int alvo = std::clamp(cfg.profundidade, 0, NivelMaximo());
        if (cfg.profundidadeAuto && temMov && estat.valida)
        {
            // velocidade em pixels de uma rede de 1080 linhas
            const float v = estat.velocidade * 1080.f / float(std::max(1u, fed.h));
            const int pelaVelocidade = v < 3.f ? 0 : v < 8.f ? 1 : v < 16.f ? 2 : v < 32.f ? 3 : v < 64.f ? 4 : 5;
            alvo = std::min(std::max(alvo, pelaVelocidade), std::clamp(cfg.profundidadeMax, 0, NivelMaximo()));
        }
        // histerese: fica mais raso na hora; volta a fundo so depois de 8 quadros no mesmo nivel pedido
        if (alvo != nivelAlvo)
        {
            nivelAlvo = alvo;
            quadrosNoNivel = 0;
        }
        else
            ++quadrosNoNivel;
        const bool muda = nivelAtual < 0 || nivelAlvo > nivelAtual || (nivelAlvo < nivelAtual && quadrosNoNivel >= 8);
        if (!muda)
            return;
        if (rede.DefineProfundidade(BlocosDoNivel(nivelAlvo)))
            nivelAtual = nivelAlvo;
        else if (nivelAtual < 0)
            Log("rede", Fmt("profundidade %d recusada pelo runtime", nivelAlvo));
    }

    bool Quadro()
    {
        Captura::Quadro q;
        auto t0 = std::chrono::steady_clock::now();
        bool comMov = false, temMov = false;
        bool chegou = false, velha = false;
        bool retomouPendente = false;
        const D3D12_RESOURCE_STATES SRV =
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        ID3D12GraphicsCommandList* c = nullptr;
        if (redePendente)
        {
            if (!rede.EmVoo())
            {
                redePendente = false;
                return false;
            }
            bool pronto = rede.Chegou();
            if (!pronto)
            {
                const double emVooMs =
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tEnvio).count();
                if (emVooMs < 6000.0)
                    return false;
                static int ditosLenta = 0;
                if (ditosLenta++ < 10)
                    Log("rede", Fmt("rede em voo ha %.0f ms (VRAM cheia): liberando slot sem travar a tela", emVooMs));
                redePendente = false;
                return false;
            }
            else
            {
                rede.EsperaChegar();
                chegou = true;
                velha = quadroEnvio < quadroCorte;
            }
            q = qPendente;
            t0 = t0Pendente;
            comMov = pendenteComMov;
            temMov = pendenteTemMov;
            redePendente = false;
            retomouPendente = true;
            desc.Reinicia();
        }
        if (!retomouPendente)
        {
        if (imagem)
        {
            q.tex = imagem.Get();
            q.fmt = imgFmt;
            q.w = imgW;
            q.h = imgH;
            q.cercaValor = 0;
        }
        else
        {
            if (AtualizaHdrVideo(Alvo()))
                return false;
            if (cap.Pega(q))
            {
                ultimoQ = q;
                ultimoTex = q.tex;
            }
            else
            {
                // janela parada (navegador, menu, jogo pausado) nao entrega quadro novo: com um ajuste mexido, o ultimo
                // quadro volta a passar pela rede para o ajuste aparecer na hora, sem desligar e ligar o efeito
                if (!ultimoTex || GetTickCount64() > reprocessaAte)
                    return false;
                q = ultimoQ;
                q.tex = ultimoTex.Get();
                q.novoTamanho = false;
            }
        }
        t0 = std::chrono::steady_clock::now();
        RECT r{};
        if (!imagem && (IsIconic(Alvo()) || !Captura::RetanguloCliente(Alvo(), r)))
        {
            ov.Mostra(false);
            return false;
        }
        if (!imagem && !cap.Hdr())
            hdr = false;
        Garante(q.w, q.h);
        if (!imagem)
            ov.Posiciona(r, hdr, q.w, q.h);
        desc.Reinicia();

        // ---- lista 1: entrada ----
        Ck(al[0]->Reset(), "reset0");
        Ck(cl[0]->Reset(al[0].Get(), nullptr), "list0");
        c = cl[0].Get();
        if (q.cercaValor)
            Ck(gpu.fila->Wait(cap.Cerca(), q.cercaValor), "Wait(captura)");
        Barreira(c, q.tex, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        inteiro.Para(c, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // branco de papel: o do usuario em nits ou o branco SDR do Windows (HDR)
        float escK = cfg.brancoNits > 0.f ? cfg.brancoNits / 80.f : escalaSdr;
        escalaUsada = escK;
        UINT k[11] = {inteiro.w, inteiro.h, fed.w, fed.h, hdr ? 1u : 0u, 0, 0, 0, 0, 0, 0};
        // 1 = quadro BGRA8 (janela SDR) com o monitor em HDR: a cor e sRGB, nao scRGB
        const UINT entShader = (!imagem && hdr && q.fmt == DXGI_FORMAT_B8G8R8A8_UNORM) ? 1u : 0u;
        k[8] = (reproducao ? 1u : 0u) | (entShader << 1);
        memcpy(&k[5], &escK, 4);
        k[9] = formatos.alfaFora ? 1u : 0u;
        k[10] = formatos.srgb ? 1u : 0u;
        if (formatos.alfaFora)
            inteiroA.Para(c, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // (sem alfa fora o u1 nao e escrito)
        pInteiro.Roda(c, desc, gpu.dev.Get(), {{q.tex, q.fmt}},
                      {{inteiro.r.Get(), formatos.inteiroUav},
                       formatos.alfaFora ? std::pair<ID3D12Resource*, DXGI_FORMAT>{inteiroA.r.Get(), inteiroA.fmt}
                                         : std::pair<ID3D12Resource*, DXGI_FORMAT>{inteiro.r.Get(), formatos.inteiroUav}},
                      k, (inteiro.w + 7) / 8, (inteiro.h + 7) / 8);
        if (formatos.alfaFora)
            inteiroA.Para(c, SRV);
        inteiro.Para(c, SRV);
        orig.Para(c, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        fed.Para(c, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        pReduz.Roda(c, desc, gpu.dev.Get(), {{inteiro.r.Get(), formatos.inteiroSrv}},
                    {{orig.r.Get(), orig.fmt}, {fed.r.Get(), fed.fmt}}, k, (fed.w + 7) / 8, (fed.h + 7) / 8);
        orig.Para(c, SRV);
        fed.Para(c, SRV);
        Barreira(c, q.tex, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
        if (temMov && fedAntValido)
            fluxo.Estatisticas(c, desc, gpu.dev.Get(), fed, fedAnt);
        // A rede ve este quadro e responde nele mesmo, como a NVIDIA roda o DLSS 5: a rede dentro do quadro, a edicao do
        // proprio quadro, nada trazido de quadros velhos (todo rastro vinha de trazer a edicao de quadros atras, por mais
        // que o movimento fosse exato). O quadro vai para a tela depois da rede.
        const bool podeRede = redeOk && rede.Pronta() && cfg.modo != 1;
        // (com os slots da rede cheios -- VRAM cheia -- nada e enviado)
        bool envia = podeRede && !rede.Ocupada();
        if (envia)
        {
            AjustaProfundidade(temMov);
            CopiaParaRede(c, temMov);
        }
        Ck(c->Close(), "close0");
        ID3D12CommandList* l0[] = {c};
        gpu.fila->ExecuteCommandLists(1, l0);
        if (envia)
        {
            if (rede.Envia(gpu.cerca.Get(), gpu.Sinaliza(), ParamsDaRede()))
            {
                MarcaEnvio();
                const bool esperaAssincrona = !imagem && !reproducao && atraso < 0;
                if (esperaAssincrona)
                {
                    chegou = rede.Chegou();
                    if (!chegou)
                    {
                        qPendente = q;
                        t0Pendente = t0;
                        pendenteComMov = comMov;
                        pendenteTemMov = temMov;
                        redePendente = true;
                        return false;
                    }
                }
                else
                    chegou = rede.EsperaChegar(1000);
            }
        }
        else if (rede.EmVoo() && rede.Chegou())
        {
            rede.EsperaChegar();
            chegou = velha = true;
        }
        } // !retomouPendente
        if (chegou)
            Chegada();

        // ---- lista 2: edicao, composicao, apresentacao ----
        Ck(al[1]->Reset(), "reset1");
        Ck(cl[1]->Reset(al[1].Get(), nullptr), "list1");
        c = cl[1].Get();
        ParamsTemporal tp = cfg.temporal;
        tp.intensidade = cfg.ngx.intensidade;
        // resposta de um quadro anterior a um corte de cena e da cena velha: descartada
        const bool usa = chegou && !velha && cfg.modo != 1 && redeOk && quadroEnvio >= quadroCorte;
        Tex* edicao = ultimaEdicao =
            usa ? temporal.Edicao(c, desc, gpu.dev.Get(), orig, rede.Entrada(), rede.Resposta(), tp) : nullptr;
        if (usa)
        {
            // de volta ao estado em que a fila da rede pega
            rede.Entrada().Para(c, D3D12_RESOURCE_STATE_COMMON);
            rede.Resposta().Para(c, D3D12_RESOURCE_STATE_COMMON);
        }
        // gradacao do Model B/C (constantes do kernel da NVIDIA), escalada pelo tom local
        const float tg = std::clamp(cfg.ngx.tomLocal, 0.f, 2.f);
        float kExp = 0, kCon = 0, kSat = 0;
        if (cfg.ngx.modelo == 1)
            kExp = -0.10f * tg, kCon = -0.25f * tg, kSat = -0.10f * tg;
        else if (cfg.ngx.modelo == 2)
            kSat = -0.15f * tg;
        const bool grada = cfg.ngx.gradacao && cfg.ngx.modelo > 0;
        saida.Para(c, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        struct
        {
            UINT fw, fh, dw, dh;
            float forca;
            UINT modo;
            float divisao;
            UINT usaEdicao;
            UINT hdr;
            float escala, kExp, kCon, kSat;
            UINT grada, pad0, pad1;
            float satMatiz[6], luzMatiz[6];
            UINT usaMatiz, luz, alfaFora;
        } kc{inteiro.w,      inteiro.h,      fed.w, fed.h, edicao ? std::clamp(cfg.forca, 0.f, 2.f) : 0.f, (UINT)cfg.modo, cfg.divisao,
             edicao ? 1u : 0u, hdr ? 1u : 0u, escalaUsada, kExp, kCon, kSat, grada ? 1u : 0u,
             0u, 0u, {}, {}, cfg.matiz.Ativa() ? 1u : 0u, 0u, formatos.alfaFora ? 1u : 0u};
        static_assert(sizeof(kc) == 31 * 4, "constantes: o mesmo layout do cbuffer do CSCompoe");
        for (int i = 0; i < 6; ++i)
        {
            kc.satMatiz[i] = std::clamp(cfg.matiz.sat[i], -1.f, 1.f);
            kc.luzMatiz[i] = std::clamp(cfg.matiz.luz[i], -1.f, 1.f);
        }
        using Par = std::pair<ID3D12Resource*, DXGI_FORMAT>;
        const Par vazio{fed.r.Get(), fed.fmt};
        pCompoe.Roda(c, desc, gpu.dev.Get(),
                     {{inteiro.r.Get(), formatos.inteiroSrv},
                      vazio,
                      edicao ? Par{edicao->r.Get(), edicao->fmt} : vazio,
                      formatos.alfaFora ? Par{inteiroA.r.Get(), inteiroA.fmt} : vazio},
                     {{saida.r.Get(), saida.fmt}}, &kc, (saida.w + 7) / 8, (saida.h + 7) / 8);
        saida.Para(c, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (!dumpPasta.empty() && !(quadrosTeste > 0 && quadros + 1 >= (UINT64)quadrosTeste))
        {
            saidaAnt.Para(c, D3D12_RESOURCE_STATE_COPY_DEST);
            c->CopyResource(saidaAnt.r.Get(), saida.r.Get());
        }
        ID3D12Resource* bb = ov.Buffer();
        RECT rv{};
        const bool visivel = !retomouPendente || imagem || (!IsIconic(Alvo()) && Captura::RetanguloCliente(Alvo(), rv));
        const bool apresenta = !imagem && visivel && bb && ov.Largura() == saida.w && ov.Altura() == saida.h;
        if (!imagem && !visivel)
            ov.Mostra(false);
        if (apresenta)
        {
            Barreira(c, bb, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
            saida.Para(c, D3D12_RESOURCE_STATE_COPY_SOURCE);
            c->CopyResource(bb, saida.r.Get());
            Barreira(c, bb, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
        }
        if (!dumpPasta.empty() && quadrosTeste > 0 && quadros + 1 >= (UINT64)quadrosTeste)
        {
            ultimoTemMov = temMov; // o ultimo quadro do dump: fedAnt guarda o anterior
            fedAntValido = false;
        }
        else if (fedAnt.r && (temMov || !dumpPasta.empty()))
        {
            // so quem le: as estatisticas do movimento no proximo quadro e o dump (antes copiava com o movimento desligado, sem leitor)
            fed.Para(c, D3D12_RESOURCE_STATE_COPY_SOURCE);
            fedAnt.Para(c, D3D12_RESOURCE_STATE_COPY_DEST);
            c->CopyResource(fedAnt.r.Get(), fed.r.Get());
            fed.Para(c, SRV);
            fedAntValido = true;
        }
        else
            fedAntValido = false;
        Ck(c->Close(), "close1");
        ID3D12CommandList* l1[] = {c};
        gpu.fila->ExecuteCommandLists(1, l1);
        const UINT64 fim = gpu.Sinaliza();
        if (apresenta)
        {
            ov.Apresenta();
            ov.Mostra(true);
        }
        gpu.EsperaValor(fim);
        VigiaMemoria();
        estat = temMov ? fluxo.LeEstatisticas() : Fluxo::Estat{};
        if (!comMov && fedAnt.r)
        {
            // o movimento deixou de ser usado (historico desligado, saiu da exibicao "Movimento", fim da gravacao): a
            // GPU ja terminou este quadro, a VRAM volta
            fedAnt.Solta();
            fluxo.Libera();
        }
        if (estat.valida && estat.semConfianca > 0.88f)
        {
            // corte de cena (o shader ja limpou este quadro): historico e grade da cena velha saem; a resposta em voo,
            // se foi enviada antes deste quadro, e descartada quando chegar; a rede roda logo na cena nova
            temporal.Reinicia();
            zeraHistorico = true;
            quadroCorte = quadros;
            if (cortes++ % 50 == 0)
                Log("tempo", Fmt("corte de cena no quadro %llu (confianca %.2f)", (unsigned long long)quadros,
                                 1.0 - estat.semConfianca));
        }
        if (gravaEm > 0 && quadros + 1 == (UINT64)gravaEm)
            IniciaGravacao(); // --grava-em N (testes): grava a partir do quadro N
        if (gravando > 0)
            GravaQuadro(usa, temMov, edicao);
        if (usa)
        {
            desdeRede = 0;
            ++quadrosComRede;
        }
        else
            ++desdeRede;
        if ((quadrosComRede == 3 || quadros % 300 == 0) && usa)
            Log("rede", rede.Status());
        ++quadros;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        somaMs += ms;
        maxMs = std::max(maxMs, ms);
        {
            const auto agora = std::chrono::steady_clock::now();
            const double dt = std::chrono::duration<double>(agora - marcaFps).count();
            if (dt >= 0.5)
            {
                fps = double(quadros - quadrosMarca) / dt;
                marcaFps = agora;
                quadrosMarca = quadros;
            }
            if (quadros == 3)
                msMedio = ms;
            else if (quadros > 3)
                msMedio = msMedio > 0.0 ? msMedio * 0.95 + ms * 0.05 : ms;
        }
        if (quadros % 60 == 0)
        {
            Log("tempo", Fmt("quadros %llu: media %.2f ms, pior %.2f ms (captura -> overlay) | resposta da rede em %.0f%% "
                             "dos quadros, %.1f quadros / %.1f ms depois do envio | confianca %.3f, luz %.4f, vel %.1f px | "
                             "%.1f fps",
                             (unsigned long long)quadros, somaMs / 60.0, maxMs,
                             100.0 * double(quadrosComRede - comRedeMarca) / 60.0,
                             chegadas ? somaAtrasoQ / chegadas : 0.0, chegadas ? somaAtrasoMs / chegadas : 0.0,
                             1.0 - estat.semConfianca, estat.mudancaLuz, estat.velocidade, fps));
            fracaoRede = double(quadrosComRede - comRedeMarca) / 60.0;
            comRedeMarca = quadrosComRede;
            somaMs = maxMs = 0;
            somaAtrasoQ = somaAtrasoMs = 0;
            chegadas = 0;
        }
        return true;
    }
    // ---- rede na fila propria ----
    int atraso = -1;         // -1 ao vivo; 0 imagem e reproducao (testes: o jogo nao espera a edicao, nada e pulado)
    bool redePendente = false;
    Captura::Quadro qPendente{};
    std::chrono::steady_clock::time_point t0Pendente;
    bool pendenteComMov = false, pendenteTemMov = false;
    bool RedePendente() const { return redePendente; }
    void SoltaPendente(bool esperaGpu = false)
    {
        if (!redePendente)
            return;
        if (rede.EmVoo())
        {
            if (rede.Chegou() || (esperaGpu && rede.EsperaChegar(200)))
                rede.Descarta();
        }
        redePendente = false;
    }
    UINT64 quadroEnvio = 0;  // o quadro do ultimo envio
    bool jaEnviou = false;   // quadroEnvio ja e de um envio (o primeiro pode ser o quadro 0)
    UINT64 quadroCorte = 0;  // ultimo corte de cena: respostas enviadas antes dele sao da cena velha
    UINT64 cortes = 0;
    std::chrono::steady_clock::time_point tEnvio;
    double somaAtrasoQ = 0, somaAtrasoMs = 0;
    int chegadas = 0;
    void CopiaParaRede(ID3D12GraphicsCommandList* c, bool temMov)
    {
        rede.CopiaEntrada(c, fed);
        if (HistoricoRede())
            GuiasDaRede(c, temMov);
    }
    // guias do historico da propria rede para o envio deste quadro (Rede::Envia as repassa ao runtime): a rede viu o
    // quadro anterior se ele foi enviado, e o movimento do quadro e o caminho ate ele
    void GuiasDaRede(ID3D12GraphicsCommandList* c, bool temMov)
    {
        const D3D12_RESOURCE_STATES SRV =
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        if (zeraHistorico)
            rede.ZeraHistorico();
        rede.GaranteGuias(fed.w, fed.h);
        UINT modo = 2; // sem historico
        Tex* fonte = nullptr;
        if (jaEnviou && quadros == quadroEnvio + 1)
        {
            if (temMov)
                modo = 1, fonte = &fluxo.Movimento();
            else
                modo = 0; // sem movimento (modo imagem): parado
        }
        Tex& gm = rede.GuiaMov();
        Tex& gp = rede.GuiaProf();
        const auto antesF = fonte ? fonte->estado : D3D12_RESOURCE_STATE_COMMON;
        const auto antesFed = fed.estado;
        if (fonte)
            fonte->Para(c, SRV);
        fed.Para(c, SRV); // no lugar da fonte que falta (o shader nao a le)
        gm.Para(c, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        gp.Para(c, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const UINT k[4] = {gm.w, gm.h, modo, 0u};
        pGuias.Roda(c, desc, gpu.dev.Get(), {{fonte ? fonte->r.Get() : fed.r.Get(), fonte ? fonte->fmt : fed.fmt}},
                    {{gm.r.Get(), gm.fmt}, {gp.r.Get(), gp.fmt}}, k, (gm.w + 7) / 8, (gm.h + 7) / 8);
        gm.Para(c, D3D12_RESOURCE_STATE_COMMON); // a fila da rede pega daqui
        gp.Para(c, D3D12_RESOURCE_STATE_COMMON);
        if (fonte)
            fonte->Para(c, antesF);
        fed.Para(c, antesFed);
        // o movimento vai sempre, tambem no modo 2 (NaN em tudo: o runtime descarta o historico em vez de usa-lo parado)
        rede.UsaGuias(true, false);
    }
    void MarcaEnvio()
    {
        quadroEnvio = quadros;
        jaEnviou = true;
        zeraHistorico = false;
        tEnvio = std::chrono::steady_clock::now();
    }
    // a resposta chegou (GPU da rede terminou): confere e libera o trabalho no runtime (a resposta e copia nossa)
    void Chegada()
    {
        const double atrasoMs =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tEnvio).count();
        somaAtrasoQ += double(quadros - quadroEnvio);
        somaAtrasoMs += atrasoMs;
        ++chegadas;
        rede.Aposenta();
        const Tex& r = rede.Resposta();
        if (quadrosComRede == 0)
            Log("rede", Fmt("resposta %ux%u formato %d", r.w, r.h, (int)r.fmt));
        if (r.w != fed.w || r.h != fed.h)
        {
            Log("rede", "resposta fora do formato esperado: desligando a rede");
            redeOk = false;
        }
    }
    // resposta pronta sem quadro novo para recebe-la (jogo pausado ou em menu, fora de foco, overlay desligado): libera a rede.
    // E de um quadro velho e nao entra em nenhum; sem isto a rede ficava "em voo" ate o proximo quadro do jogo
    void RecolheRedeSemQuadro()
    {
        if (redePendente)
            return;
        if (rede.EmVoo() && rede.Chegou())
            rede.Descarta();
    }
    double somaMs = 0, maxMs = 0;
    UINT64 comRedeMarca = 0;
    double fracaoRede = 1;
    bool ultimoTemMov = false;
    Fluxo::Estat estat;
    UINT desdeRede = 0;

    // ---- memoria de video: o uso deste processo contra o orcamento que o Windows da a ele ----
    // So mostra e registra. Acima do orcamento (pico do jogo, jogo pesado) o Windows move para a RAM o que estiver menos
    // em uso; a rede segue rodando (antes ela era desligada de vez depois de 2 s acima do orcamento, e desligava em todo
    // pico). A parte do overlay (texturas dele) e a do resto (rede, runtime HIP, captura) aparecem separadas.
    double texListadas = -1;       // o total da ultima lista de texturas no registro
    std::string memoriaTexto;      // linha do painel
    std::string emergenciaMemoria; // aviso de VRAM acima do orcamento ("" = dentro)
    std::chrono::steady_clock::time_point marcaMemoria{}, registroMemoria{};
    void VigiaMemoria()
    {
        const auto agora = std::chrono::steady_clock::now();
        if (agora - marcaMemoria < std::chrono::milliseconds(250))
            return;
        marcaMemoria = agora;
        UINT64 uso = 0, orcamento = 0, naRam = 0;
        if (!gpu.Memoria(uso, orcamento, naRam))
            return;
        const double mb = 1024.0 * 1024.0, gb = mb * 1024.0;
        const double tex = double(Tex::BytesVivos());
        memoriaTexto = Fmt("VRAM do overlay %.2f de %.2f GB (orçamento): rede e runtime %.2f, texturas %.2f  ·  na RAM %.2f GB",
                           uso / gb, orcamento / gb, std::max(0.0, double(uso) - tex) / gb, tex / gb, naRam / gb);
        if (agora - registroMemoria >= std::chrono::seconds(5))
        {
            registroMemoria = agora;
            Log("memoria", Fmt("VRAM do processo %.0f MB (texturas do overlay %.0f MB), orcamento %.0f MB, memoria de video "
                               "na RAM %.0f MB",
                               uso / mb, tex / mb, orcamento / mb, naRam / mb));
            if (tex != texListadas)
            {
                texListadas = tex;
                Log("memoria", "texturas do overlay: " + Tex::ListaVivas());
            }
        }
        emergenciaMemoria = orcamento && uso > orcamento
                                ? Fmt("VRAM acima do orçamento (%.2f de %.2f GB): o Windows move o excedente para a RAM. "
                                      "A rede continua; se o fps cair, use a rede pequena ou um tamanho menor.",
                                      uso / gb, orcamento / gb)
                                : std::string();
    }
    UINT64 quadrosComRede = 0;
    Tex* ultimaEdicao = nullptr;

    void GravaSaida(const std::wstring& arq) { GravaTex(saida, arq, hdr ? 8 : 4); }

    void Painel_()
    {
        if (!comPainel)
            return;
        EstadoPainel e;
        e.placa = gpu.nome;
        e.redeOk = redeSolta || (redeOk && rede.Pronta());
        if (Ligado())
        {
            wchar_t t[256] = {};
            GetWindowTextW(Alvo(), t, 256);
            e.alvo = t[0] ? t : L"(sem titulo)";
            e.janelaW = inteiro.w;
            e.janelaH = inteiro.h;
            e.redeW = fed.w;
            e.redeH = fed.h;
            e.msMedio = msMedio;
            e.fps = fps; // os quadros processados pela rede
            e.fracaoRede = fracaoRede;
        }
        e.memoria = memoriaTexto;
        e.historicoRede.clear();
        if (temporalSessao == 1)
            e.historicoRede = rede.TemGuias() ? "Em uso: com o movimento do fluxo óptico."
                                              : "Ligado, mas o runtime não tem LmxxfNrSetHistoryGuides: o histórico fica "
                                                "parado (sem movimento). Recompile o runtime deste branch.";
        if (cfg.ModoHistorico() != temporalSessao)
            e.historicoRede += (e.historicoRede.empty() ? "" : " ") + std::string("A mudança vale ao reabrir o programa.");
        e.avisoMemoria = emergenciaMemoria;
        if (const double ms = rede.MsEmVoo(); ms > 2000.0)
            // so o medido: a GPU ainda nao devolveu a resposta (a memoria de video na RAM esta na linha de cima do painel)
            e.avisoMemoria = Fmt("A rede está há %.0f s sem terminar um quadro (a GPU ainda não devolveu a resposta).", ms / 1000.0) +
                             (emergenciaMemoria.empty() ? std::string() : " " + emergenciaMemoria);
        e.exe = Utf8(exeAlvo);
        painel.DicaBandeja(Ligado() && !exeAlvo.empty() ? L"DLSS 5 Overlay - " + exeAlvo : L"DLSS 5 Overlay - sem jogo");
        e.perfis.clear();
        for (const auto& n : Perfis()) // relida do disco so depois de uma mudanca
            e.perfis.push_back(Utf8(n));
        e.perfilJogo = Utf8(perfilJogo);
        e.perfilBase = Utf8(perfilBase);
        e.perfilAlterado = configArq.empty() && cfg.Texto() != textoSalvo;
        e.perfilExiste = !perfilJogo.empty() && Existe(PerfilArq(perfilJogo));
        e.historicoAtivo = temporalSessao == 1;
        e.exeEscolhido = exeEscolhido.empty() ? std::string() : Utf8(exeEscolhido.substr(exeEscolhido.find_last_of(L"\\/") + 1));
        const AcoesPainel a = painel.Quadro(cfg, e);
        // perfis (na ordem: salvar antes de carregar, para o "salvar e carregar")
        if (a.perfilSalvar)
            SalvaPerfil();
        if (a.carregarPadrao)
            CarregaDe(L"");
        if (!a.perfilCarregar.empty())
            CarregaDe(NomeValido(Largo(a.perfilCarregar)));
        if (!a.perfilApagar.empty())
            ApagaPerfil(NomeValido(Largo(a.perfilApagar)));
        if (!a.perfilRenomear.empty())
            RenomeiaPerfilJogo(NomeValido(Largo(a.perfilRenomear)));

        if (a.redefinir)
        {
            AplicaConfig(Config{});
            Log("app", "ajustes redefinidos para os padroes");
        }
        if (!a.exeNovo.empty())
            DefineExeEscolhido(a.exeNovo);
        if (a.exeEsquecer)
            DefineExeEscolhido(L"");
        if (a.ligar)
            Liga(a.ligar);
        if (a.desligar)
            Desliga();
        if (a.mexeu)
            reprocessaAte = GetTickCount64() + 600; // a rede responde em quadros seguintes: segura a repeticao um pouco
        if (a.aplicaRede && Ligado())
            IniciaSessao(); // o tamanho e a rede do painel valem ja

        if (a.zeraHistorico)
        {
            zeraHistorico = true;
            temporal.Reinicia();
        }
        if (a.ocultaMudou)
            ov.OcultaDeGravacoes(cfg.ocultaDeGravacoes);
        if (a.sair)
            PostQuitMessage(0);
    }

    // grava uma textura crua (bpp bytes por pixel) para conferencia
    // ---- gravacao (Ctrl+Shift+G): os proximos quadros em bruto, no tamanho da rede, para analise fora do jogo ----
    // Por quadro: original (RGBA16F), edicao exibida (RGBA16F; so vale nos quadros com rede), movimento (RG16F, pixels
    // ate o quadro anterior) e confianca (R16F). meta.jsonl diz quais quadros tiveram
    // rede; config.json e o config em uso. Escrita numa thread; ~6 GB no maximo por gravacao.
    int gravando = 0, gravados = 0;
    std::wstring pastaGravacao;
    FILE* metaGravacao = nullptr;
    std::thread escritor;
    std::mutex mxEscrita;
    std::condition_variable cvEscrita;
    std::deque<std::pair<std::wstring, std::vector<unsigned char>>> filaEscrita;
    bool fimEscrita = false;
    struct Leitura
    {
        ComPtr<ID3D12Resource> rb;
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 total = 0;
    };
    Leitura leituras[4];

    void IniciaGravacao()
    {
        if (gravando > 0 || !orig.r)
        {
            Log("gravacao", gravando > 0 ? "ja gravando" : "nada para gravar (ligue o overlay no jogo)");
            return;
        }
        const double porQuadro = double(fed.w) * fed.h * (8 + 8 + 4 + 2);
        gravando = std::clamp(int(6e9 / porQuadro), 8, 240);
        gravados = 0;
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t nome[64];
        swprintf(nome, 64, L"%04u%02u%02u_%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        pastaGravacao = pasta + L"\\gravacoes\\" + nome;
        CreateDirectoryW((pasta + L"\\gravacoes").c_str(), nullptr);
        CreateDirectoryW(pastaGravacao.c_str(), nullptr);
        cfg.Salva(pastaGravacao + L"\\config.json");
        _wfopen_s(&metaGravacao, (pastaGravacao + L"\\meta.jsonl").c_str(), L"w");
        if (metaGravacao)
            fprintf(metaGravacao,
                    "{\"rede_w\":%u,\"rede_h\":%u,\"janela_w\":%u,\"janela_h\":%u,\"hdr\":%d,\"escala\":%.4f,"
                    "\"arquivos\":{\"orig\":\"RGBA16F\",\"edicao\":\"RGBA16F\",\"mov\":\"RG16F\","
                    "\"conf\":\"R16F\"},\"quadros\":%d}\n",
                    fed.w, fed.h, inteiro.w, inteiro.h, hdr ? 1 : 0, escalaUsada, gravando);
        if (!escritor.joinable())
            escritor = std::thread([this] {
                for (;;)
                {
                    std::pair<std::wstring, std::vector<unsigned char>> item;
                    {
                        std::unique_lock<std::mutex> lk(mxEscrita);
                        cvEscrita.wait(lk, [&] { return fimEscrita || !filaEscrita.empty(); });
                        if (filaEscrita.empty())
                            return;
                        item = std::move(filaEscrita.front());
                        filaEscrita.pop_front();
                    }
                    cvEscrita.notify_all();
                    FILE* f = nullptr;
                    _wfopen_s(&f, item.first.c_str(), L"wb");
                    if (f)
                    {
                        fwrite(item.second.data(), 1, item.second.size(), f);
                        fclose(f);
                    }
                }
            });
        MessageBeep(MB_OK);
        Log("gravacao", Fmt("gravando %d quadros (rede %ux%u) em %s", gravando, fed.w, fed.h, Utf8(pastaGravacao).c_str()));
    }

    // copia as texturas do quadro (GPU ja ociosa) e entrega os bytes a thread de escrita
    void GravaQuadro(bool comRede, bool comMov, Tex* edicaoExibida)
    {
        // sem edicao exibida o orig serve so de textura para a copia: o arquivo da edicao sai zerado
        Tex* tex[4] = {&orig, edicaoExibida ? edicaoExibida : &orig, &fluxo.Movimento(), &fluxo.Confianca()};
        const UINT bpp[4] = {8, 8, 4, 2};
        const wchar_t* nomes[4] = {L"orig", L"edicao", L"mov", L"conf"};
        const std::vector<int> quais = {0, 1, 2, 3};
        Ck(al[0]->Reset(), "reset");
        Ck(cl[0]->Reset(al[0].Get(), nullptr), "list");
        for (const int i : quais)
        {
            Leitura& L = leituras[i];
            const auto d = tex[i]->r->GetDesc();
            UINT64 total = 0;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
            gpu.dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &total);
            if (!L.rb || L.total != total)
            {
                D3D12_HEAP_PROPERTIES hp{};
                hp.Type = D3D12_HEAP_TYPE_READBACK;
                D3D12_RESOURCE_DESC bd{};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = total;
                bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                L.rb.Reset();
                Ck(gpu.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                    IID_PPV_ARGS(&L.rb)),
                   "readback(gravacao)");
                L.total = total;
            }
            L.fp = fp;
            tex[i]->Para(cl[0].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst{L.rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            dst.PlacedFootprint = fp;
            D3D12_TEXTURE_COPY_LOCATION src{tex[i]->r.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            cl[0]->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        cl[0]->Close();
        ID3D12CommandList* l[] = {cl[0].Get()};
        gpu.fila->ExecuteCommandLists(1, l);
        gpu.Espera();
        for (const int i : quais)
        {
            Leitura& L = leituras[i];
            std::vector<unsigned char> b(size_t(tex[i]->w) * tex[i]->h * bpp[i]);
            // sem edicao exibida (antes da 1a resposta, depois de um corte de cena) a "edicao" gravada e zero
            if (i != 1 || edicaoExibida)
            {
                unsigned char* p = nullptr;
                L.rb->Map(0, nullptr, (void**)&p);
                for (UINT y = 0; y < tex[i]->h; ++y)
                    memcpy(b.data() + size_t(y) * tex[i]->w * bpp[i],
                           p + L.fp.Offset + size_t(y) * L.fp.Footprint.RowPitch, size_t(tex[i]->w) * bpp[i]);
                L.rb->Unmap(0, nullptr);
            }
            wchar_t arq[96];
            swprintf(arq, 96, L"\\%04d_%s.raw", gravados, nomes[i]);
            std::unique_lock<std::mutex> lk(mxEscrita);
            cvEscrita.wait(lk, [&] { return filaEscrita.size() < 24; }); // segura o overlay se o disco nao der conta
            filaEscrita.emplace_back(pastaGravacao + arq, std::move(b));
            lk.unlock();
            cvEscrita.notify_all();
        }
        if (metaGravacao)
            fprintf(metaGravacao, "{\"q\":%d,\"rede\":%d,\"mov\":%d,\"t_ms\":%.3f}\n", gravados,
                    comRede ? 1 : 0, comMov ? 1 : 0,
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count());
        ++gravados;
        if (--gravando == 0)
        {
            if (metaGravacao)
                fclose(metaGravacao), metaGravacao = nullptr;
            MessageBeep(MB_ICONASTERISK);
            Log("gravacao", Fmt("gravacao terminada: %d quadros em %s", gravados, Utf8(pastaGravacao).c_str()));
        }
    }

    void EncerraGravacao()
    {
        if (metaGravacao)
            fclose(metaGravacao), metaGravacao = nullptr;
        {
            std::lock_guard<std::mutex> lk(mxEscrita);
            fimEscrita = true;
        }
        cvEscrita.notify_all();
        if (escritor.joinable())
            escritor.join(); // termina de escrever o que ja estava na fila
    }

    void GravaTex(Tex& t, const std::wstring& arq, UINT bpp)
    {
        if (!t.r)
            return; // textura que esta sessao nao criou (ex.: o quadro anterior sem historico)
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT64 total = 0;
        const auto d = t.r->GetDesc();
        gpu.dev->GetCopyableFootprints(&d, 0, 1, 0, &fp, nullptr, nullptr, &total);
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> rb;
        Ck(gpu.dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                            IID_PPV_ARGS(&rb)),
           "readback");
        Ck(al[0]->Reset(), "reset");
        Ck(cl[0]->Reset(al[0].Get(), nullptr), "list");
        t.Para(cl[0].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dst{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION src{t.r.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        cl[0]->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        cl[0]->Close();
        ID3D12CommandList* l[] = {cl[0].Get()};
        gpu.fila->ExecuteCommandLists(1, l);
        gpu.Espera();
        unsigned char* p = nullptr;
        rb->Map(0, nullptr, (void**)&p);
        FILE* f = nullptr;
        _wfopen_s(&f, arq.c_str(), L"wb");
        if (f)
        {
            for (UINT y = 0; y < t.h; ++y)
                fwrite(p + fp.Offset + size_t(y) * fp.Footprint.RowPitch, 1, size_t(t.w) * bpp, f);
            fclose(f);
        }
        rb->Unmap(0, nullptr);
        Log("teste", Fmt("gravado %ux%u: %s", t.w, t.h, Utf8(arq).c_str()));
    }
};

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int)
{
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    App app;
    std::wstring alvoTitulo, imagemArq;
    bool teclasTeste = false, ignoraFoco = false;
    int cicloSeg = 0, cicloVezes = 0; // --cicla <s> <n>: desliga/liga o alvo n vezes, a cada s segundos, e registra a memoria
    HWND alvoCiclo = nullptr;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (!wcscmp(argv[i], L"--alvo"))
            alvoTitulo = argv[++i];
        else if (!wcscmp(argv[i], L"--teclas-teste"))
            teclasTeste = true; // testes com outro overlay aberto: atalhos Ctrl+Shift+F5..F10
        else if (!wcscmp(argv[i], L"--ignora-foco"))
            ignoraFoco = true; // testes com o PC em uso: roda sem a janela do jogo em primeiro plano
        else if (!wcscmp(argv[i], L"--cicla") && i + 2 < argc)
        {
            cicloSeg = _wtoi(argv[++i]);
            cicloVezes = _wtoi(argv[++i]);
        }
        else if (!wcscmp(argv[i], L"--grava-em"))
            app.gravaEm = _wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"--quadros"))
            app.quadrosTeste = _wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"--grava"))
            app.gravaArquivo = argv[++i];
        else if (!wcscmp(argv[i], L"--dump"))
            app.dumpPasta = argv[++i];
        else if (!wcscmp(argv[i], L"--runtime"))
            app.pastaRuntime = argv[++i];
        else if (!wcscmp(argv[i], L"--hdr-sintetico"))
            app.hdrSintetico = float(_wtof(argv[++i]));
        else if (!wcscmp(argv[i], L"--troca-rede"))
            app.trocaRedeNoQuadro = _wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"--alterna"))
            app.alternaAltura = _wtoi(argv[++i]);
        else if (!wcscmp(argv[i], L"--pula"))
        {
            app.temPulaTeste = true;
            for (wchar_t* t = argv[++i]; *t;)
            {
                wchar_t* f = nullptr;
                const unsigned long a = wcstoul(t, &f, 10), b = *f == L'-' ? wcstoul(f + 1, &f, 10) : a;
                for (unsigned long k = a; k && k <= b; ++k)
                    app.pulaTeste.push_back(uint32_t(k));
                t = *f ? f + 1 : f;
            }
        }
        else if (!wcscmp(argv[i], L"--imagem"))
            imagemArq = argv[++i];
        else if (!wcscmp(argv[i], L"--reproduz"))
            app.pastaReproducao = argv[++i];
        else if (!wcscmp(argv[i], L"--config"))
            app.configArq = argv[++i];
    }
    for (int i = 1; i < argc; ++i)
        if (!wcscmp(argv[i], L"--sem-painel"))
            app.comPainel = false;
    if (!imagemArq.empty() || !app.pastaReproducao.empty())
        app.comPainel = false;
    // imagem e reproducao: testes deterministicos (o jogo nao espera a edicao, nenhum quadro e pulado)
    app.atraso = (!imagemArq.empty() || !app.pastaReproducao.empty()) ? 0 : -1;
    // tela de abertura ja (a rede leva de 2 a 30 s para carregar); fora dos modos de teste
    Abertura abertura;
    if (imagemArq.empty() && app.pastaReproducao.empty() && app.quadrosTeste == 0)
    {
        abertura.Mostra(GetModuleHandleW(nullptr));
        app.abertura = &abertura;
    }
    try
    {
        app.Inicia();
        app.abertura = nullptr;
        abertura.Fecha();
    }
    catch (const std::exception& e)
    {
        app.abertura = nullptr;
        abertura.Fecha();
        Log("erro", e.what());
        // modos de teste (imagem, reproducao, --quadros): so o log e o codigo de saida, nunca uma janela modal que
        // prende o processo e aparece na tela de quem esta usando o PC
        if (imagemArq.empty() && app.pastaReproducao.empty() && app.quadrosTeste == 0)
            MessageBoxA(nullptr, e.what(), "DLSS5 Overlay", MB_ICONERROR);
        return 1;
    }
    // reproducao: os quadros gravados pelo pipeline inteiro, gravando a saida de cada um (bin\gravacoes\<data_hora>)
    if (!app.pastaReproducao.empty())
    {
        int codigo = 0;
        try
        {
            if (!app.AbreReproducao(app.pastaReproducao))
                codigo = 2;
            else
            {
                const int n = app.quadrosTeste > 0 ? std::min(app.quadrosTeste, app.quadrosReproducao) : app.quadrosReproducao;
                for (int i = 0; i < n; ++i)
                {
                    app.CarregaQuadroReproducao(i);
                    if (i == 0)
                    {
                        app.Quadro(); // cria os recursos no tamanho gravado
                        app.IniciaGravacao();
                        app.gravando = n - 1;
                        continue;
                    }
                    app.Quadro();
                }
                app.gpu.Espera();
            }
        }
        catch (const std::exception& e)
        {
            Log("erro", e.what());
            codigo = 3;
        }
        app.Encerra();
        return codigo;
    }
    // modo imagem: N quadros da mesma foto pelo pipeline inteiro (o acumulo temporal assenta) e grava a saida
    if (!imagemArq.empty())
    {
        int codigo = 0;
        try
        {
            if (!app.CarregaImagem(imagemArq))
                codigo = 2;
            else
            {
                const int n = app.quadrosTeste > 0 ? app.quadrosTeste : 8;
                double soma = 0;
                int contados = 0;
                for (int i = 0; i < n; ++i)
                {
                    if (i == app.trocaRedeNoQuadro)
                    {
                        app.cfg.redePequena = !app.cfg.redePequena;
                        app.IniciaSessao(); // como religar: recria a rede
                    }
                    const int alturaBase = app.cfg.alturaRede;
                    if (app.alternaAltura && (i / 4) % 2)
                        app.cfg.alturaRede = app.alternaAltura;
                    app.sessao.alturaRede = app.cfg.alturaRede; // o teste troca a altura sem religar
                    const auto t = std::chrono::steady_clock::now();
                    app.Quadro();
                    app.gpu.Espera(); // tempo de GPU (rede inclusa), nao so o de envio
                    if (app.alternaAltura)
                    {
                        UINT64 uso = 0, orcamento = 0, naRam = 0;
                        app.gpu.Memoria(uso, orcamento, naRam);
                        Log("imagem", Fmt("quadro %d altura %d: %.2f ms, VRAM %llu MB", i, app.cfg.alturaRede,
                                          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(),
                                          (unsigned long long)(uso >> 20)));
                        app.cfg.alturaRede = alturaBase;
                        app.sessao.alturaRede = alturaBase;
                    }
                    if (i >= 2)
                        soma += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count(),
                            ++contados;
                }
                Log("imagem", Fmt("tempo medio por quadro: %.2f ms (%d quadros, profundidade %d)",
                                  contados ? soma / contados : 0.0, contados, app.nivelAtual));
                if (!app.gravaArquivo.empty())
                    app.GravaSaida(app.gravaArquivo);
                if (!app.dumpPasta.empty())
                {
                    app.GravaTex(app.orig, app.dumpPasta + L"\\orig.f16", 8);
                    app.GravaTex(app.fed, app.dumpPasta + L"\\proxy.f16", 8);
                    app.GravaTex(app.saida, app.dumpPasta + L"\\saida.rgba", app.hdr ? 8 : 4);
                    if (app.ultimaEdicao)
                        app.GravaTex(*app.ultimaEdicao, app.dumpPasta + L"\\edicao.f16", 8);
                    if (Tex& rr = const_cast<Tex&>(app.rede.Resposta()); rr.r)
                    {
                        const UINT bppR = rr.fmt == DXGI_FORMAT_R32G32B32A32_FLOAT ? 16 : rr.fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
                        app.GravaTex(rr, app.dumpPasta + L"\\resposta_rede.bin", bppR);
                        Log("dump", Fmt("resposta_rede.bin %ux%u formato %d bpp %u", rr.w, rr.h, (int)rr.fmt, bppR));
                    }
                }
                Log("imagem", app.rede.Status());
            }
        }
        catch (const std::exception& e)
        {
            Log("erro", e.what());
            codigo = 3;
        }
        app.Encerra();
        return codigo;
    }
    // --teclas-teste (testes com outro overlay aberto): Ctrl+Shift+F5..F10 no lugar de D, N, S, Q, P, G
    const UINT mods = MOD_CONTROL | MOD_SHIFT | MOD_NOREPEAT;
    const UINT teclas[6] = {'D', 'N', 'S', 'Q', 'P', 'G'};
    UINT atalhos[6];
    for (int i = 0; i < 6; ++i)
    {
        atalhos[i] = teclasTeste ? UINT(VK_F5 + i) : teclas[i];
        RegisterHotKey(nullptr, i + 1, mods, atalhos[i]);
    }
    // excecao sem tratamento: a queda sai no registro, nao so como 0xc0000409 no Windows
    std::set_terminate([] {
        try
        {
            if (const auto e = std::current_exception())
                std::rethrow_exception(e);
            Log("erro", "encerrado sem excecao ativa (std::terminate)");
        }
        catch (const std::exception& x)
        {
            Log("erro", std::string("excecao sem tratamento: ") + x.what());
        }
        catch (...)
        {
            Log("erro", "excecao sem tratamento (tipo desconhecido)");
        }
        abort();
    });
    app.LeExeEscolhido();
    if (!alvoTitulo.empty())
    {
        Busca b{alvoTitulo};
        EnumWindows(PorTitulo, reinterpret_cast<LPARAM>(&b));
        if (!b.achou)
            Log("teste", "janela nao encontrada: " + Utf8(alvoTitulo));
        app.Liga(b.achou);
        alvoCiclo = b.achou;
    }
    Log("app", "pronto: Ctrl+Shift+D liga no jogo em primeiro plano");
    using clk = std::chrono::steady_clock;
    auto ultimo = clk::now();
    auto tInicioQuadro = ultimo;
    bool rodando = true;
    while (rodando)
    {
        MSG m;
        static ULONGLONG hotkeyEm[7] = {}; // o ultimo WM_HOTKEY de cada atalho
        auto atalho = [&](WPARAM id)
        {
                switch (id)
                {
                case 1:
                    if (app.Ligado())
                        app.Desliga();
                    else
                    {
                        app.Liga(GetForegroundWindow());
                        if (app.Ligado())
                            app.painel.Esconde(false);
                    }
                    break;
                case 2:
                    app.cfg.modo = (app.cfg.modo + 1) % 4;
                    Log("app", Fmt("modo %d", app.cfg.modo));
                    break;
                case 3:
                    app.cfg.rede.estilo = float((int(app.cfg.rede.estilo + 0.5f) + 1) % 3);
                    app.zeraHistorico = true;
                    Log("app", Fmt("estilo %.0f", app.cfg.rede.estilo));
                    break;
                case 4:
                    rodando = false;
                    break;
                case 5:
                    app.painel.Alterna();
                    break;
                case 6:
                    app.IniciaGravacao();
                    break;
                }
        };
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE))
        {
            if (m.message == WM_QUIT)
                rodando = false;
            if (m.message == WM_HOTKEY)
            {
                hotkeyEm[m.wParam % 7] = GetTickCount64();
                atalho(m.wParam);
            }
            TranslateMessage(&m);
            DispatchMessageW(&m);
        }
        // reserva: o teclado consultado direto. Jogo que registra o teclado por Raw Input com RIDEV_NOHOTKEYS (Pragmata, RE Engine) faz o
        // Windows nao entregar o WM_HOTKEY: o atalho apertado sem WM_HOTKEY em 150 ms roda por aqui. Com o painel ou o overlay em
        // primeiro plano o painel ja trata as teclas
        {
            static bool antes[6] = {};
            static ULONGLONG apertouEm[6] = {};
            const ULONGLONG agora = GetTickCount64();
            const HWND fg = GetForegroundWindow();
            const bool nosso = fg && (fg == app.painel.Janela() || fg == app.ov.Janela());
            const bool mods = (GetAsyncKeyState(VK_CONTROL) & 0x8000) && (GetAsyncKeyState(VK_SHIFT) & 0x8000);
            for (int i = 0; i < 6; ++i)
            {
                const bool baixo = !nosso && mods && (GetAsyncKeyState(int(atalhos[i])) & 0x8000);
                if (baixo && !antes[i])
                    apertouEm[i] = agora;
                antes[i] = baixo;
                if (apertouEm[i] && agora - apertouEm[i] >= 150)
                {
                    if (hotkeyEm[i + 1] + 400 < apertouEm[i])
                    {
                        Log("app", Fmt("atalho %d pela consulta do teclado: o jogo nao deixou o Windows entregar o atalho", i + 1));
                        atalho(WPARAM(i + 1));
                    }
                    apertouEm[i] = 0;
                }
            }
        }
        if (!rodando)
            break;
        // Game Bar: com o jogo fora de foco (Alt+Tab, minimizado, outra janela na frente) overlay e painel somem e
        // nada e processado; o "sempre no topo" so e reafirmado com o jogo em foco (antes, a cada 250 ms, o overlay
        // voltava por cima de qualquer janela e parecia que o Alt+Tab e o minimizar nao funcionavam)
        const bool foco = !app.Ligado() || app.quadrosTeste > 0 || ignoraFoco || app.JogoEmFoco();
        app.painel.DefineAutoOculto(app.Ligado() && !foco);
        {
            static auto ultimaOrdem = clk::now();
            if (app.cap.Ativa() && foco && clk::now() - ultimaOrdem >= std::chrono::milliseconds(250))
            {
                ultimaOrdem = clk::now();
                app.ov.Ordena(app.painel.Janela());
            }
            static auto ultimoPainel = clk::now();
            if (clk::now() - ultimoPainel >= std::chrono::milliseconds(16))
            {
                ultimoPainel = clk::now();
                try
                {
                    if (!app.imagem && app.pastaReproducao.empty())
                        app.ProcuraJogo(); // o modulo ja no jogo: conecta sozinho
                    app.Painel_();
                }
                catch (const std::exception& e)
                {
                    Log("erro", std::string("painel: ") + e.what());
                }
                // maquina de entrada: com o painel aberto o overlay segura os cliques fora dele; um clique fora fecha
                app.ov.CapturaEntrada(app.painel.CapturaEntrada() && app.ov.Visivel());
                if (app.ov.PegaCliqueFora())
                    app.painel.CliqueFora();
            }
        }
        // --cicla: o liga/desliga do Ctrl+Shift+D no alvo, com a memoria do processo a cada troca (VRAM local, video na RAM, RAM
        // privada, texturas do overlay)
        if (cicloSeg > 0 && alvoCiclo)
        {
            static auto ultimoCiclo = clk::now();
            static int feitos = 0;
            if (clk::now() - ultimoCiclo >= std::chrono::seconds(cicloSeg))
            {
                ultimoCiclo = clk::now();
                if (feitos >= cicloVezes * 2 || !IsWindow(alvoCiclo))
                    break;
                if (app.Ligado())
                    app.Desliga();
                else
                    app.Liga(alvoCiclo);
                ++feitos;
                UINT64 uso = 0, orc = 0, naRam = 0;
                app.gpu.Memoria(uso, orc, naRam);
                PROCESS_MEMORY_COUNTERS_EX pm{};
                pm.cb = sizeof pm;
                GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof pm);
                Log("ciclo", Fmt("%d %s: VRAM %llu MB, video na RAM %llu MB, RAM privada %llu MB, texturas %llu MB", feitos,
                                 app.Ligado() ? "ligado" : "desligado", (unsigned long long)(uso >> 20), (unsigned long long)(naRam >> 20),
                                 (unsigned long long)(pm.PrivateUsage >> 20), (unsigned long long)(Tex::BytesVivos() >> 20)));
            }
        }
        if (!app.Ligado())        {
            app.RecolheRedeSemQuadro();
            app.ov.Mostra(false);
            if (app.quadrosTeste > 0 && !alvoTitulo.empty())
                break; // teste sem alvo
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 16, QS_ALLINPUT);
            continue;
        }
        // fora deste try, uma falha de GPU aqui (recriar a swapchain com o jogo caindo) derrubava o overlay sem registro
        try
        {
            if (!foco)
            {
                app.RecolheRedeSemQuadro();
                app.Pausa();
                MsgWaitForMultipleObjects(0, nullptr, FALSE, 16, QS_ALLINPUT);
                continue;
            }
            app.Retoma();
            app.SegueJanela();
        }
        catch (const std::exception& e)
        {
            Log("erro", std::string("janela: ") + e.what());
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 16, QS_ALLINPUT);
            continue;
        }
        const bool estavaPendente = app.RedePendente();
        if (estavaPendente)
        {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 0, QS_ALLINPUT);
            if (!app.rede.Chegou())
                EsperaPrecisa(std::chrono::microseconds(500));
        }
        else
        {
            HANDLE ev = app.cap.EventoQuadro();
            MsgWaitForMultipleObjects(ev ? 1 : 0, ev ? &ev : nullptr, FALSE, 16, QS_ALLINPUT);
        }
        if (app.cfg.fpsMax > 0 && !estavaPendente)
        {
            const auto minimo = std::chrono::microseconds(1000000 / app.cfg.fpsMax);
            const auto agora = clk::now();
            if (agora - ultimo < minimo)
                EsperaPrecisa(minimo - (agora - ultimo));
        }
        if (!estavaPendente)
            tInicioQuadro = clk::now();
        try
        {
            if (app.Quadro())
            {
                ultimo = tInicioQuadro;
                if (app.quadrosTeste > 0 && (int)app.quadros >= app.quadrosTeste)
                {
                    if (!app.gravaArquivo.empty())
                        app.GravaSaida(app.gravaArquivo);
                    if (!app.dumpPasta.empty())
                    {
                        app.GravaTex(app.fed, app.dumpPasta + L"\\fed_atual.f16", 8);
                        app.GravaTex(app.fedAnt, app.dumpPasta + L"\\fed_anterior.f16", 8);
                        // a saida crua do runtime para a entrada fed_atual (paridade do treino em ferramentas\treina_fp8_rocm.py)
                        if (Tex& rr = const_cast<Tex&>(app.rede.Resposta()); rr.r)
                        {
                            const UINT bppR = rr.fmt == DXGI_FORMAT_R32G32B32A32_FLOAT ? 16 : rr.fmt == DXGI_FORMAT_R16G16B16A16_FLOAT ? 8 : 4;
                            app.GravaTex(rr, app.dumpPasta + L"\\resposta_rede.bin", bppR);
                            Log("dump", Fmt("resposta_rede.bin %ux%u formato %d bpp %u", rr.w, rr.h, (int)rr.fmt, bppR));
                        }
                        app.GravaTex(app.saida, app.dumpPasta + L"\\saida_atual.rgba", app.hdr ? 8 : 4);
                        app.GravaTex(app.saidaAnt, app.dumpPasta + L"\\saida_anterior.rgba", app.hdr ? 8 : 4);
                        if (app.ultimoTemMov)
                            app.GravaTex(app.fluxo.Movimento(), app.dumpPasta + L"\\movimento.f16", 4);
                        if (app.ultimoTemMov)
                            app.GravaTex(app.fluxo.Confianca(), app.dumpPasta + L"\\confianca.f16", 2);
                        if (app.ultimaEdicao)
                            app.GravaTex(*app.ultimaEdicao, app.dumpPasta + L"\\edicao_estavel.f16", 8);
                    }
                    break;
                }
            }
            else
                app.RecolheRedeSemQuadro();
        }
        catch (const std::exception& e)
        {
            Log("erro", e.what());
            app.Desliga();
        }
    }
    app.Encerra();
    return 0;
}
