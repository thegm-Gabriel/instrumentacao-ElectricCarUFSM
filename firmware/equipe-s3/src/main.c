// Inicializa e supervisiona os serviços do satélite da equipe.
#include "nucleo/configuracao.h"
#include "servicos/diagnostico_sistema.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gerenciadores/guarda_rollback_ota.h"
#include "servicos/receptor_uart.h"
#include "gerenciadores/gerenciador_wifi.h"
#include "servicos/servidor_web.h"
#include "servicos/ota_satelite.h"

static const char *TAG = "main_equipe";

static void tratar_falha_de_inicializacao(const char *servico, esp_err_t erro)
{
    ESP_LOGE(TAG, "%s indisponível: %s", servico, esp_err_to_name(erro));
    if (guarda_ota_monitorando()) {
        ESP_LOGE(TAG, "Autoteste da nova imagem falhou; solicitando rollback");
        (void)guarda_ota_solicitar_rollback(TAG, "Serviço essencial indisponível");
    }
}

void app_main(void)
{
    guarda_ota_registrar_partida(TAG);
    ESP_LOGI(TAG, "Inicializando Equipe no ESP32-C3 SuperMini Plus; motivo do reset=%d",
             (int)esp_reset_reason());
    // Diagnóstico é complementar: temperatura indisponível não impede o painel.
    (void)diagnostico_sistema_iniciar();

    // O enlace permite diagnosticar e atualizar o satélite durante uma falha de rede.
    const esp_err_t erro_uart = receptor_uart_iniciar(guarda_ota_monitorando());
    if (erro_uart != ESP_OK)
        tratar_falha_de_inicializacao("UART", erro_uart);

    esp_err_t erro = gerenciador_wifi_iniciar();
    if (erro != ESP_OK) {
        tratar_falha_de_inicializacao("Wi-Fi", erro);
        return;
    }
    // O AP e a UART seguem disponíveis entre as tentativas. Uma imagem em
    // observação recebe poucas tentativas antes de solicitar rollback.
    unsigned tentativas_pos_ota = HTTP_TENTATIVAS_INICIAIS_POS_OTA;
    while ((erro = servidor_web_iniciar()) != ESP_OK) {
        if (tentativas_pos_ota > 0 && --tentativas_pos_ota == 0)
            tratar_falha_de_inicializacao("servidor web", erro);
        ESP_LOGW(TAG, "HTTP indisponível (%s); nova tentativa em %u ms",
                 esp_err_to_name(erro), HTTP_INTERVALO_NOVA_TENTATIVA_MS);
        vTaskDelay(pdMS_TO_TICKS(HTTP_INTERVALO_NOVA_TENTATIVA_MS));
    }
    gerenciador_wifi_iniciar_portal();
    ESP_LOGI(TAG, "Painel HTTP pronto em %s", URL_IP_PORTAL_ENTRADA);
    if (erro_uart == ESP_OK && guarda_ota_monitorando()) {
        ESP_LOGI(TAG, "Observando firmware OTA antes da confirmação");
        servico_ota_satelite_iniciar_etapa(true, GUARDA_OTA_TEMPO_CONFIRMACAO_MS);
        vTaskDelay(pdMS_TO_TICKS(GUARDA_OTA_TEMPO_CONFIRMACAO_MS));
        erro = servico_ota_satelite_confirmar_firmware_em_execucao();
        if (erro != ESP_OK) {
            tratar_falha_de_inicializacao("confirmação OTA", erro);
            return;
        }
        const uint32_t observacao_ms =
            GUARDA_OTA_TEMPO_ESTABILIZACAO_MS - GUARDA_OTA_TEMPO_CONFIRMACAO_MS;
        servico_ota_satelite_iniciar_etapa(false, observacao_ms);
        vTaskDelay(pdMS_TO_TICKS(observacao_ms));
        guarda_ota_encerrar_observacao(TAG);
        servico_ota_satelite_encerrar_observacao();
    }
}
