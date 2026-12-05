// Orientação, amostragem, filtros e recuperação do MPU6050.
#pragma once

#include <cstdint>

namespace configuracao {

// MPU6050
// Eixo longitudinal, taxa de amostragem e filtros da aceleração.
// Montagem atual: X vertical (+ para cima) e Y longitudinal (+ para frente).
// Use 0/1/2 para X/Y/Z e troque o sinal para -1,0 se a orientação mudar.
constexpr uint8_t EIXO_LONGITUDINAL_MPU6050            = 1;
constexpr float SINAL_EIXO_LONGITUDINAL_MPU6050        = 1.0f;
constexpr uint32_t FREQUENCIA_AMOSTRAGEM_MPU6050_HZ    = 10;
constexpr float FREQUENCIA_CORTE_ACELERACAO_HZ         = 3.0f;
constexpr uint16_t AMOSTRAS_CALIBRACAO_MPU6050         = 10;  // Cerca de 1 s
constexpr float LIMITE_GIRO_CALIBRACAO_MPU6050_GRAUS_S = 5.0f;
constexpr float GRAVIDADE_MINIMA_CALIBRACAO_MPU6050_G  = 0.85f;
constexpr float GRAVIDADE_MAXIMA_CALIBRACAO_MPU6050_G  = 1.15f;
// Impede calibrar como longitudinal um eixo praticamente vertical. Ajuste o
// eixo X/Y/Z acima conforme a montagem se esta validação rejeitar a calibração.
constexpr float GRAVIDADE_MAXIMA_EIXO_LONGITUDINAL_G = 0.50f;
// O giroscópio acompanha rapidamente a orientação; o acelerômetro corrige
// lentamente a deriva apenas quando a aceleração linear estimada está baixa.
constexpr float FREQUENCIA_CORRECAO_GRAVIDADE_HZ       = 0.05f;
constexpr float LIMITE_ACELERACAO_CORRECAO_GRAVIDADE_G = 0.012f;
// Em repouso confirmado pelo odômetro, acompanhe o desvio térmico dos sensores.
constexpr uint32_t TEMPO_CONFIRMACAO_REPOUSO_MPU6050_MS = 2000;
constexpr float LIMITE_GIRO_REPOUSO_MPU6050_GRAUS_S     = 1.0f;
constexpr float LIMITE_VARIACAO_REPOUSO_MPU6050_G       = 0.025f;
constexpr float FREQUENCIA_CORRECAO_REPOUSO_MPU6050_HZ  = 0.5f;
// Histerese e confirmação evitam inversões rápidas causadas por vibração.
constexpr float LIMIAR_ENTRADA_SENTIDO_ACELERACAO_G        = 0.03f;
constexpr float LIMIAR_SAIDA_SENTIDO_ACELERACAO_G          = 0.015f;
constexpr uint32_t TEMPO_CONFIRMACAO_SENTIDO_ACELERACAO_MS = 80;

// Recuperação localizada após falha de comunicação com o MPU6050.
constexpr uint8_t  FALHAS_SEGUIDAS_PARA_RECUPERAR_MPU = 3;
constexpr uint32_t INTERVALO_RECUPERACAO_MPU_MS      = 5000;

// Validade da última amostra de aceleração.
constexpr uint32_t PRAZO_ACELERACAO_MS                 = 300;

}  // namespace configuracao
