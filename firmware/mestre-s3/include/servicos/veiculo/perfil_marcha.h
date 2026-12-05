#pragma once

#include <algorithm>
#include "ajustes_desenvolvedor.h"
#include "controle_remoto.h"

namespace perfil_marcha {
struct Perfil {
    uint32_t velocidade_centesimos = 0;
    uint16_t rampa_decimos_por_s = 0;
};

constexpr Perfil obter(const ajustes_desenvolvedor_t& config, uint8_t marcha) {
    switch (marcha) {
        case FAIXA_MARCHA_L: return {config.velocidade_marcha_l_centesimos, config.rampa_marcha_l_decimos_por_s};
        case FAIXA_MARCHA_M: return {config.velocidade_marcha_m_centesimos, config.rampa_marcha_m_decimos_por_s};
        case FAIXA_MARCHA_H: return {config.velocidade_marcha_h_centesimos, config.rampa_marcha_h_decimos_por_s};
        default: return {};
    }
}

constexpr uint32_t teto_velocidade(uint32_t referencia, Perfil perfil) {
    if (referencia == 0) return 0;
    return std::min<uint32_t>(CONTROLE_REMOTO_VELOCIDADE_MAXIMA,
                              std::max(referencia, perfil.velocidade_centesimos));
}

struct RampaAcelerador {
    int64_t ultimo_ciclo_us = 0;
    uint32_t fracao = 0;

    constexpr uint16_t limitar(uint16_t pedido, uint16_t aplicado, uint16_t taxa, int64_t agora_us) {
        constexpr int64_t periodo_us = CONTROLE_REMOTO_PERIODO_MS * 1000LL;
        constexpr uint32_t us_por_segundo = 1000000;
        const int64_t intervalo = std::clamp<int64_t>(agora_us - ultimo_ciclo_us, 0, periodo_us);
        ultimo_ciclo_us = agora_us;
        if (taxa == 0 || pedido <= aplicado) {
            fracao = 0;
            return pedido;
        }
        // Carrega a parte fracionária para respeitar rampas abaixo de um décimo por ciclo.
        const uint32_t incremento = taxa * static_cast<uint32_t>(intervalo) + fracao;
        fracao = incremento % us_por_segundo;
        return static_cast<uint16_t>(std::min<uint32_t>(pedido, aplicado + incremento / us_por_segundo));
    }
};
} // namespace perfil_marcha
