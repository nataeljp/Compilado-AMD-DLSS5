// Painel de controle (Dear ImGui) no estilo do "DLSS 5 Developer Controls" da NVIDIA: encostado na direita do monitor
// do jogo, sempre acima do overlay, e (como a Game Bar) so aparece com o jogo em foco.
#pragma once
#include "Comum.h"
#include "Config.h"

struct ImFont;

namespace ov {

struct EstadoPainel
{
    std::wstring placa;
    std::wstring alvo;           // titulo da janela capturada ("" = nenhuma)
    std::string exe;             // processo do jogo (dono do perfil); "" sem jogo
    // perfis (bin\perfis\<nome>.json, de todos os jogos), em UTF-8
    std::vector<std::string> perfis;
    std::string perfilJogo;      // o perfil do jogo ligado, para onde os ajustes sao salvos ("" = config.json)
    std::string perfilBase;      // de onde vieram os ajustes em uso ("" = o padrao do programa)
    bool perfilAlterado = false; // os ajustes em uso diferem do que esta gravado no perfil do jogo
    bool perfilExiste = false;   // o arquivo do perfil do jogo ja existe
    bool redeOk = false;
    UINT janelaW = 0, janelaH = 0, redeW = 0, redeH = 0;
    double msMedio = 0, fps = 0;
    double fracaoRede = 1; // fracao dos quadros com resposta nova da rede
    std::string historicoRede;   // estado do historico da propria rede ("" = desligado e sem mudanca pendente)
    bool historicoAtivo = false; // DLSS5_TEMPORAL_MODE=1 nesta sessao (a forca do historico vale)
    std::string memoria;         // uso e orcamento de VRAM do overlay
    std::string avisoMemoria;    // VRAM acima do orcamento (so aviso: a rede continua); "" = dentro
    std::string exeEscolhido;   // o executavel escolhido: o overlay liga sozinho quando ele abrir ("" = nenhum)
};

struct AcoesPainel
{
    bool mexeu = false; // algum ajuste mexido neste quadro: a tela parada e reprocessada para o ajuste aparecer ja
    bool aplicaRede = false; // os ajustes de rede (tamanho, rede) valem ja: refaz a sessao sem religar
    HWND ligar = nullptr; // captura esta janela
    bool desligar = false;
    bool sair = false;
    // perfis (nomes em UTF-8); o app trata nesta ordem: salvar, carregar padrao, carregar, apagar, renomear
    bool perfilSalvar = false;    // grava os ajustes no perfil do jogo ligado (sem jogo: config.json)
    bool carregarPadrao = false;  // traz os ajustes de config.json (o destino nao muda)
    std::string perfilCarregar;   // traz os ajustes desse perfil (o destino nao muda)
    std::string perfilApagar;     // vai para a Lixeira
    std::string perfilRenomear;   // o novo nome do perfil do jogo ligado
    bool redefinir = false;    // padroes do programa
    bool zeraHistorico = false;
    bool ocultaMudou = false;
    std::wstring exeNovo;      // escolheu um executavel na janela de arquivos
    bool exeEsquecer = false;
};

class Painel
{
  public:
    bool Cria(Gpu& g, HINSTANCE inst, const std::wstring& pastaIni);
    void Destroi();
    // desenha e apresenta; devolve o que o usuario pediu
    AcoesPainel Quadro(Config& cfg, const EstadoPainel& e);
    HWND Janela() const { return hwnd; }
    // Ctrl+Shift+P: abre com o foco (cursor do Windows, teclado e clique no painel; o jogo sem foco nao ve clique).
    // Clique fora vai para a janela de baixo. Aberto e em foco -> fecha e devolve o foco ao jogo.
    void Alterna();
    // Maquina de estados da entrada (como o Alt+Z da NVIDIA):
    //   Jogo     -> overlay deixa o mouse e o teclado passarem; painel escondido (ou so visivel, sem foco)
    //   Abrindo  -> guarda foco e cursor do jogo, pega o foco, solta o cursor, leva ao painel, aparece em 120 ms
    //   Painel   -> entrada exclusiva: teclado e clique no painel; o overlay em tela cheia segura os cliques fora dele
    //               (o jogo nunca os ve) e um clique fora fecha. Alt+Tab para outro programa tambem fecha
    //   Fechando -> ignora entrada, some em 100 ms, devolve cursor e foco ao jogo -> Jogo
    bool CapturaEntrada() const { return entrada != Entrada::Jogo; }
    void CliqueFora(); // o overlay segurou um clique fora do painel
    void Esconde(bool devolveFoco = true);
    void DefineJogo(HWND j) { jogo = j; }
    void DefineAutoOculto(bool sim);  // some enquanto o jogo esta fora de foco (Alt+Tab, minimizado)
    void Ancora(HWND alvo);           // encosta na direita do monitor de `alvo` (ou do principal)
    // icone na bandeja do sistema: clique esquerdo mostra/esconde o painel; direito abre o menu (Sair fecha o app)
    void DicaBandeja(const std::wstring& dica);

  private:
    enum class Entrada { Jogo, Abrindo, Painel, Fechando };
    Entrada entrada = Entrada::Jogo;
    ULONGLONG transicao = 0;   // inicio do estado atual
    HWND focoAntes = nullptr;  // quem tinha o foco ao abrir (recebe de volta)
    POINT cursorAntes{};
    bool devolveAoFechar = true;
    float alfa = 1.f;
    void Abre();
    void Fecha(bool devolveFoco);
    void Some();
    void Passo();
    void Redimensiona(UINT w, UINT h);
    void Aplica();
    void CriaBandeja();
    std::wstring dicaBandeja;
    bool avisouBandeja = false;
    Gpu* gpu = nullptr;
    HWND hwnd = nullptr;
    HWND jogo = nullptr;
    ComPtr<IDXGISwapChain3> sc;
    ComPtr<ID3D12DescriptorHeap> rtvHeap, srvHeap;
    ComPtr<ID3D12Resource> bb[2];
    ComPtr<ID3D12CommandAllocator> al;
    ComPtr<ID3D12GraphicsCommandList> cl;
    UINT rtvPasso = 0, w = 0, h = 0;
    float esc = 1.f;
    bool usuarioQuer = true, autoOculto = false;
    bool avancado = false;
    bool renomeando = false;     // o campo do novo nome do perfil do jogo esta aberto
    char nomeNovo[64] = {};
    // confirmacao pendente: 0 nenhuma, 1 apagar, 2 carregar com alteracoes nao salvas (confirmaNome "" = o padrao)
    int confirma = 0;
    std::string confirmaNome;
    std::string iniUtf8;
    struct JanelaLista
    {
        HWND h;
        std::string nome;
    };
    std::vector<JanelaLista> janelas;
    int escolhida = -1;
    void AtualizaJanelas();
    void SecaoPerfil(const EstadoPainel& e, AcoesPainel& a, float lc);
    bool abreConfirma = false;
};

} // namespace ov
