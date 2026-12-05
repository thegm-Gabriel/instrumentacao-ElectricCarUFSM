// Implementa o atendimento de comandos binários recebidos pelo satélite.
#include "servicos/comandos_satelite.h"
#include "gerenciadores/gerenciador_wifi.h"

#include <string.h>

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define MAXIMO_TENTATIVAS 3u
#define SOLICITACAO_URGENTE (UINT32_C(1) << 31)
#define CAPACIDADES_BASICAS \
    (CAPACIDADE_COMANDO_PING | CAPACIDADE_COMANDO_VERSAO)

typedef struct {
    cabecalho_quadro_comando_t cabecalho;
    uint8_t carga[ARQUIVO_SD_CARGA_RAPIDA_MAX];
} resposta_pendente_t;

static const char *TAG = "comandos_satelite";
static configuracao_servico_comandos_satelite_t configuracao_atual;
static QueueHandle_t fila_respostas;
static QueueHandle_t fila_resposta_urgente;
static SemaphoreHandle_t mutex_solicitacao;
static SemaphoreHandle_t mutex_solicitacao_urgente;
static portMUX_TYPE trava = portMUX_INITIALIZER_UNLOCKED;
static estatisticas_servico_comandos_satelite_t estatisticas;
static uint32_t ultima_solicitacao_recebida;
static uint16_t ultimo_comando_recebido;
static size_t tamanho_ultima_resposta;
static uint8_t ultima_resposta[COMANDO_TAMANHO_MAXIMO_QUADRO];

static void registrar_erro(esp_err_t erro)
{
    portENTER_CRITICAL(&trava);
    estatisticas.ultimo_erro = erro;
    portEXIT_CRITICAL(&trava);
}

static uint32_t obter_capacidades(void)
{
    return CAPACIDADES_BASICAS | configuracao_atual.capacidades_adicionais;
}

static void copiar_texto(char *destino, size_t capacidade, const char *origem)
{
    if (destino == NULL || capacidade == 0) return;
    const char *texto = origem == NULL ? "" : origem;
    const size_t comprimento = strlen(texto);
    const size_t tamanho = comprimento < capacidade - 1
                               ? comprimento : capacidade - 1;
    memcpy(destino, texto, tamanho);
    destino[tamanho] = '\0';
}

