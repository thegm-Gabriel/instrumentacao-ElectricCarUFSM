// Frequência, endereços e prazos do barramento I2C. Os pinos ficam em placa.h.
#pragma once

#include <cstdint>

namespace configuracao {

constexpr uint32_t FREQUENCIA_I2C_HZ = 400000;
constexpr uint8_t ENDERECO_MPU6050   = 0x68;
constexpr uint8_t ENDERECO_MCP4725        = 0x60;
// A0/A1 do INA228 em GND.
constexpr uint8_t ENDERECO_INA228            = 0x40;
constexpr uint8_t ENDERECO_TELA_SSD1306_PRINCIPAL   = 0x3C;
constexpr uint8_t ENDERECO_TELA_SSD1306_ALTERNATIVO = 0x3D;

// Prazo total de uma operação comum e limite de quanto ela pode ocupar o driver.
// Uma página da OLED ocupa cerca de 3 ms no fio a 400 kHz.
constexpr uint32_t TEMPO_LIMITE_I2C_MS = 100;
constexpr uint32_t PRAZO_TRANSFERENCIA_PERIFERICOS_I2C_MS = 30;

}  // namespace configuracao
