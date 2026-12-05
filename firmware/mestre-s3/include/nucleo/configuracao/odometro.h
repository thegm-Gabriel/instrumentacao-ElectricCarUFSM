// Encoders, geometria das rodas, cálculo de distância e persistência.
#pragma once

#include <cstdint>

namespace configuracao {

// Encoders e odômetro
// Habilite os lados instalados. Uma roda sem encoder contribui com zero na média.
constexpr bool USAR_ENCODER_ESQUERDO = true;
constexpr bool USAR_ENCODER_DIREITO  = true;
static_assert(USAR_ENCODER_ESQUERDO || USAR_ENCODER_DIREITO);

// Resolução das entradas e parâmetros usados para calcular a distância.
constexpr uint32_t PULSOS_ENCODER_ESQUERDO_POR_GIRO = 600;
constexpr uint32_t PULSOS_ENCODER_DIREITO_POR_GIRO  = 600;
constexpr uint32_t FILTRO_RUIDO_ENCODER_NS          = 1000;

// Ajuste cada lado conforme a montagem mecânica. A relação representa quantos
// giros o encoder completa para cada giro da roda (redução 4:1 = 4,0).
constexpr float DIAMETRO_RODA_ESQUERDA_M             = 1.2f;
constexpr float DIAMETRO_RODA_DIREITA_M              = 1.2f;
constexpr float GIROS_ENCODER_ESQUERDO_POR_GIRO_RODA = 5.0f;
constexpr float GIROS_ENCODER_DIREITO_POR_GIRO_RODA  = 5.0f;

// Distância entre gravações do total na NVS. Aumentar reduz o desgaste da flash
// e aumenta a distância que pode ser perdida em uma queda súbita de energia.
constexpr float INTERVALO_PERSISTENCIA_ODOMETRO_M = 25.0f;

// Limites usados apenas para diagnosticar leituras fisicamente improváveis.
// A distância continua sendo a média das duas rodas.
constexpr float VELOCIDADE_MAXIMA_ODOMETRO_KMH       = 200.0f;
constexpr float RAZAO_MINIMA_MOVIMENTO_ENTRE_RODAS   = 0.20f;
constexpr float MOVIMENTO_MINIMO_DIAGNOSTICO_RODAS_M = 0.05f;
constexpr uint32_t JANELA_DIAGNOSTICO_RODAS_MS        = 250;
constexpr uint16_t AMOSTRAS_DIVERGENTES_PARA_ALERTA  = 10;

constexpr int64_t INTERVALO_REPETICAO_PERSISTENCIA_US = 30000000;

// Cadência do odômetro e validade da velocidade.
constexpr uint32_t PERIODO_ODOMETRO_MS                 = 20;   // 50 Hz
constexpr uint32_t PRAZO_VELOCIDADE_MS                 = 150;

}  // namespace configuracao