static codigo_resposta_comando_t executar_consulta(
    const cabecalho_quadro_comando_t *cabecalho, const uint8_t *carga_solicitacao,
    uint8_t *resposta,
    uint16_t *tamanho_resposta)
{
    if (cabecalho->comando == COMANDO_OBTER_DIAGNOSTICO_SATELITE) {
        if (cabecalho->tamanho_carga != 0 || configuracao_atual.obter_diagnostico == NULL)
            return RESPOSTA_COMANDO_NAO_SUPORTADO;
        resposta_diagnostico_satelite_t dados = {0};
        if (configuracao_atual.obter_diagnostico(&dados) != ESP_OK)
            return RESPOSTA_COMANDO_ERRO_INTERNO;
        memcpy(resposta, &dados, sizeof(dados));
        *tamanho_resposta = sizeof(dados);
        return RESPOSTA_COMANDO_OK;
    }
    if (cabecalho->comando == COMANDO_OBTER_CLIENTES_WIFI_SATELITE) {
        if (cabecalho->tamanho_carga != 1 || configuracao_atual.obter_clientes_wifi == NULL)
            return RESPOSTA_COMANDO_NAO_SUPORTADO;
        resposta_clientes_wifi_satelite_t dados = {0};
        if (configuracao_atual.obter_clientes_wifi(carga_solicitacao[0], &dados) != ESP_OK)
            return RESPOSTA_COMANDO_ERRO_INTERNO;
        memcpy(resposta, &dados, sizeof(dados));
        *tamanho_resposta = sizeof(dados);
        return RESPOSTA_COMANDO_OK;
    }
    if (cabecalho->comando == COMANDO_GERIR_WIFI_SATELITE) {
        if (cabecalho->tamanho_carga != sizeof(solicitacao_gestao_wifi_satelite_t) ||
            configuracao_atual.gerir_wifi == NULL)
            return RESPOSTA_COMANDO_NAO_SUPORTADO;
        solicitacao_gestao_wifi_satelite_t solicitacao;
        resposta_gestao_wifi_satelite_t dados = {0};
        memcpy(&solicitacao, carga_solicitacao, sizeof(solicitacao));
        if (solicitacao.alvo != configuracao_atual.no_satelite ||
            configuracao_atual.gerir_wifi(&solicitacao, &dados) != ESP_OK)
            return RESPOSTA_COMANDO_ERRO_INTERNO;
        memcpy(resposta, &dados, sizeof(dados));
        *tamanho_resposta = sizeof(dados);
        return RESPOSTA_COMANDO_OK;
    }
    if (cabecalho->comando == COMANDO_AJUSTAR_RADIO_SATELITE) {
        if (cabecalho->tamanho_carga != 0) {
            perfil_radio_satelite_t perfil;
            if (cabecalho->tamanho_carga != sizeof(perfil)) return RESPOSTA_COMANDO_CARGA_INVALIDA;
            memcpy(&perfil, carga_solicitacao, sizeof(perfil));
            const esp_err_t erro = gerenciador_wifi_salvar_perfil(&perfil);
            if (erro == ESP_ERR_INVALID_ARG) return RESPOSTA_COMANDO_CARGA_INVALIDA;
            if (erro != ESP_OK) return RESPOSTA_COMANDO_ERRO_INTERNO;
        }
        resposta_radio_satelite_t dados;
        if (gerenciador_wifi_consultar_perfil(&dados) != ESP_OK)
            return RESPOSTA_COMANDO_ERRO_INTERNO;
        memcpy(resposta, &dados, sizeof(dados));
        *tamanho_resposta = sizeof(dados);
        return RESPOSTA_COMANDO_OK;
    }
    if (cabecalho->tamanho_carga != 0) return RESPOSTA_COMANDO_CARGA_INVALIDA;
    if (cabecalho->comando == COMANDO_PING) {
        const resposta_comando_ping_t dados = {
            .tempo_ativo_ms = (uint32_t)(esp_timer_get_time() / 1000),
        };
        memcpy(resposta, &dados, sizeof(dados));
        *tamanho_resposta = sizeof(dados);
        return RESPOSTA_COMANDO_OK;
    }
    if (cabecalho->comando == COMANDO_OBTER_VERSAO) {
        resposta_comando_versao_t dados = {0};
        copiar_texto(dados.versao, sizeof(dados.versao),
                     esp_app_get_description()->version);
        dados.capacidades = obter_capacidades();
        dados.no = configuracao_atual.no_satelite;
        memcpy(resposta, &dados, sizeof(dados));
        *tamanho_resposta = sizeof(dados);
        return RESPOSTA_COMANDO_OK;
    }
    if (cabecalho->comando == COMANDO_OBTER_CAPACIDADES) {
        const resposta_comando_capacidades_t dados = {
            .capacidades = obter_capacidades(),
        };
        memcpy(resposta, &dados, sizeof(dados));
        *tamanho_resposta = sizeof(dados);
        return RESPOSTA_COMANDO_OK;
    }
    return RESPOSTA_COMANDO_NAO_SUPORTADO;
}

