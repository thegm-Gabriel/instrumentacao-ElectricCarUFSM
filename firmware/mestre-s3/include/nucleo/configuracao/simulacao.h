// Fonte padrão da telemetria e parâmetros de simulação.
#pragma once

#include <cstdint>

namespace configuracao {

// Simulação
// Fonte inicial da telemetria, dinâmica e descarga da bateria simulada.
constexpr bool USAR_TELEMETRIA_SIMULADA          = false;
constexpr uint16_t DINAMICA_SIMULACAO_PERCENTUAL = 100;

constexpr uint16_t DINAMICA_MINIMA        = 25;
constexpr uint16_t DINAMICA_MAXIMA        = 200;
constexpr int64_t PASSO_CARGA_SIMULADA_US = 250000;
constexpr float QUEDA_CARGA_POR_PASSO     = 0.1f;

constexpr float CARGA_INICIAL_SIMULADA_PERCENTUAL = 88.0f;
constexpr float ALCANCE_SIMULADO_COM_CARGA_CHEIA_KM = 62.0f;

}  // namespace configuracao
