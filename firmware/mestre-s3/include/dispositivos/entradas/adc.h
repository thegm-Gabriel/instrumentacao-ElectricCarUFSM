// Leitura calibrada do pedal e última amostra bruta do mesmo canal.
#pragma once

#include <cstdint>

#include "esp_err.h"

esp_err_t leitor_pedal_iniciar();
struct AmostraBrutaPedal {
    uint16_t valor = 0;
    int64_t instante_us = 0;
    int tensao_mv = -1;
    esp_err_t resultado = ESP_ERR_INVALID_STATE;
};

AmostraBrutaPedal leitor_pedal_obter_amostra_bruta();
esp_err_t leitor_pedal_ler_mv(uint16_t* milivolts);
