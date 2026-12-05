// Implementa a recepção, validação e aplicação de firmware OTA no satélite.
#include "servicos/ota_satelite.h"

#include <stdbool.h>
#include <string.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/task.h"
#include "protocolo_ota_satelites.h"
#include "protocolo_telemetria.h"

typedef struct {
    bool iniciado;
    bool recebendo;
    uint32_t sessao;
    uint32_t tamanho_total;
    uint32_t bytes_recebidos;
    uint32_t quadros_recebidos;
    uint32_t falhas;
    esp_err_t ultimo_erro;
    char versao_destino[24];
} situacao_servico_ota_satelite_t;

static const char *TAG = "ota_satelite";
static configuracao_servico_ota_satelite_t configuracao_atual;
static situacao_servico_ota_satelite_t situacao;
static portMUX_TYPE trava = portMUX_INITIALIZER_UNLOCKED;
static const esp_partition_t *particao_destino;
static esp_ota_handle_t manipulador_ota;
static uint8_t sha256_esperado[OTA_SATELITE_TAMANHO_SHA256];
static uint32_t proxima_sequencia;
static int64_t ultimo_dado_ms;
static bool firmware_em_observacao;
static bool validando_firmware = true;
static int64_t inicio_etapa_ms;
static uint32_t duracao_etapa_ms;

static void copiar_situacao(situacao_servico_ota_satelite_t *destino)
{
    portENTER_CRITICAL(&trava);
    *destino = situacao;
    portEXIT_CRITICAL(&trava);
}

static void registrar_erro(esp_err_t erro)
{
    portENTER_CRITICAL(&trava);
    situacao.ultimo_erro = erro;
    if (erro != ESP_OK) situacao.falhas++;
    portEXIT_CRITICAL(&trava);
}

static void limpar_transferencia(void)
{
    particao_destino = NULL;
    manipulador_ota = 0;
    memset(sha256_esperado, 0, sizeof(sha256_esperado));
    proxima_sequencia = 0;
    ultimo_dado_ms = 0;
    portENTER_CRITICAL(&trava);
    situacao.recebendo = false;
    situacao.sessao = 0;
    situacao.tamanho_total = 0;
    situacao.bytes_recebidos = 0;
    situacao.quadros_recebidos = 0;
    situacao.versao_destino[0] = '\0';
    portEXIT_CRITICAL(&trava);
}

static void abortar_transferencia(esp_err_t motivo, const char *mensagem)
{
    if (manipulador_ota != 0) (void)esp_ota_abort(manipulador_ota);
    ESP_LOGE(TAG, "%s: %s", mensagem, esp_err_to_name(motivo));
    registrar_erro(motivo);
    limpar_transferencia();
}

