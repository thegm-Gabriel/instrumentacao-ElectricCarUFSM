// Declara a recepção de telemetria, comandos e OTA pela UART.
#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "nucleo/dados_telemetria.h"

esp_err_t receptor_uart_iniciar(bool ota_em_observacao);
void receptor_uart_obter_dados(dados_telemetria_t *dados);