static void processar_solicitacao(const cabecalho_quadro_comando_t *cabecalho,
                                  const uint8_t *carga_solicitacao)
{
    uint8_t repetida[COMANDO_TAMANHO_MAXIMO_QUADRO];
    size_t tamanho_repetida = 0;
    portENTER_CRITICAL(&trava);
    if (cabecalho->solicitacao == ultima_solicitacao_recebida &&
        cabecalho->comando == ultimo_comando_recebido) {
        tamanho_repetida = tamanho_ultima_resposta;
        if (tamanho_repetida != 0)
            memcpy(repetida, ultima_resposta, tamanho_repetida);
    }
    portEXIT_CRITICAL(&trava);
    if (tamanho_repetida != 0) {
        const esp_err_t erro = configuracao_atual.enviar(repetida, tamanho_repetida);
        portENTER_CRITICAL(&trava);
        estatisticas.repeticoes++;
        if (erro == ESP_OK) {
            estatisticas.respostas_enviadas++;
            estatisticas.ultimo_erro = ESP_OK;
        } else {
            estatisticas.ultimo_erro = erro;
        }
        portEXIT_CRITICAL(&trava);
        return;
    }

    uint8_t carga[COMANDO_TAMANHO_MAXIMO_CARGA] = {0};
    uint16_t tamanho_carga = 0;
    const codigo_resposta_comando_t resultado = executar_consulta(
        cabecalho, carga_solicitacao, carga, &tamanho_carga);
    uint8_t quadro[COMANDO_TAMANHO_MAXIMO_QUADRO];
    const size_t tamanho = protocolo_comandos_montar_quadro(
        quadro, sizeof(quadro), TIPO_QUADRO_COMANDO_RESPOSTA,
        configuracao_atual.no_satelite, NO_COMANDO_MESTRE,
        cabecalho->comando, cabecalho->solicitacao, resultado,
        carga, tamanho_carga);
    if (tamanho != 0) {
        portENTER_CRITICAL(&trava);
        ultima_solicitacao_recebida = cabecalho->solicitacao;
        ultimo_comando_recebido = cabecalho->comando;
        tamanho_ultima_resposta = tamanho;
        memcpy(ultima_resposta, quadro, tamanho);
        portEXIT_CRITICAL(&trava);
    }
    const esp_err_t erro = tamanho == 0 ? ESP_ERR_INVALID_SIZE
                                        : configuracao_atual.enviar(quadro, tamanho);
    portENTER_CRITICAL(&trava);
    estatisticas.solicitacoes_recebidas++;
    if (erro == ESP_OK) {
        estatisticas.respostas_enviadas++;
        estatisticas.ultimo_erro = ESP_OK;
    } else {
        estatisticas.ultimo_erro = erro;
    }
    portEXIT_CRITICAL(&trava);
}

esp_err_t servico_comandos_satelite_iniciar(
    const configuracao_servico_comandos_satelite_t *configuracao)
{
    if (configuracao == NULL || configuracao->nome_satelite == NULL ||
        configuracao->enviar == NULL ||
        (configuracao->no_satelite != NO_COMANDO_EQUIPE &&
         configuracao->no_satelite != NO_COMANDO_VISITANTES))
        return ESP_ERR_INVALID_ARG;
    if (fila_respostas != NULL && mutex_solicitacao != NULL) return ESP_OK;
    configuracao_atual = *configuracao;
    fila_respostas = xQueueCreate(4, sizeof(resposta_pendente_t));
    fila_resposta_urgente = xQueueCreate(1, sizeof(resposta_pendente_t));
    mutex_solicitacao = xSemaphoreCreateMutex();
    mutex_solicitacao_urgente = xSemaphoreCreateMutex();
    if (fila_respostas == NULL || fila_resposta_urgente == NULL ||
        mutex_solicitacao == NULL || mutex_solicitacao_urgente == NULL) {
        if (fila_respostas != NULL) vQueueDelete(fila_respostas);
        if (fila_resposta_urgente != NULL) vQueueDelete(fila_resposta_urgente);
        if (mutex_solicitacao != NULL) vSemaphoreDelete(mutex_solicitacao);
        if (mutex_solicitacao_urgente != NULL) vSemaphoreDelete(mutex_solicitacao_urgente);
        fila_respostas = NULL;
        fila_resposta_urgente = NULL;
        mutex_solicitacao = NULL;
        mutex_solicitacao_urgente = NULL;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "%s: canal bidirecional de comandos pronto",
             configuracao_atual.nome_satelite);
    return ESP_OK;
}

