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
    ParamsRede rede;        // rede completa; os controles saem de `ngx`
    ParamsTemporal temporal;
    int alturaRede = 1080;  // altura em que a rede roda (720..2160); a largura segue a proporcao da janela
    bool redePequena = false; // a rede pequena da 310.9.16 (31 blocos, mais rapida) no lugar da grande (71 blocos)
    float forca = 1.f;      // quanto da edicao final entra no quadro (0..4)
    float brancoNits = 0.f; // branco de papel em nits (0 = o branco SDR do Windows)
    CorMatiz matiz;         // depois da rede: saturacao e brilho por matiz
    int modo = 0;           // 0 rede, 1 original, 2 comparacao, 3 so a edicao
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
