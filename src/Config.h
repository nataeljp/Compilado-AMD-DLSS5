// config.json ao lado do exe: objeto plano de numeros/booleanos (lido na inicializacao e regravado ao sair)
#pragma once
#include "Rede.h"
#include "Temporal.h"
#include <cmath>
#include <map>

namespace ov {

// Os parametros do DLSS 5 como a NVIDIA os expoe (NGX: DLSSNR.*); viram os controles da rede e a composicao
struct ParamsNgx
{
    int modelo = 0;             // DLSSNR.Style: 0 Model A (padrao), 1 Model B (natural), 2 Model C (cinematico)
    float intensidade = 1.f;    // DLSSNR.Intensity: quanto da resposta entra (0..4; acima de 1 reforca a luz)
    float tomLocal = 1.f;       // DLSSNR.LocalToneStrength (0..1): luz e cor em grande escala; escala a gradacao
    float estruturaLocal = 1.f; // DLSSNR.LocalStructureStrength
    float estruturaPele = 1.f;  // DLSSNR.SkinStructureStrength
    bool mascara = true;        // DLSSNR.UseAutoMask: separa personagem e cena (sem ela, pele/cena = -1)
    bool gradacao = true;       // a gradacao final do Model B/C (exposicao, contraste, saturacao)
};

// cor por matiz depois da rede (seis eixos): -1..1, 0 = sem mudanca
struct CorMatiz
{
    float sat[6] = {}; // vermelho, amarelo, verde, ciano, azul, magenta: -1 = cinza, +1 = o dobro de saturacao
    float luz[6] = {}; // brilho de cada faixa: -1 = apaga, +1 = o dobro (pesa pelo croma: cinza e branco nao mudam)
    bool Ativa() const
    {
        for (int i = 0; i < 6; ++i)
            if (sat[i] != 0.f || luz[i] != 0.f)
                return true;
        return false;
    }
};

struct Config
{
    ParamsNgx ngx;
    ParamsRede rede;        // tamanho/passes/rede completa; os controles saem de `ngx`
    ParamsTemporal temporal;
    int alturaRede = 1080;  // altura em que a rede roda (720..2160); a largura segue a proporcao da janela
    bool redePequena = false; // a rede pequena da 310.9.16 (31 blocos, mais rapida) no lugar da grande (71 blocos)
    float forca = 1.f;      // quanto da edicao final entra no quadro (0..4)
    // denoise depois da composicao, fora da rede (so no lado da rede na comparacao). Tudo em 0 = desligado, sem custo
    int formatoCor = 0; // formato da cor e da edicao (main.cpp FormatosAgora, Painel kFormatos); 0 = R16G16B16A16_FLOAT
    // denoise do grao da rede, na ideia do NRD/RELAX da NVIDIA; os padroes vem do NRDSettings.h (ver DenoiseHlsl.h)
    bool dnAtivo = false;       // liga e desliga o conjunto sem perder os ajustes
    // negativo = automatico (o painel mostra o medido; mexer grava o manual, que prevalece; duplo clique volta ao automatico)
    int dnAutoVersao = 0;       // 1: os ajustes do denoise ja nasceram automaticos (o que estava gravado antes volta ao automatico uma vez)
    float dnRegenForca = -1.f;  // 0 = a edicao crua, 1 = so a filtrada; automatico = 1 (a saida da AMD inteira)
    float dnRegenAmplitude = -1.f; // automatico: o ganho de Wiener do ruido medido no jogo (RayRegen kMede). // fracao do quadro do jogo no sinal filtrado (albedo = quadro^(1 - a)): 1 = o quadro inteiro, 0 = so a edicao. 0,5 medido (JogoTeste, objeto em movimento, 90 q/s, rede 1080): fantasma 0,117 x 0,165 com 1 (sem denoise 0,145), rastro 0,382 x 0,480, cintilacao 0,117 x 0,177
    bool dnRegenProf = true;    // a profundidade do jogo entra no denoiser (sem ela, fixa)
    // os parametros do SDK (RayRegen.h); de inicio, os padroes da AMD
    float dnRegenParam[6] = {-1.f, -1.f, -1.f, -1.f, -1.f, -1.f}; // automatico: os padroes que o SDK informa (ffxQuery)
    float dnCas = -1.f;         // CAS na imagem final, depois do denoise (0 = desligado); automatico: 1 - (energia de borda depois / antes do filtro)^0,5 (RayRegen kBordas)
    int dnVista = 0;            // visao de depuracao do SDK (so nesta sessao, nao vai para o config): 0 imagem, 1 visao geral, 2 em diante um painel
    int ponte = -1;         // ponte do quadro para a rede: -1 auto (SDR direto, HDR SoftKnee), 0 direto, 1 SoftKnee, 2 ACES,
                            // 3 curva do jogo, 4 luz de cena direta (so o ombro do codificador da NVIDIA)
    float brancoNits = 0.f; // branco de papel em nits (0 = o branco SDR do Windows)
    float preLuz = 0.f;     // antes da rede: ganho das luzes acima do limiar (ideia do Shadow-Light-Scattering.fx)
    float preSombra = 0.f;  // antes da rede: escurece (>0) ou levanta (<0) as sombras abaixo do limiar
    float preLimiar = 0.5f; // limiar em luma de tela (0..1) a partir do qual as luzes sobem
    float preLimiarSombra = 0.2f; // abaixo dele as sombras descem (preSombra > 0) ou sobem (< 0)
    float preCor = 0.f;     // antes da rede: saturacao (-1..2)
    CorMatiz matiz;         // depois da rede: saturacao e brilho por matiz
    int modo = 0;           // 0 rede, 1 original, 2 comparacao, 3 so a edicao, 4 movimento
    bool antesDoFsr = false;        // captura de buffer: a rede edita a cor de render antes do FSR do jogo (o FSR acumula a edicao)
    bool antesDoFsrEspera = false;  // antes do FSR: o jogo espera a edicao do quadro anterior (sem atraso; a rede pode limitar o FPS)
    bool sincronizaRedeLenta = false; // captura de buffer: o jogo espera a rede mesmo acima de 95 ms por quadro (sem rastro, com input lag)
    int limiteFpsJogo = 0;  // teto de FPS do jogo na captura de buffer e da API (o que sobra de GPU fica para a rede); 0 = sem teto
    int fonte = 0;          // Modo de Rede: 0 captura de video (WGC), 1 captura de buffer (cor sem HUD, profundidade e
                            // movimento do upscaler do proprio jogo, pela DLSS5Buffer.dll colocada no jogo aberto)
    int capturaCor = 0;     // Captura de video: 0 auto (segue monitor), 1 SDR compacto (BGRA8 32-bit), 2 HDR (FP16)
    bool movimento = false; // movimento optico removido (mantido false por compatibilidade de config)
    int profundidade = 0;   // blocos da rede grande: 0 = 71, 1 = 68, 2 = 63, 3 = 55, 4 = 47 (residuais pulados); mais rapido
    bool profundidadeAuto = false; // a profundidade segue a velocidade (medido: corta no maximo ~4,7 ms e estraga a imagem)
    int profundidadeMax = 3;      // no automatico, o nivel mais raso permitido
    // historico: -1 automatico (o melhor medido: 1; objeto em movimento, rastro/cintilacao: 1 = 0,37/0,10, 2 = 0,56/0,18, 3 = 0,56/0,19, 0 = 0,53/0,19)
    int ModoHistorico() const { return temporalRede < 0 ? 1 : temporalRede; }
    int temporalRede = -1;  // historico da propria rede (runtime lmxxf DLSS5_TEMPORAL_MODE): 0 desligado, 1 historico (com as
                            // guias de movimento e profundidade do overlay), 2 baixa freq., 3 realce; vale ao reabrir
    float realceTemporal = 1.f; // forca do modo 3 (0..2)
    // modo 1: escala do peso que a cabeca de historico da rede decide (0..2, teto 0,95 no runtime; 1 = o da rede). 2 =
    // a decisao dela dobrada: nos quadros do TLOU2 com a camera parada, -9% de cintilacao na saida da rede (-5% na
    // edicao), com a regua de movimento igual (sem rastro a mais)
    float forcaHistorico = 2.f;
    // A decodificacao da NVIDIA (ColorStrength / TransferStrength do runtime) fica em 1: repetia o Tom e a Forca da edicao
    bool reusoVit = true;   // reuso adaptativo do ViT do lmxxf (com perda pequena; vale ao reabrir o programa)
    float divisao = 0.5f;   // posicao da divisao no modo comparacao
    int fpsMax = 60;        // teto de quadros processados por segundo (0 = sem teto)
    bool ocultaDeGravacoes = false; // o overlay fora de prints/OBS

    // controles da rede a partir dos parametros NGX, nas faixas da NVIDIA
    ParamsRede Rede() const;
    void Carrega(const std::wstring& arquivo);
    void Salva(const std::wstring& arquivo) const;
    std::string Texto() const; // o JSON que Salva grava (comparar dois Config: os mesmos ajustes = o mesmo texto)
};

} // namespace ov