void servico_comandos_satelite_processar_quadro(const uint8_t *quadro,
                                                  size_t tamanho)
{
    if (fila_respostas == NULL || quadro == NULL ||
        !protocolo_comandos_validar_quadro(quadro, tamanho)) {
        portENTER_CRITICAL(&trava);
        estatisticas.quadros_invalidos++;
        estatisticas.ultimo_erro = ESP_ERR_INVALID_RESPONSE;
        portEXIT_CRITICAL(&trava);
        return;
    }
    cabecalho_quadro_comando_t cabecalho;
    memcpy(&cabecalho, quadro, sizeof(cabecalho));
    if (cabecalho.origem != NO_COMANDO_MESTRE ||
        cabecalho.destino != configuracao_atual.no_satelite) {
        portENTER_CRITICAL(&trava);
        estatisticas.quadros_invalidos++;
        estatisticas.ultimo_erro = ESP_ERR_INVALID_RESPONSE;
        portEXIT_CRITICAL(&trava);
        ESP_LOGW(TAG, "%s: identidade de comando incompatível",
                 configuracao_atual.nome_satelite);
        return;
    }
    if (cabecalho.tipo == TIPO_QUADRO_COMANDO_SOLICITACAO) {
        processar_solicitacao(&cabecalho, quadro + sizeof(cabecalho));
        return;
    }
    resposta_pendente_t pendente = {.cabecalho = cabecalho};
    if (cabecalho.tamanho_carga != 0)
        memcpy(pendente.carga, quadro + sizeof(cabecalho),
               cabecalho.tamanho_carga);
    const bool urgente = (cabecalho.solicitacao & SOLICITACAO_URGENTE) != 0;
    QueueHandle_t fila = urgente ? fila_resposta_urgente : fila_respostas;
    if (xQueueSend(fila, &pendente, 0) != pdTRUE) {
        registrar_erro(ESP_ERR_TIMEOUT);
        return;
    }
    portENTER_CRITICAL(&trava);
    estatisticas.respostas_recebidas++;
    estatisticas.ultimo_erro = ESP_OK;
    portEXIT_CRITICAL(&trava);
}

static void atualizar_informacoes_solicitacao(
    informacoes_solicitacao_comando_t *informacoes, uint32_t identificador,
    uint8_t tentativas, int64_t inicio_us)
{
    if (informacoes == NULL) return;
    informacoes->identificador = identificador;
    informacoes->tentativas = tentativas;
    informacoes->duracao_ms = (uint32_t)((esp_timer_get_time() - inicio_us) / 1000);
}

