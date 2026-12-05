// Declara operações serializadas e diagnosticáveis no barramento I2C.
#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"

struct FalhaEscritaDacI2c {
    int64_t instante_us = 0;
    int64_t espera_us = 0;
    esp_err_t erro = ESP_OK;
};

struct AdiamentoDacI2c {
    int64_t instante_us = 0;
    int64_t ocupacao_us = 0;
    uint8_t endereco_ocupante = 0;
};

struct EstatisticasI2c {
    bool inicializado = false;
    uint32_t operacoes_ok = 0;
    uint32_t erros = 0;
    uint64_t bytes_escritos = 0;
    uint64_t bytes_lidos = 0;
    uint32_t sondagens_ok = 0;
    uint32_t enderecos_ausentes = 0;
    uint32_t esperas_expiradas = 0;
    uint32_t timeouts_transferencia = 0;
    esp_err_t ultimo_erro = ESP_OK;
    FalhaEscritaDacI2c ultima_falha_dac{};
    uint32_t adiamentos_dac = 0;
    AdiamentoDacI2c ultimo_adiamento_dac{};
};

esp_err_t gerenciador_i2c_iniciar();
// A tarefa de controle reserva o barramento, faz as escritas e o libera.
bool gerenciador_i2c_tentar_reservar_dac(TickType_t limite_espera = 0);
void gerenciador_i2c_liberar_dac();
// Verifica ACK de um endereço. A ausência esperada não entra no contador de erros.
// Operações cujo prazo acaba antes da transferência retornam ESP_ERR_NOT_FINISHED.
esp_err_t gerenciador_i2c_sondar(uint8_t endereco,
                                 TickType_t tempo_limite = pdMS_TO_TICKS(100));
esp_err_t gerenciador_i2c_escrever(uint8_t endereco, const void* dados, size_t tamanho,
                                   TickType_t tempo_limite = pdMS_TO_TICKS(100),
                                   TickType_t prazo_por_tentativa = 0);
esp_err_t gerenciador_i2c_escrever_ler(uint8_t endereco, const void* comando,
                                       size_t tamanho_comando, void* resposta,
                                       size_t tamanho_resposta,
                                       TickType_t tempo_limite = pdMS_TO_TICKS(100));
EstatisticasI2c gerenciador_i2c_obter_estatisticas();
