// Amostragem elétrica, configuração do INA228 e estimativa de carga.
#pragma once

#include <cstdint>

namespace configuracao {

// Estado de carga por tensão em repouso. O banco nominal de 48 V tem 4 baterias.
constexpr uint8_t SOC_BATERIAS_SERIE       = 4;
constexpr uint16_t SOC_VAZIO_POR_BATERIA_MV = 11200;
constexpr uint16_t SOC_CHEIO_POR_BATERIA_MV = 13000;
constexpr uint32_t SOC_REPOUSO_MS          = 1000;

// INA228: A0/A1 em GND. Confirmar shunt e sentido na montagem final.
constexpr float RESISTENCIA_SHUNT_INA228_OHM = 0.001f;
constexpr float CORRENTE_MAXIMA_INA228_A     = 75.0f;
constexpr float SINAL_CORRENTE_INA228        = 1.0f;

// Cadência da leitura elétrica e validade das amostras elétricas e do ADC.
constexpr uint32_t PERIODO_SENSORES_ELETRICOS_MS        = 100;  // 10 Hz
constexpr uint32_t PRAZO_SENSORES_ELETRICOS_MS          = 300;

}  // namespace configuracao