esp_err_t servico_comandos_satelite_solicitar_detalhado(
    codigo_comando_t comando, const void *carga, uint16_t tamanho_carga,
    void *resposta, size_t capacidade_resposta, uint16_t *tamanho_resposta,
    codigo_resposta_comando_t *resultado, TickType_t tempo_limite,
    informacoes_solicitacao_comando_t *informacoes)
{
    if (informacoes != NULL) memset(informacoes, 0, sizeof(*informacoes));
    if (fila_respostas == NULL || mutex_solicitacao == NULL || comando == 0 ||
        tamanho_carga > COMANDO_TAMANHO_MAXIMO_CARGA ||
        (tamanho_carga != 0 && carga == NULL) || tamanho_resposta == NULL ||
        resultado == NULL || tempo_limite == 0)
        return ESP_ERR_INVALID_ARG;
    bool urgente = false;
    if (comando == COMANDO_EXECUTAR_ACAO_MESTRE &&
        tamanho_carga == sizeof(solicitacao_acao_mestre_t)) {
        solicitacao_acao_mestre_t acao;
        memcpy(&acao, carga, sizeof(acao));
        urgente = acao.acao == ACAO_MESTRE_DEFINIR_PARADA_REMOTA && acao.valor == 1;
    }
    // IDs disjuntos deixam a parada esperar sua resposta sem travar atrás de outra operação.
    QueueHandle_t fila = urgente ? fila_resposta_urgente : fila_respostas;
    SemaphoreHandle_t mutex = urgente ? mutex_solicitacao_urgente : mutex_solicitacao;
    const int64_t inicio_us = esp_timer_get_time();
    const TickType_t inicio_total = xTaskGetTickCount();
    if (xSemaphoreTake(mutex, tempo_limite) != pdTRUE) {
        atualizar_informacoes_solicitacao(informacoes, 0, 0, inicio_us);
        return ESP_ERR_TIMEOUT;
    }

    resposta_pendente_t pendente;
    while (xQueueReceive(fila, &pendente, 0) == pdTRUE) {}
    *tamanho_resposta = 0;
    *resultado = RESPOSTA_COMANDO_TIMEOUT;
    uint32_t solicitacao = esp_random() & ~SOLICITACAO_URGENTE;
    if (solicitacao == 0) solicitacao = 1;
    if (urgente) solicitacao |= SOLICITACAO_URGENTE;
    uint8_t quadro[COMANDO_TAMANHO_MAXIMO_QUADRO];
    const size_t tamanho = protocolo_comandos_montar_quadro(
        quadro, sizeof(quadro), TIPO_QUADRO_COMANDO_SOLICITACAO,
        configuracao_atual.no_satelite, NO_COMANDO_MESTRE, comando,
        solicitacao, RESPOSTA_COMANDO_OK, carga, tamanho_carga);
    if (tamanho == 0) {
        registrar_erro(ESP_ERR_INVALID_SIZE);
        xSemaphoreGive(mutex);
        atualizar_informacoes_solicitacao(informacoes, solicitacao, 0,
                                          inicio_us);
        return ESP_ERR_INVALID_SIZE;
    }
    esp_err_t erro = ESP_ERR_TIMEOUT;
    const bool leitura_arquivo = comando == COMANDO_LER_ARQUIVO_SD || comando == COMANDO_LER_ARQUIVO_SD_RAPIDO;

    for (unsigned tentativa = 1; tentativa <= MAXIMO_TENTATIVAS; ++tentativa) {
        const TickType_t decorrido_total =
            xTaskGetTickCount() - inicio_total;
        if (decorrido_total >= tempo_limite) break;
        atualizar_informacoes_solicitacao(
            informacoes, solicitacao, (uint8_t)tentativa, inicio_us);
        if (!leitura_arquivo)
            ESP_LOGI(TAG, "%s: enviando comando %u ao mestre (tentativa %u/%u)",
                 configuracao_atual.nome_satelite, (unsigned)comando,
                 tentativa, MAXIMO_TENTATIVAS);
        erro = configuracao_atual.enviar(quadro, tamanho);
        if (erro != ESP_OK) continue;
        erro = ESP_ERR_TIMEOUT;
        portENTER_CRITICAL(&trava);
        estatisticas.solicitacoes_enviadas++;
        if (tentativa > 1) estatisticas.repeticoes++;
        portEXIT_CRITICAL(&trava);
        const TickType_t inicio = xTaskGetTickCount();
        const TickType_t decorrido_apos_envio = inicio - inicio_total;
        if (decorrido_apos_envio >= tempo_limite) break;
        const TickType_t restante_total =
            tempo_limite - decorrido_apos_envio;
        const unsigned tentativas_restantes =
            MAXIMO_TENTATIVAS - tentativa + 1;
        const TickType_t janela_tentativa =
            restante_total / tentativas_restantes;
        while (true) {
            const TickType_t decorrido = xTaskGetTickCount() - inicio;
            if (decorrido >= janela_tentativa) break;
            if (xQueueReceive(fila, &pendente, janela_tentativa - decorrido) != pdTRUE) break;
            if (pendente.cabecalho.solicitacao != solicitacao ||
                pendente.cabecalho.comando != comando) continue;
            *resultado = (codigo_resposta_comando_t)pendente.cabecalho.resultado;
            *tamanho_resposta = pendente.cabecalho.tamanho_carga;
            if (*tamanho_resposta > capacidade_resposta ||
                (*tamanho_resposta != 0 && resposta == NULL)) {
                erro = ESP_ERR_INVALID_SIZE;
            } else {
                if (*tamanho_resposta != 0)
                    memcpy(resposta, pendente.carga, *tamanho_resposta);
                erro = ESP_OK;
            }
            registrar_erro(erro);
            xSemaphoreGive(mutex);
            atualizar_informacoes_solicitacao(
                informacoes, solicitacao, (uint8_t)tentativa, inicio_us);
            if (!leitura_arquivo || *resultado != RESPOSTA_COMANDO_OK)
                ESP_LOGI(TAG,
                     "%s: resposta do mestre ao comando %u recebida; resultado=%u",
                     configuracao_atual.nome_satelite, (unsigned)comando,
                     (unsigned)*resultado);
            return erro;
        }
    }
    portENTER_CRITICAL(&trava);
    estatisticas.timeouts++;
    estatisticas.ultimo_erro = erro;
    portEXIT_CRITICAL(&trava);
    xSemaphoreGive(mutex);
    atualizar_informacoes_solicitacao(
        informacoes, solicitacao, MAXIMO_TENTATIVAS, inicio_us);
    ESP_LOGW(TAG, "%s: mestre não respondeu ao comando %u após %u tentativas",
             configuracao_atual.nome_satelite, (unsigned)comando,
             MAXIMO_TENTATIVAS);
    return erro;
}

estatisticas_servico_comandos_satelite_t
servico_comandos_satelite_obter_estatisticas(void)
{
    portENTER_CRITICAL(&trava);
    const estatisticas_servico_comandos_satelite_t copia = estatisticas;
    portEXIT_CRITICAL(&trava);
    return copia;
}
