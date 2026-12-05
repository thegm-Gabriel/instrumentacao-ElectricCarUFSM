// Calibração do pedal, DAC, armamento e limitador de velocidade.
#pragma once

#include <cstdint>

namespace configuracao {

// Pedal e habilitação de saídas
// Faixa útil lida pelo ADC, margem de falha e travas de atuação.
constexpr uint16_t PEDAL_TENSAO_SOLTO_MV       = 500;
constexpr uint16_t PEDAL_TENSAO_PRESSIONADO_MV = 2500;
constexpr uint16_t PEDAL_LIMIAR_SOLTO_MV       = 650;
constexpr uint16_t PEDAL_MARGEM_FALHA_MV       = 200;
// Tensão inicial do DAC acima da zona morta. Com pedal solto, a saída é 0 mV.
constexpr uint16_t DAC_TENSAO_MINIMA_SAIDA_MV = 1000;
// A saída analógica só pode atuar após validar circuito, intertravamento e
// tensão em bancada. O DAC é inicializado e zerado mesmo com esta trava.
constexpr bool HABILITAR_SAIDA_ACELERADOR_DAC = true;
// Relé no contato NA: nível baixo na bobina deixa o driver desabilitado.
// As saídas seguem a pinagem da placa e os intertravamentos do controle.
constexpr bool HABILITAR_SAIDAS_VEICULO = true;
#if defined(NEXUS_TESTES_BANCADA)
constexpr bool MODO_TESTE_SAIDAS_BANCADA = true;
#else
constexpr bool MODO_TESTE_SAIDAS_BANCADA = false;
#endif
static_assert(!MODO_TESTE_SAIDAS_BANCADA || HABILITAR_SAIDAS_VEICULO);
// Perfil de medição do pedal e do DAC com VOUT desconectado da tração.
constexpr bool HABILITAR_DAC_ISOLADO = !MODO_TESTE_SAIDAS_BANCADA &&
    HABILITAR_SAIDA_ACELERADOR_DAC && !HABILITAR_SAIDAS_VEICULO;

// Permitir ré inicialmente ainda deixa a direção solicitada em frente.
constexpr bool PERMITIR_REVERSAO_PADRAO = true;
constexpr uint16_t ZONA_MORTA_PEDAL_PADRAO_DECIMOS = 50;
constexpr uint16_t ACELERADOR_MAXIMO_PADRAO_DECIMOS = 1000;
constexpr uint32_t VELOCIDADE_MAXIMA_PADRAO_CENTESIMOS = 3000;
constexpr uint8_t MARCHA_MAXIMA_PADRAO = 3; // H
constexpr bool PARADA_EMERGENCIA_NA_PARTIDA = false;

// Controle do veículo
// Validade das leituras, confirmação da marcha e cadência de saída.
constexpr uint8_t CICLOS_FALHA_SENSOR_PARA_ABRIR_RELE = 4;
constexpr uint32_t CONFIRMACAO_FALHA_SENSOR_MS = 80;
constexpr uint32_t PEDAL_SOLTO_PARA_ARMAR_MS           = 500;
constexpr uint32_t VALIDADE_SOLICITACAO_REARME_MS      = 2000;
constexpr uint32_t ESTABILIZACAO_CHAVE_MARCHA_MS       = 60;
constexpr uint32_t INTERVALO_TENTATIVA_ARMAMENTO_MS    = 1000;
constexpr uint32_t AVISO_ARMAMENTO_AUTOMATICO_PADRAO_MS  = 5000;
constexpr uint32_t LIMITE_ARMAMENTO_AUTOMATICO_PADRAO_MS = 15000;
constexpr uint32_t VELOCIDADE_MUDANCA_FAIXA_CENTESIMOS = 50; // 0,5 km/h
constexpr uint16_t SUBIDA_ACELERADOR_DECIMOS_POR_S     = 1000; // Campo legado da calibração.
constexpr uint32_t INTERVALO_ATUALIZACAO_DAC_MS        = 20;  // 50 Hz com saída habilitada
constexpr uint32_t INTERVALO_DAC_SEM_TRACAO_MS         = 1000;
constexpr uint32_t INTERVALO_RESONDAGEM_DAC_MS         = 5000;

// Teto de tração progressivo perto do limite. Valores iniciais para ensaio.
constexpr uint32_t FAIXA_LIMITADOR_CENTESIMOS_KMH      = 300;
constexpr uint32_t MARGEM_RETORNO_CENTESIMOS_KMH       = 30;
constexpr uint8_t AMOSTRAS_RETORNO_LIMITADOR           = 2;

// Leitura da chave física de marcha.
constexpr bool HABILITAR_LEITURA_CHAVE_MARCHA = true;

// DAC MCP4725
// Alimentação usada na conversão para milivolts e prazos do DAC.
constexpr uint16_t MCP4725_ALIMENTACAO_MV = 5000;
constexpr uint32_t PRAZO_I2C_MCP4725_MS    = 40;
constexpr uint32_t JANELA_REPOUSO_ARMAMENTO_DAC_MS = 50;
constexpr uint32_t PRAZO_TENTATIVA_REPOUSO_DAC_MS = 20;
constexpr uint32_t PRAZO_ADIAMENTO_DAC_MS = 50;

}  // namespace configuracao
