// Pinagem, interfaces físicas e capacidades de memória do Mestre.
#pragma once

#include <cstddef>
#include <cstdint>

#include "driver/gpio.h"
#include "driver/i2c.h"
#include "driver/uart.h"

namespace configuracao {

// Memória da placa
// Capacidade esperada da flash e da PSRAM para o perfil N16R8.
constexpr uint32_t TAMANHO_FLASH_ESPERADO_BYTES    = 16U * 1024U * 1024U;
constexpr std::size_t TAMANHO_PSRAM_ESPERADO_BYTES = 8U * 1024U * 1024U;

// Entradas analógicas
// O INA228 mede a tensão do banco. O GPIO5 (ADC1_CH4) lê o pedal Hall.
constexpr gpio_num_t PINO_ACELERADOR_ADC = GPIO_NUM_5;

// Chave de marcha e saídas do veículo
// Dois fios da chave de marcha, condicionados para 3,3 V: L ou H em nível
// baixo; ambos altos indicam M. Não conectar os fios de 5 V ao ESP.
constexpr gpio_num_t PINO_CHAVE_MARCHA_L      = GPIO_NUM_7;  // GEAR_SEL_A
constexpr gpio_num_t PINO_CHAVE_MARCHA_H      = GPIO_NUM_6;  // GEAR_SEL_B
constexpr gpio_num_t PINO_CHAVE_REVERSAO      = GPIO_NUM_4;  // REVERSE_SEL
// Saídas ativas em nível alto. Na parada, o habilitador da tração cai primeiro.
constexpr gpio_num_t PINO_RELE_HABILITADOR    = GPIO_NUM_21; // DRV_ENABLE_CMD
constexpr gpio_num_t PINO_MARCHA_A            = GPIO_NUM_14; // DRV_MODE_A_CMD
constexpr gpio_num_t PINO_MARCHA_B            = GPIO_NUM_13; // DRV_MODE_B_CMD
constexpr gpio_num_t PINO_REVERSAO            = GPIO_NUM_47; // DRV_REVERSE_CMD

// Barramento I2C
constexpr i2c_port_t PORTA_I2C       = I2C_NUM_0;
constexpr gpio_num_t PINO_I2C_SDA    = GPIO_NUM_16;
constexpr gpio_num_t PINO_I2C_SCL    = GPIO_NUM_15;

// Encoders incrementais E38S6G5-600B-G24N. As entradas A/B exigem pull-ups
// externos para 3,3 V; nunca aplique 12/24 V aos GPIOs do ESP32-S3.
constexpr gpio_num_t PINO_ENCODER_ESQUERDO_A = GPIO_NUM_17; // ENC1_A
constexpr gpio_num_t PINO_ENCODER_ESQUERDO_B = GPIO_NUM_18; // ENC1_B
constexpr gpio_num_t PINO_ENCODER_DIREITO_A  = GPIO_NUM_8;  // ENC2_A
constexpr gpio_num_t PINO_ENCODER_DIREITO_B  = GPIO_NUM_9;  // ENC2_B

// Sinalização visual e sonora. Os LEDs são externos e usam um resistor em série.
constexpr gpio_num_t PINO_LED_VERDE      = GPIO_NUM_11;
constexpr gpio_num_t PINO_LED_VERMELHO   = GPIO_NUM_10;
constexpr gpio_num_t PINO_LED_AMARELO    = GPIO_NUM_12; // LED_BLUE_CMD no esquema.
// RGB endereçável integrado do DevKit com ligação no GPIO48.
constexpr gpio_num_t PINO_LED_INTEGRADO = GPIO_NUM_48;

// O buzzer deve ser passivo para permitir tons e melodias por PWM.
constexpr gpio_num_t PINO_BUZZER_PASSIVO        = GPIO_NUM_38;

// UART dos satélites
// Comunicação com o módulo da equipe.
constexpr uart_port_t UART_EQUIPE        = UART_NUM_1;
constexpr gpio_num_t PINO_UART_EQUIPE_TX = GPIO_NUM_40;
constexpr gpio_num_t PINO_UART_EQUIPE_RX = GPIO_NUM_39;

// Comunicação com o módulo de visitantes.
constexpr uart_port_t UART_VISITANTES        = UART_NUM_2;
constexpr gpio_num_t PINO_UART_VISITANTES_TX = GPIO_NUM_19;
constexpr gpio_num_t PINO_UART_VISITANTES_RX = GPIO_NUM_20;

// Cartão SD
// SPI2 do microSD conforme o esquema do Mestre.
constexpr gpio_num_t PINO_SD_CLK    = GPIO_NUM_2;
constexpr gpio_num_t PINO_SD_MOSI   = GPIO_NUM_42;
constexpr gpio_num_t PINO_SD_MISO   = GPIO_NUM_1;
constexpr gpio_num_t PINO_SD_CS     = GPIO_NUM_41;
constexpr uint32_t FREQUENCIA_SD_HZ = 2U * 1000U * 1000U;

}  // namespace configuracao