static esp_err_t responder(const cabecalho_quadro_ota_satelite_t *recebido,
                           codigo_resposta_ota_satelite_t codigo,
                           fase_ota_satelite_t fase, esp_err_t erro,
                           uint32_t proximo_deslocamento)
{
    if (configuracao_atual.enviar == NULL || recebido == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    const carga_resposta_ota_satelite_t resposta = {
        .codigo = (uint8_t)codigo,
        .fase = (uint8_t)fase,
        .erro_esp = (int32_t)erro,
    };
    uint8_t quadro[OTA_SATELITE_TAMANHO_CABECALHO +
                   sizeof(carga_resposta_ota_satelite_t) +
                   OTA_SATELITE_TAMANHO_CRC];
    const size_t tamanho = protocolo_ota_satelites_montar_quadro(
        quadro, sizeof(quadro), OTA_SATELITE_TIPO_RESPOSTA,
        recebido->sessao, recebido->sequencia, proximo_deslocamento,
        &resposta, sizeof(resposta));
    return tamanho == 0 ? ESP_ERR_INVALID_SIZE
                        : configuracao_atual.enviar(quadro, tamanho);
}

static esp_err_t iniciar_transferencia(
    const cabecalho_quadro_ota_satelite_t *cabecalho, const uint8_t *carga)
{
    if (cabecalho->tamanho_carga != sizeof(carga_inicio_ota_satelite_t) ||
        cabecalho->sequencia != 0 || cabecalho->deslocamento != 0) {
        (void)responder(cabecalho, OTA_SATELITE_RESPOSTA_TAMANHO_INVALIDO,
                        OTA_SATELITE_FASE_FALHA, ESP_ERR_INVALID_SIZE, 0);
        return ESP_ERR_INVALID_SIZE;
    }
    carga_inicio_ota_satelite_t inicio;
    memcpy(&inicio, carga, sizeof(inicio));
    if (inicio.tamanho_firmware == 0 ||
        memchr(inicio.versao, '\0', sizeof(inicio.versao)) == NULL) {
        (void)responder(cabecalho, OTA_SATELITE_RESPOSTA_TAMANHO_INVALIDO,
                        OTA_SATELITE_FASE_FALHA, ESP_ERR_INVALID_ARG, 0);
        return ESP_ERR_INVALID_ARG;
    }

    // A próxima gravação apagaria a imagem usada para voltar durante a observação.
    if (servico_ota_satelite_firmware_em_observacao()) {
        (void)responder(cabecalho, OTA_SATELITE_RESPOSTA_ESTADO_INVALIDO,
                        OTA_SATELITE_FASE_FALHA, ESP_ERR_INVALID_STATE, 0);
        return ESP_ERR_INVALID_STATE;
    }

    situacao_servico_ota_satelite_t atual;
    copiar_situacao(&atual);
    if (atual.recebendo && atual.sessao == cabecalho->sessao &&
        atual.bytes_recebidos == 0 &&
        atual.tamanho_total == inicio.tamanho_firmware) {
        return responder(cabecalho, OTA_SATELITE_RESPOSTA_OK,
                         OTA_SATELITE_FASE_RECEBENDO, ESP_OK, 0);
    }

    if (manipulador_ota != 0) (void)esp_ota_abort(manipulador_ota);
    limpar_transferencia();
    particao_destino = esp_ota_get_next_update_partition(NULL);
    if (particao_destino == NULL || inicio.tamanho_firmware > particao_destino->size) {
        particao_destino = NULL;
        (void)responder(cabecalho, OTA_SATELITE_RESPOSTA_TAMANHO_INVALIDO,
                        OTA_SATELITE_FASE_FALHA, ESP_ERR_INVALID_SIZE, 0);
        return ESP_ERR_INVALID_SIZE;
    }

    esp_err_t erro = esp_ota_begin(particao_destino, inicio.tamanho_firmware,
                                   &manipulador_ota);
    if (erro != ESP_OK) {
        particao_destino = NULL;
        (void)responder(cabecalho, OTA_SATELITE_RESPOSTA_GRAVACAO_FALHOU,
                        OTA_SATELITE_FASE_FALHA, erro, 0);
        registrar_erro(erro);
        return erro;
    }

    memcpy(sha256_esperado, inicio.sha256, sizeof(sha256_esperado));
    proxima_sequencia = 1;
    ultimo_dado_ms = esp_timer_get_time() / 1000;
    portENTER_CRITICAL(&trava);
    situacao.recebendo = true;
    situacao.sessao = cabecalho->sessao;
    situacao.tamanho_total = inicio.tamanho_firmware;
    situacao.bytes_recebidos = 0;
    situacao.quadros_recebidos = 0;
    memcpy(situacao.versao_destino, inicio.versao, sizeof(situacao.versao_destino));
    situacao.versao_destino[sizeof(situacao.versao_destino) - 1] = '\0';
    situacao.ultimo_erro = ESP_OK;
    portEXIT_CRITICAL(&trava);
    ESP_LOGW(TAG, "%s: recebendo firmware %s (%lu bytes) pela UART",
             configuracao_atual.nome_satelite, situacao.versao_destino,
             (unsigned long)inicio.tamanho_firmware);
    return responder(cabecalho, OTA_SATELITE_RESPOSTA_OK,
                     OTA_SATELITE_FASE_RECEBENDO, ESP_OK, 0);
}

static esp_err_t gravar_dados(const cabecalho_quadro_ota_satelite_t *cabecalho,
                              const uint8_t *carga)
{
    situacao_servico_ota_satelite_t atual;
    copiar_situacao(&atual);
    if (!atual.recebendo || cabecalho->sessao != atual.sessao) {
        (void)responder(cabecalho, OTA_SATELITE_RESPOSTA_SESSAO_INVALIDA,
                        OTA_SATELITE_FASE_FALHA, ESP_ERR_INVALID_STATE,
                        atual.bytes_recebidos);
        return ESP_ERR_INVALID_STATE;
    }
    if (cabecalho->sequencia + 1 == proxima_sequencia &&
        cabecalho->deslocamento + cabecalho->tamanho_carga == atual.bytes_recebidos) {
        return responder(cabecalho, OTA_SATELITE_RESPOSTA_OK,
                         OTA_SATELITE_FASE_RECEBENDO, ESP_OK,
                         atual.bytes_recebidos);
    }
    if (cabecalho->sequencia != proxima_sequencia) {
        (void)responder(cabecalho, OTA_SATELITE_RESPOSTA_SEQUENCIA_INVALIDA,
                        OTA_SATELITE_FASE_RECEBENDO, ESP_ERR_INVALID_STATE,
                        atual.bytes_recebidos);
        return ESP_ERR_INVALID_STATE;
    }
    if (cabecalho->deslocamento != atual.bytes_recebidos ||
        cabecalho->tamanho_carga == 0 ||
        atual.bytes_recebidos + cabecalho->tamanho_carga > atual.tamanho_total) {
        (void)responder(cabecalho, OTA_SATELITE_RESPOSTA_DESLOCAMENTO_INVALIDO,
                        OTA_SATELITE_FASE_RECEBENDO, ESP_ERR_INVALID_SIZE,
                        atual.bytes_recebidos);
        return ESP_ERR_INVALID_SIZE;
    }

    const esp_err_t erro = esp_ota_write(manipulador_ota, carga,
                                         cabecalho->tamanho_carga);
    if (erro != ESP_OK) {
        (void)responder(cabecalho, OTA_SATELITE_RESPOSTA_GRAVACAO_FALHOU,
                        OTA_SATELITE_FASE_FALHA, erro, atual.bytes_recebidos);
        abortar_transferencia(erro, "Falha ao gravar o bloco OTA");
        return erro;
    }
    proxima_sequencia++;
    ultimo_dado_ms = esp_timer_get_time() / 1000;
    portENTER_CRITICAL(&trava);
    situacao.bytes_recebidos += cabecalho->tamanho_carga;
    situacao.quadros_recebidos++;
    situacao.ultimo_erro = ESP_OK;
    const uint32_t proximo = situacao.bytes_recebidos;
    portEXIT_CRITICAL(&trava);
    return responder(cabecalho, OTA_SATELITE_RESPOSTA_OK,
                     OTA_SATELITE_FASE_RECEBENDO, ESP_OK, proximo);
}

static esp_err_t finalizar_transferencia(
    const cabecalho_quadro_ota_satelite_t *cabecalho)
{
    situacao_servico_ota_satelite_t atual;
    copiar_situacao(&atual);
    if (!atual.recebendo || cabecalho->sessao != atual.sessao ||
        cabecalho->sequencia != proxima_sequencia ||
        cabecalho->tamanho_carga != 0 || atual.bytes_recebidos != atual.tamanho_total) {
        (void)responder(cabecalho, OTA_SATELITE_RESPOSTA_ESTADO_INVALIDO,
                        OTA_SATELITE_FASE_FALHA, ESP_ERR_INVALID_STATE,
                        atual.bytes_recebidos);
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t erro = esp_ota_end(manipulador_ota);
    manipulador_ota = 0;
    if (erro == ESP_OK) {
        uint8_t sha256_obtido[OTA_SATELITE_TAMANHO_SHA256];
        erro = esp_partition_get_sha256(particao_destino, sha256_obtido);
        if (erro == ESP_OK &&
            memcmp(sha256_obtido, sha256_esperado, sizeof(sha256_obtido)) != 0) {
            erro = ESP_ERR_INVALID_CRC;
        }
    }
    if (erro == ESP_OK) {
        esp_app_desc_t descricao;
        erro = esp_ota_get_partition_description(particao_destino, &descricao);
        if (erro == ESP_OK &&
            strcmp(descricao.version, atual.versao_destino) != 0) {
            ESP_LOGE(TAG, "Versão da imagem (%s) difere do manifesto (%s)",
                     descricao.version, atual.versao_destino);
            erro = ESP_ERR_INVALID_VERSION;
        }
    }
    const esp_partition_t *particao_atual = esp_ota_get_running_partition();
    if (erro == ESP_OK) erro = esp_ota_set_boot_partition(particao_destino);
    if (erro != ESP_OK) {
        (void)responder(cabecalho, OTA_SATELITE_RESPOSTA_INTEGRIDADE_FALHOU,
                        OTA_SATELITE_FASE_FALHA, erro, atual.bytes_recebidos);
        abortar_transferencia(erro, "Imagem OTA rejeitada");
        return erro;
    }

    ESP_LOGW(TAG, "%s: firmware %s validado; reiniciando em 1 segundo",
             configuracao_atual.nome_satelite, atual.versao_destino);
    esp_err_t erro_resposta = ESP_FAIL;
    for (unsigned tentativa = 0; tentativa < 3; ++tentativa) {
        const esp_err_t atual_resposta = responder(
            cabecalho, OTA_SATELITE_RESPOSTA_OK,
            OTA_SATELITE_FASE_PRONTO_PARA_REINICIAR, ESP_OK,
            atual.bytes_recebidos);
        if (atual_resposta == ESP_OK) erro_resposta = ESP_OK;
        if (tentativa < 2) vTaskDelay(pdMS_TO_TICKS(50));
    }
    portENTER_CRITICAL(&trava);
    situacao.recebendo = false;
    situacao.ultimo_erro = erro_resposta;
    portEXIT_CRITICAL(&trava);
    if (erro_resposta != ESP_OK) {
        if (particao_atual != NULL) {
            const esp_err_t erro_restauracao =
                esp_ota_set_boot_partition(particao_atual);
            if (erro_restauracao != ESP_OK) {
                ESP_LOGE(TAG, "Falha ao restaurar a partição atual: %s",
                         esp_err_to_name(erro_restauracao));
            }
        }
        ESP_LOGE(TAG,
                 "Imagem válida, mas confirmação não foi transmitida; reinício cancelado");
        return erro_resposta;
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

static bool firmware_pendente(void)
{
    const esp_partition_t *execucao = esp_ota_get_running_partition();
    esp_ota_img_states_t estado = ESP_OTA_IMG_UNDEFINED;
    return execucao != NULL && esp_ota_get_state_partition(execucao, &estado) == ESP_OK &&
           estado == ESP_OTA_IMG_PENDING_VERIFY;
}

bool servico_ota_satelite_firmware_em_observacao(void)
{
    portENTER_CRITICAL(&trava);
    const bool pendente = firmware_em_observacao;
    portEXIT_CRITICAL(&trava);
    return pendente;
}

void servico_ota_satelite_iniciar_etapa(bool validando, uint32_t duracao_ms)
{
    const int64_t agora_ms = esp_timer_get_time() / 1000;
    portENTER_CRITICAL(&trava);
    validando_firmware = validando;
    inicio_etapa_ms = agora_ms;
    duracao_etapa_ms = duracao_ms;
    portEXIT_CRITICAL(&trava);
}

uint32_t servico_ota_satelite_estado_boot(void)
{
    portENTER_CRITICAL(&trava);
    const bool ativo = firmware_em_observacao;
    const bool validando = validando_firmware;
    const int64_t inicio_ms = inicio_etapa_ms;
    const uint32_t duracao_ms = duracao_etapa_ms;
    portEXIT_CRITICAL(&trava);

    if (!ativo) return 0u;
    const int64_t decorrido_ms = esp_timer_get_time() / 1000 - inicio_ms;
    const uint32_t percentual = duracao_ms == 0 ? 0u :
        decorrido_ms >= duracao_ms ? 100u : (uint32_t)(100 * decorrido_ms / duracao_ms);
    return ESTADO_SATELITE_OTA_EM_OBSERVACAO | CAPACIDADE_SATELITE_OTA_PROGRESSO |
        (validando ? ESTADO_SATELITE_OTA_VALIDANDO : 0u) |
        (percentual << SATELITE_OTA_PROGRESSO_DESLOCAMENTO);
}

esp_err_t servico_ota_satelite_iniciar(
    const configuracao_servico_ota_satelite_t *configuracao)
{
    if (configuracao == NULL || configuracao->nome_satelite == NULL ||
        configuracao->enviar == NULL || configuracao->tempo_limite_sem_dados_ms < 1000) {
        return ESP_ERR_INVALID_ARG;
    }
    configuracao_atual = *configuracao;
    limpar_transferencia();
    const bool em_observacao = configuracao->iniciar_em_observacao || firmware_pendente();
    portENTER_CRITICAL(&trava);
    situacao = (situacao_servico_ota_satelite_t){0};
    situacao.iniciado = true;
    firmware_em_observacao = em_observacao;
    situacao.ultimo_erro = ESP_OK;
    portEXIT_CRITICAL(&trava);
    ESP_LOGI(TAG, "%s: receptor OTA pela UART pronto; firmware atual=%s",
             configuracao_atual.nome_satelite, esp_app_get_description()->version);
    return ESP_OK;
}

esp_err_t servico_ota_satelite_confirmar_firmware_em_execucao(void)
{
    esp_err_t erro = ESP_OK;
    if (firmware_pendente()) {
        erro = esp_ota_mark_app_valid_cancel_rollback();
    }
    if (erro != ESP_OK) {
        registrar_erro(erro);
        ESP_LOGE(TAG, "Não foi possível confirmar o firmware em execução: %s",
                 esp_err_to_name(erro));
        return erro;
    }
    return ESP_OK;
}

void servico_ota_satelite_encerrar_observacao(void)
{
    portENTER_CRITICAL(&trava);
    firmware_em_observacao = false;
    portEXIT_CRITICAL(&trava);
}

esp_err_t servico_ota_satelite_processar_quadro(const uint8_t *quadro,
                                                size_t tamanho)
{
    if (!situacao.iniciado) return ESP_ERR_INVALID_STATE;
    if (!protocolo_ota_satelites_validar_quadro(quadro, tamanho)) {
        registrar_erro(ESP_ERR_INVALID_CRC);
        return ESP_ERR_INVALID_CRC;
    }
    cabecalho_quadro_ota_satelite_t cabecalho;
    memcpy(&cabecalho, quadro, sizeof(cabecalho));
    const uint8_t *carga = quadro + sizeof(cabecalho);
    switch (cabecalho.tipo) {
        case OTA_SATELITE_TIPO_INICIAR:
            return iniciar_transferencia(&cabecalho, carga);
        case OTA_SATELITE_TIPO_DADOS:
            return gravar_dados(&cabecalho, carga);
        case OTA_SATELITE_TIPO_FINALIZAR:
            return finalizar_transferencia(&cabecalho);
        case OTA_SATELITE_TIPO_CANCELAR: {
            situacao_servico_ota_satelite_t atual;
            copiar_situacao(&atual);
            if (atual.recebendo && cabecalho.sessao != atual.sessao) {
                (void)responder(&cabecalho, OTA_SATELITE_RESPOSTA_SESSAO_INVALIDA,
                                OTA_SATELITE_FASE_FALHA, ESP_ERR_INVALID_STATE,
                                atual.bytes_recebidos);
                ESP_LOGW(TAG, "%s: cancelamento OTA ignorado (sessão inválida)",
                         configuracao_atual.nome_satelite);
                return ESP_ERR_INVALID_STATE;
            }
            if (manipulador_ota != 0) (void)esp_ota_abort(manipulador_ota);
            (void)responder(&cabecalho, OTA_SATELITE_RESPOSTA_OK,
                            OTA_SATELITE_FASE_CANCELADO, ESP_OK, 0);
            limpar_transferencia();
            ESP_LOGW(TAG, "%s: transferência OTA cancelada pelo mestre",
                     configuracao_atual.nome_satelite);
            return ESP_OK;
        }
        case OTA_SATELITE_TIPO_RESPOSTA:
        default:
            return ESP_ERR_INVALID_ARG;
    }
}

void servico_ota_satelite_verificar_timeout(void)
{
    situacao_servico_ota_satelite_t atual;
    copiar_situacao(&atual);
    if (!atual.recebendo || ultimo_dado_ms == 0) return;
    const int64_t agora_ms = esp_timer_get_time() / 1000;
    if ((uint64_t)(agora_ms - ultimo_dado_ms) <=
        configuracao_atual.tempo_limite_sem_dados_ms) return;
    abortar_transferencia(ESP_ERR_TIMEOUT,
                          "Transferência OTA interrompida por inatividade");
}
