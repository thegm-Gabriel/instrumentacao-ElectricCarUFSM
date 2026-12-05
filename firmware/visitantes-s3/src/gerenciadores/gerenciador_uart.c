// Configura a UART e executa as operações de recepção e transmissão.
#include "gerenciadores/gerenciador_uart.h"

#include <limits.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "nucleo/configuracao.h"

static const char *TAG = "gerenciador_uart";
static QueueHandle_t fila_eventos;
static SemaphoreHandle_t mutex_tx;
static int64_t proximo_log_us;

// O receptor é o único consumidor da fila e do buffer RX.
static bool resincronizar_recepcao(void)
{
    uart_event_t evento;
    bool perdeu_bytes = false;
    for (unsigned i = 0; i < 32 && xQueueReceive(fila_eventos, &evento, 0) == pdTRUE; i++) {
        if (evento.type == UART_FIFO_OVF) perdeu_bytes = true;
        if (evento.type == UART_DATA) continue;
        const int64_t agora_us = esp_timer_get_time();
        if (agora_us >= proximo_log_us) {
            proximo_log_us = agora_us + 5000000;
            ESP_LOGW(TAG, "Evento RX UART %d", evento.type);
        }
    }
    if (perdeu_bytes) (void)uart_flush_input(UART_TELEMETRIA);
    return perdeu_bytes;
}

esp_err_t gerenciador_uart_iniciar(void)
{
    if (fila_eventos != NULL) return ESP_OK;
    if (mutex_tx == NULL) mutex_tx = xSemaphoreCreateMutex();
    if (mutex_tx == NULL) return ESP_ERR_NO_MEM;

    const uart_config_t configuracao = {
        .baud_rate = UART_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t erro = uart_driver_install(
        UART_TELEMETRIA, UART_TAMANHO_BUFFER, 0, 32, &fila_eventos, 0);
    if (erro != ESP_OK) {
        fila_eventos = NULL;
        return erro;
    }

    erro = uart_param_config(UART_TELEMETRIA, &configuracao);
    if (erro == ESP_OK) {
        erro = uart_set_pin(UART_TELEMETRIA, PINO_UART_TX, PINO_UART_RX,
                            UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    // Mantém o nível de repouso quando o TX do Mestre está em alta impedância.
    if (erro == ESP_OK) erro = gpio_pullup_en(PINO_UART_RX);
    if (erro != ESP_OK) {
        (void)uart_driver_delete(UART_TELEMETRIA);
        fila_eventos = NULL;
        return erro;
    }

    ESP_LOGI(TAG, "UART visitantes: RX GPIO %d, TX GPIO %d, %d baud",
             PINO_UART_RX, PINO_UART_TX, UART_BAUD_RATE);
    return ESP_OK;
}

int gerenciador_uart_receber(void *buffer, size_t capacidade, TickType_t tempo_limite)
{
    if (buffer == NULL || capacidade == 0 || capacidade > INT_MAX || fila_eventos == NULL)
        return -1;
    if (resincronizar_recepcao()) return -1;
    int recebidos = uart_read_bytes(UART_TELEMETRIA, buffer, 1, tempo_limite);
    if (recebidos == 1 && capacidade > 1) {
        const int disponiveis = uart_read_bytes(
            UART_TELEMETRIA, (uint8_t *)buffer + 1, capacidade - 1, 0);
        if (disponiveis > 0) recebidos += disponiveis;
    }
    return resincronizar_recepcao() ? -1 : recebidos;
}

esp_err_t gerenciador_uart_enviar(const void *dados, size_t tamanho)
{
    if (dados == NULL || tamanho == 0 || tamanho > INT_MAX) return ESP_ERR_INVALID_ARG;
    if (fila_eventos == NULL) return ESP_ERR_INVALID_STATE;
    const TickType_t prazo = pdMS_TO_TICKS(UART_TEMPO_LIMITE_TX_MS);
    if (xSemaphoreTake(mutex_tx, prazo) != pdTRUE) return ESP_ERR_TIMEOUT;
    const int escritos = uart_write_bytes(UART_TELEMETRIA, dados, tamanho);
    const esp_err_t erro = escritos == (int)tamanho
        ? uart_wait_tx_done(UART_TELEMETRIA, prazo) : ESP_FAIL;
    xSemaphoreGive(mutex_tx);
    return erro;
}
