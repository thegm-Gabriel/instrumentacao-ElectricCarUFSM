// Implementa as rotas HTTP e publica a telemetria recebida.
#include "servicos/servidor_web.h"

#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "nucleo/configuracao.h"
#include "servicos/diagnostico_sistema.h"
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gerenciadores/gerenciador_wifi.h"
#include "gerenciadores/gerenciador_uart.h"
#include "servicos/painel_web.h"
#include "protocolo_comandos.h"
#include "servicos/receptor_uart.h"
#include "servicos/comandos_satelite.h"
#include "servicos/ota_satelite.h"

static const char *TAG = "servidor_web";
static httpd_handle_t servidor_http;
static atomic_bool servidor_http_pronto;
static SemaphoreHandle_t vagas_api_mestre_consultas;
static SemaphoreHandle_t vaga_api_mestre_acao;
static SemaphoreHandle_t vaga_api_mestre_parada;
static SemaphoreHandle_t vaga_api_arquivos_sd;
static StaticSemaphore_t memoria_vaga_api_mestre_parada;
static StaticTask_t memoria_tarefa_api_mestre_parada;
static TaskHandle_t tarefa_api_mestre_parada;
static httpd_req_t *requisicao_api_mestre_parada;
#define PILHA_API_MESTRE_BYTES 8192
#define MAXIMO_CONSULTAS_MESTRE_SIMULTANEAS 1
_Alignas(portBYTE_ALIGNMENT) static StackType_t pilha_api_mestre_parada[
    PILHA_API_MESTRE_BYTES / sizeof(StackType_t)];

static bool host_do_painel(httpd_req_t *req)
{
    char host[sizeof(WIFI_IP_AP_TEXTO ":80")];
    return httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) == ESP_OK &&
           (strcmp(host, WIFI_IP_AP_TEXTO) == 0 ||
            strcmp(host, WIFI_IP_AP_TEXTO ":80") == 0);
}

static bool requisicao_local(httpd_req_t *req)
{
    if (!host_do_painel(req)) return false;
    if (req->method != HTTP_POST) return true;

    char origem[sizeof(URL_IP_LOCAL_BASE ":80")];
    const esp_err_t erro = httpd_req_get_hdr_value_str(req, "Origin", origem, sizeof(origem));
    if (erro == ESP_OK)
        return strcmp(origem, URL_IP_LOCAL_BASE) == 0 ||
               strcmp(origem, URL_IP_LOCAL_BASE ":80") == 0;
    if (erro != ESP_ERR_NOT_FOUND) return false;

    // Clientes locais sem cabeçalhos de navegador continuam compatíveis.
    char sitio[16];
    const esp_err_t erro_sitio =
        httpd_req_get_hdr_value_str(req, "Sec-Fetch-Site", sitio, sizeof(sitio));
    return erro_sitio == ESP_ERR_NOT_FOUND ||
           (erro_sitio == ESP_OK && strcmp(sitio, "same-origin") == 0);
}

static esp_err_t rejeitar_origem(httpd_req_t *req)
{
    httpd_resp_set_status(req, "403 Forbidden");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "{\"ok\":false,\"erro\":\"Use o endereco local do painel.\"}");
}

static esp_err_t responder_redirecionamento_cativo(httpd_req_t *requisicao,
                                                   httpd_err_code_t codigo);

static esp_err_t receber_corpo_texto(httpd_req_t *requisicao, char *corpo,
                                     size_t capacidade)
{
    if (capacidade == 0 ||
        (size_t)requisicao->content_len >= capacidade) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t recebido = 0;
    while (recebido < (size_t)requisicao->content_len) {
        const int trecho = httpd_req_recv(
            requisicao, corpo + recebido,
            (size_t)requisicao->content_len - recebido);
        if (trecho <= 0) return ESP_FAIL;
        recebido += (size_t)trecho;
    }
    corpo[recebido] = '\0';
    return ESP_OK;
}

static esp_err_t responder_clientes_wifi(httpd_req_t *requisicao)
{
    if (!requisicao_local(requisicao)) return rejeitar_origem(requisicao);
    situacao_clientes_wifi_t situacao;
    const esp_err_t erro = gerenciador_wifi_obter_clientes(&situacao);
    if (erro != ESP_OK) return httpd_resp_send_err(requisicao,
        HTTPD_500_INTERNAL_SERVER_ERROR, "lista Wi-Fi indisponivel");
    char json[1536];
    int usados = snprintf(json, sizeof(json),
        "{\"ok\":true,\"limite_sessao_minutos\":%u,\"quantidade\":%u,\"clientes\":[",
        (unsigned)situacao.limite_sessao_minutos, (unsigned)situacao.quantidade);
    for (unsigned i = 0; i < situacao.quantidade && usados > 0 && usados < (int)sizeof(json); ++i) {
        const cliente_wifi_ap_t *cliente = &situacao.clientes[i];
        usados += snprintf(json + usados, sizeof(json) - (size_t)usados,
            "%s{\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\",\"aid\":%u,\"conectado_ms\":%lu}",
            i ? "," : "", cliente->mac[0], cliente->mac[1], cliente->mac[2],
            cliente->mac[3], cliente->mac[4], cliente->mac[5],
            (unsigned)cliente->aid, (unsigned long)cliente->conectado_ms);
    }
    if (usados < 0 || usados >= (int)sizeof(json) - 3)
        return httpd_resp_send_err(requisicao, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "lista Wi-Fi excedeu buffer");
    usados += snprintf(json + usados, sizeof(json) - (size_t)usados, "]}");
    httpd_resp_set_hdr(requisicao, "Cache-Control", "no-store, max-age=0");
    httpd_resp_set_type(requisicao, "application/json");
    return httpd_resp_send(requisicao, json, usados);
}

static esp_err_t responder_limite_wifi(httpd_req_t *requisicao)
{
    if (!requisicao_local(requisicao)) return rejeitar_origem(requisicao);
    char corpo[128];
    if (requisicao->content_len == 0 ||
        receber_corpo_texto(requisicao, corpo, sizeof(corpo)) != ESP_OK)
        return httpd_resp_send_err(requisicao, HTTPD_400_BAD_REQUEST, "corpo invalido");
    const char *campo = strstr(corpo, "\"minutos\"");
    if (!campo || !(campo = strchr(campo, ':')))
        return httpd_resp_send_err(requisicao, HTTPD_400_BAD_REQUEST, "minutos ausentes");
    ++campo;
    while (*campo == ' ' || *campo == '\t') ++campo;
    char *fim = NULL;
    const unsigned long minutos = strtoul(campo, &fim, 10);
    if (fim == campo || minutos > 1440 || (*fim != '}' && *fim != ',' && *fim != ' '))
        return httpd_resp_send_err(requisicao, HTTPD_400_BAD_REQUEST, "minutos invalidos");
    const esp_err_t erro = gerenciador_wifi_definir_limite_sessao((uint16_t)minutos);
    if (erro != ESP_OK) return httpd_resp_send_err(requisicao,
        HTTPD_500_INTERNAL_SERVER_ERROR, "nao foi possivel salvar limite");
    char json[72];
    const int tamanho = snprintf(json, sizeof(json),
        "{\"ok\":true,\"limite_sessao_minutos\":%lu}", minutos);
    httpd_resp_set_type(requisicao, "application/json");
    return httpd_resp_send(requisicao, json, tamanho);
}

static esp_err_t responder_desconexao_wifi(httpd_req_t *requisicao)
{
    if (!requisicao_local(requisicao)) return rejeitar_origem(requisicao);
    char corpo[128];
    if (requisicao->content_len == 0 ||
        receber_corpo_texto(requisicao, corpo, sizeof(corpo)) != ESP_OK)
        return httpd_resp_send_err(requisicao, HTTPD_400_BAD_REQUEST, "corpo invalido");
    const char *campo = strstr(corpo, "\"mac\"");
    if (!campo || !(campo = strchr(campo, ':')) || !(campo = strchr(campo, '"')))
        return httpd_resp_send_err(requisicao, HTTPD_400_BAD_REQUEST, "MAC ausente");
    unsigned partes[6];
    ++campo;
    if (strlen(campo) < 18 || campo[2] != ':' || campo[5] != ':' ||
        campo[8] != ':' || campo[11] != ':' || campo[14] != ':' ||
        campo[17] != '"' ||
        sscanf(campo, "%2x:%2x:%2x:%2x:%2x:%2x",
               &partes[0], &partes[1], &partes[2],
               &partes[3], &partes[4], &partes[5]) != 6)
        return httpd_resp_send_err(requisicao, HTTPD_400_BAD_REQUEST, "MAC invalido");
    uint8_t mac[6];
    for (unsigned i = 0; i < 6; ++i) mac[i] = (uint8_t)partes[i];
    const esp_err_t erro = gerenciador_wifi_desconectar_cliente(mac);
    if (erro != ESP_OK) return httpd_resp_send_err(requisicao,
        HTTPD_404_NOT_FOUND, "cliente nao esta conectado");
    httpd_resp_set_type(requisicao, "application/json");
    return httpd_resp_send(requisicao, "{\"ok\":true}", HTTPD_RESP_USE_STRLEN);
}

static bool aceita_gzip(httpd_req_t *req)
{
    char cabecalho[128];
    if (httpd_req_get_hdr_value_str(req, "Accept-Encoding", cabecalho,
                                    sizeof(cabecalho)) != ESP_OK) return false;
    char *restante;
    for (char *item = strtok_r(cabecalho, ",", &restante); item != NULL;
         item = strtok_r(NULL, ",", &restante)) {
        item += strspn(item, " \t");
        const size_t tamanho = strcspn(item, " \t;");
        if (tamanho != 4 || strncasecmp(item, "gzip", tamanho) != 0) continue;
        const char *parametro = item + tamanho;
        parametro += strspn(parametro, " \t");
        if (*parametro == '\0') return true;
        if (*parametro != ';') return false;
        ++parametro;
        parametro += strspn(parametro, " \t");
        if (strncasecmp(parametro, "q=", 2) != 0) return false;
        char *fim;
        const float qualidade = strtof(parametro + 2, &fim);
        return qualidade > 0 && qualidade <= 1 && fim[strspn(fim, " \t")] == '\0';
    }
    return false;
}

static esp_err_t responder_painel(httpd_req_t *requisicao)
{
    if (!host_do_painel(requisicao))
        return responder_redirecionamento_cativo(requisicao, HTTPD_404_NOT_FOUND);
    const bool gzip = aceita_gzip(requisicao);
    httpd_resp_set_hdr(requisicao, "Cache-Control", "no-store, max-age=0");
    httpd_resp_set_hdr(requisicao, "Vary", "Accept-Encoding");
    httpd_resp_set_hdr(requisicao, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(requisicao, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_type(requisicao, "text/html; charset=utf-8");
    if (gzip) httpd_resp_set_hdr(requisicao, "Content-Encoding", "gzip");
    const esp_err_t erro = httpd_resp_send(requisicao,
        gzip ? PAGINA_WEB_GZIP : PAGINA_WEB,
        gzip ? (ssize_t)PAGINA_WEB_GZIP_TAMANHO : HTTPD_RESP_USE_STRLEN);
    if (erro != ESP_OK)
        ESP_LOGW(TAG, "Falha ao enviar a página (%s): %s",
                 gzip ? "gzip" : "HTML", esp_err_to_name(erro));
    return erro;
}

static esp_err_t responder_logo(httpd_req_t *requisicao)
{
    if (!requisicao_local(requisicao)) return rejeitar_origem(requisicao);
    httpd_resp_set_type(requisicao, "image/png");
    httpd_resp_set_hdr(requisicao, "Cache-Control", "public, max-age=86400");
    return httpd_resp_send(requisicao, LOGO_WEB_PNG, (ssize_t)LOGO_WEB_PNG_TAMANHO);
}

static void escapar_texto_json(char *destino, size_t capacidade,
                               const char *origem)
{
    if (destino == NULL || capacidade == 0) return;
    size_t saida = 0;
    for (size_t entrada = 0; origem != NULL && origem[entrada] != '\0' &&
                            saida + 1 < capacidade; ++entrada) {
        const unsigned char caractere = (unsigned char)origem[entrada];
        if ((caractere == '"' || caractere == '\\') && saida + 2 < capacidade) {
            destino[saida++] = '\\';
            destino[saida++] = (char)caractere;
        } else if (caractere >= 0x20) {
            destino[saida++] = (char)caractere;
        }
    }
    destino[saida] = '\0';
}

static codigo_comando_t localizar_consulta_mestre(const char *consulta)
{
    if (strcmp(consulta, "controle_remoto") == 0) return COMANDO_OBTER_CONTROLE_REMOTO;
    if (strcmp(consulta, "ajustes_desenvolvedor") == 0) return COMANDO_OBTER_AJUSTES_DESENVOLVEDOR;
    if (strcmp(consulta, "ping") == 0) return COMANDO_PING;
    if (strcmp(consulta, "versao") == 0) return COMANDO_OBTER_VERSAO;
    if (strcmp(consulta, "saude") == 0) return COMANDO_OBTER_SAUDE;
    if (strcmp(consulta, "telemetria") == 0) return COMANDO_OBTER_TELEMETRIA;
    if (strcmp(consulta, "consumo_veiculo") == 0) return COMANDO_OBTER_CONSUMO_VEICULO;
    if (strcmp(consulta, "uart") == 0) return COMANDO_OBTER_ESTADO_UART;
    if (strcmp(consulta, "ota") == 0) return COMANDO_OBTER_ESTADO_OTA;
    if (strcmp(consulta, "wifi") == 0) return COMANDO_OBTER_ESTADO_WIFI;
    if (strcmp(consulta, "diagnostico_mestre") == 0)
        return COMANDO_OBTER_DIAGNOSTICO_MESTRE;
    if (strcmp(consulta, "sensores") == 0)
        return COMANDO_OBTER_SENSORES_MESTRE;
    if (strcmp(consulta, "logs_terminal") == 0)
        return COMANDO_OBTER_LOGS_TERMINAL;
    if (strcmp(consulta, "tarefas_mestre") == 0)
        return COMANDO_OBTER_TAREFAS_MESTRE;
    if (strcmp(consulta, "configuracao") == 0)
        return COMANDO_OBTER_CONFIGURACAO_MESTRE;
    if (strcmp(consulta, "registro_autonomia") == 0)
        return COMANDO_REGISTRO_AUTONOMIA;
    if (strcmp(consulta, "sincronizacao") == 0)
        return COMANDO_OBTER_ESTADO_SINCRONIZACAO;
    if (strcmp(consulta, "simulador") == 0)
        return COMANDO_OBTER_ESTADO_SIMULADOR;
    if (strcmp(consulta, "rede_wifi_salva") == 0)
        return COMANDO_OBTER_REDE_WIFI_SALVA;
    if (strcmp(consulta, "satelite_equipe_ping") == 0 ||
        strcmp(consulta, "satelite_equipe_versao") == 0 ||
        strcmp(consulta, "satelite_visitantes_ping") == 0 ||
        strcmp(consulta, "satelite_visitantes_versao") == 0 ||
        strcmp(consulta, "satelite_visitantes_diagnostico") == 0 ||
        strcmp(consulta, "satelite_visitantes_clientes") == 0)
        return COMANDO_CONSULTAR_SATELITE;
    if (strcmp(consulta, "satelite_equipe_radio") == 0 ||
        strcmp(consulta, "satelite_visitantes_radio") == 0)
        return COMANDO_AJUSTAR_RADIO_SATELITE;
    if (strcmp(consulta, "satelite_visitantes_limite") == 0 ||
        strcmp(consulta, "satelite_visitantes_kick") == 0)
        return COMANDO_GERIR_WIFI_SATELITE;
    if (strcmp(consulta, "verificar_ota") == 0)
        return COMANDO_SOLICITAR_VERIFICACAO_OTA;
    if (strcmp(consulta, "autorizar_mestre") == 0)
        return COMANDO_AUTORIZAR_OTA_MESTRE;
    if (strcmp(consulta, "autorizar_equipe") == 0)
        return COMANDO_AUTORIZAR_OTA_EQUIPE;
    if (strcmp(consulta, "autorizar_visitantes") == 0)
        return COMANDO_AUTORIZAR_OTA_VISITANTES;
    if (strcmp(consulta, "autorizar_todos") == 0)
        return COMANDO_AUTORIZAR_OTA_TODOS;
    if (strcmp(consulta, "cancelar_ota") == 0) return COMANDO_CANCELAR_OTA;
    if (strcmp(consulta, "resumo_terminal") == 0)
        return COMANDO_SOLICITAR_RESUMO_TERMINAL;
    if (strcmp(consulta, "limite_marcha") == 0 ||
        strcmp(consulta, "limite_acelerador") == 0 ||
        strcmp(consulta, "zona_morta_pedal") == 0 ||
        strcmp(consulta, "tensao_minima_dac") == 0 ||
        strcmp(consulta, "definir_reversao") == 0 ||
        strcmp(consulta, "permitir_re") == 0 ||
        strcmp(consulta, "velocidade_maxima") == 0 ||
        strcmp(consulta, "aceleracao_maxima") == 0 ||
        strcmp(consulta, "parada_remota") == 0 ||
        strcmp(consulta, "parada_emergencia") == 0 ||
        strcmp(consulta, "ajuste_desenvolvedor") == 0 ||
        strcmp(consulta, "testar_saida") == 0 ||
        strcmp(consulta, "alternar_relatorios") == 0 ||
        strcmp(consulta, "zerar_percurso") == 0 ||
        strcmp(consulta, "sincronizar_google") == 0 ||
        strcmp(consulta, "intervalo_relatorio") == 0 ||
        strcmp(consulta, "intervalo_ota") == 0 ||
        strcmp(consulta, "intervalo_telemetria_ota") == 0 ||
        strcmp(consulta, "wifi_preparar") == 0 ||
        strcmp(consulta, "wifi_conectar_preparada") == 0 ||
        strcmp(consulta, "wifi_salvar_preparada") == 0 ||
        strcmp(consulta, "wifi_conectar_salva") == 0 ||
        strcmp(consulta, "wifi_excluir_salva") == 0 ||
        strcmp(consulta, "wifi_automatico") == 0 ||
        strcmp(consulta, "wifi_alterar_principal") == 0 ||
        strcmp(consulta, "wifi_principal_salva") == 0 ||
        strcmp(consulta, "wifi_restaurar_principal") == 0 ||
        strcmp(consulta, "wifi_politica") == 0 ||
        strcmp(consulta, "wifi_restaurar_politica") == 0 ||
        strcmp(consulta, "simulador_telemetria") == 0) {
        return COMANDO_EXECUTAR_ACAO_MESTRE;
    }
    return 0;
}

static bool comando_exige_confirmacao(codigo_comando_t comando)
{
    switch (comando) {
        case COMANDO_SOLICITAR_VERIFICACAO_OTA:
        case COMANDO_AUTORIZAR_OTA_MESTRE:
        case COMANDO_AUTORIZAR_OTA_EQUIPE:
        case COMANDO_AUTORIZAR_OTA_VISITANTES:
        case COMANDO_AUTORIZAR_OTA_TODOS:
        case COMANDO_CANCELAR_OTA:
        case COMANDO_SOLICITAR_RESUMO_TERMINAL:
        case COMANDO_EXECUTAR_ACAO_MESTRE:
        case COMANDO_GERIR_WIFI_SATELITE:
            return true;
        default:
            return false;
    }
}

static acao_mestre_t localizar_acao_mestre(const char *consulta)
{
    if (strcmp(consulta, "testar_saida") == 0)
        return ACAO_MESTRE_TESTAR_SAIDA;
    if (strcmp(consulta, "sensores") == 0)
        return ACAO_MESTRE_DEFINIR_SENSOR;
    if (strcmp(consulta, "wifi_restaurar_politica") == 0)
        return ACAO_MESTRE_RESTAURAR_POLITICA_WIFI;
    if (strcmp(consulta, "logs_terminal") == 0)
        return ACAO_MESTRE_DEFINIR_LOGS_TERMINAL;
    if (strcmp(consulta, "limite_marcha") == 0) return ACAO_MESTRE_DEFINIR_LIMITE_MARCHA;
    if (strcmp(consulta, "limite_acelerador") == 0) return ACAO_MESTRE_DEFINIR_LIMITE_ACELERADOR;
    if (strcmp(consulta, "zona_morta_pedal") == 0) return ACAO_MESTRE_DEFINIR_ZONA_MORTA_PEDAL;
    if (strcmp(consulta, "tensao_minima_dac") == 0) return ACAO_MESTRE_DEFINIR_TENSAO_MINIMA_DAC;
    if (strcmp(consulta, "definir_reversao") == 0) return ACAO_MESTRE_DEFINIR_REVERSAO;
    if (strcmp(consulta, "permitir_re") == 0) return ACAO_MESTRE_PERMITIR_REVERSAO;
    if (strcmp(consulta, "velocidade_maxima") == 0) return ACAO_MESTRE_DEFINIR_VELOCIDADE_MAXIMA;
    if (strcmp(consulta, "aceleracao_maxima") == 0) return ACAO_MESTRE_DEFINIR_ACELERACAO_MAXIMA;
    if (strcmp(consulta, "parada_remota") == 0 || strcmp(consulta, "parada_emergencia") == 0)
        return ACAO_MESTRE_DEFINIR_PARADA_REMOTA;
    if (strcmp(consulta, "ajuste_desenvolvedor") == 0)
        return ACAO_MESTRE_DEFINIR_AJUSTE_DESENVOLVEDOR;
    if (strcmp(consulta, "alternar_relatorios") == 0)
        return ACAO_MESTRE_ALTERNAR_RELATORIOS;
    if (strcmp(consulta, "zerar_percurso") == 0)
        return ACAO_MESTRE_ZERAR_PERCURSO;
    if (strcmp(consulta, "sincronizar_google") == 0)
        return ACAO_MESTRE_SINCRONIZAR_GOOGLE;
    if (strcmp(consulta, "intervalo_relatorio") == 0)
        return ACAO_MESTRE_DEFINIR_INTERVALO_RELATORIO;
    if (strcmp(consulta, "intervalo_ota") == 0)
        return ACAO_MESTRE_DEFINIR_INTERVALO_OTA;
    if (strcmp(consulta, "intervalo_telemetria_ota") == 0)
        return ACAO_MESTRE_DEFINIR_INTERVALO_TELEMETRIA_OTA;
    if (strcmp(consulta, "wifi_preparar") == 0)
        return ACAO_MESTRE_PREPARAR_REDE_WIFI;
    if (strcmp(consulta, "wifi_conectar_preparada") == 0)
        return ACAO_MESTRE_CONECTAR_REDE_WIFI_PREPARADA;
    if (strcmp(consulta, "wifi_salvar_preparada") == 0)
        return ACAO_MESTRE_SALVAR_REDE_WIFI_PREPARADA;
    if (strcmp(consulta, "wifi_conectar_salva") == 0)
        return ACAO_MESTRE_CONECTAR_REDE_WIFI_SALVA;
    if (strcmp(consulta, "wifi_excluir_salva") == 0)
        return ACAO_MESTRE_EXCLUIR_REDE_WIFI_SALVA;
    if (strcmp(consulta, "wifi_automatico") == 0)
        return ACAO_MESTRE_DEFINIR_WIFI_AUTOMATICO;
    if (strcmp(consulta, "wifi_alterar_principal") == 0)
        return ACAO_MESTRE_ALTERAR_REDE_WIFI_PRINCIPAL;
    if (strcmp(consulta, "wifi_principal_salva") == 0)
        return ACAO_MESTRE_DEFINIR_REDE_WIFI_SALVA_COMO_PRINCIPAL;
    if (strcmp(consulta, "wifi_restaurar_principal") == 0)
        return ACAO_MESTRE_RESTAURAR_REDE_WIFI_PRINCIPAL;
    if (strcmp(consulta, "wifi_politica") == 0)
        return ACAO_MESTRE_DEFINIR_POLITICA_WIFI;
    if (strcmp(consulta, "simulador_telemetria") == 0)
        return ACAO_MESTRE_DEFINIR_SIMULADOR;
    return 0;
}

static bool converter_uint32(const char *texto, uint32_t *valor)
{
    if (texto == NULL || valor == NULL || texto[0] == '\0') return false;
    char *fim = NULL;
    const unsigned long numero = strtoul(texto, &fim, 10);
    if (fim == texto || *fim != '\0' || numero > UINT32_MAX) return false;
    *valor = (uint32_t)numero;
    return true;
}

static char *proximo_campo(char **cursor)
{
    if (cursor == NULL || *cursor == NULL) return NULL;
    char *campo = *cursor;
    char *fim = strchr(campo, '\n');
    if (fim == NULL) {
        *cursor = NULL;
    } else {
        *fim = '\0';
        *cursor = fim + 1;
    }
    return campo;
}

static bool preparar_registro_autonomia(char *corpo, solicitacao_registro_autonomia_t *pedido)
{
    char *cursor = corpo;
    const char *acao = proximo_campo(&cursor);
    if (strcmp(acao, "parar") == 0) {
        pedido->operacao = AUTONOMIA_PARAR;
        return cursor == NULL;
    }
    if (strcmp(acao, "encerrar") == 0) {
        if (!cursor || strlen(cursor) >= sizeof(pedido->nome)) return false;
        strcpy(pedido->nome, cursor);
        pedido->operacao = AUTONOMIA_FECHAR_ENSAIO;
        return autonomia_nome_valido(pedido->nome);
    }
    if (strcmp(acao, "gravar") == 0) pedido->operacao = AUTONOMIA_GRAVAR_SESSAO;
    else if (strcmp(acao, "adicionar") == 0) pedido->operacao = AUTONOMIA_ADICIONAR_CICLO;
    else if (strcmp(acao, "iniciar") == 0) pedido->operacao = AUTONOMIA_INICIAR;
    else return false;
    const char *nome = proximo_campo(&cursor);
    uint32_t tipo, piso, duracao, distancia;
    if (!nome || strlen(nome) >= sizeof(pedido->nome) ||
        !converter_uint32(proximo_campo(&cursor), &tipo) || !autonomia_tipo_teste_valido(tipo) ||
        !converter_uint32(proximo_campo(&cursor), &piso) || piso > AUTONOMIA_OUTRO_PISO ||
        !converter_uint32(proximo_campo(&cursor), &duracao) ||
        !converter_uint32(proximo_campo(&cursor), &distancia)) return false;
    const char *condutor = proximo_campo(&cursor);
    if (!condutor || strlen(condutor) >= sizeof(pedido->condutor) || !cursor ||
        strlen(cursor) >= sizeof(pedido->observacao)) return false;
    pedido->tipo = (uint8_t)tipo;
    pedido->piso = (uint8_t)piso;
    pedido->duracao_s = duracao;
    pedido->distancia_m = distancia;
    strcpy(pedido->nome, nome);
    strcpy(pedido->condutor, condutor);
    strcpy(pedido->observacao, cursor);
    return autonomia_configuracao_valida(pedido);
}

static bool preparar_acao_mestre(const char *consulta, char *corpo,
                                 solicitacao_acao_mestre_t *solicitacao)
{
    *solicitacao = (solicitacao_acao_mestre_t){0};
    solicitacao->acao = (uint8_t)localizar_acao_mestre(consulta);
    if (solicitacao->acao == 0) return false;
    char *cursor = corpo;
    char *campo = NULL;
    uint32_t valor = 0;
    if (strcmp(consulta, "parada_emergencia") == 0) {
        if (strcmp(corpo, "1") != 0) return false;
        solicitacao->valor = 1;
        return true;
    }
    switch ((acao_mestre_t)solicitacao->acao) {
        case ACAO_MESTRE_TESTAR_SAIDA:
            if (!converter_uint32(proximo_campo(&cursor), &valor) ||
                valor < TESTE_SAIDA_BUZZER || valor > TESTE_SAIDA_DAC)
                return false;
            campo = proximo_campo(&cursor);
            if (campo == NULL || !campo[0] || strlen(campo) >= sizeof(solicitacao->texto))
                return false;
            solicitacao->alvo = (uint8_t)valor;
            if (cursor != NULL) {
                uint32_t frequencia_hz, duracao_ms;
                if (valor != TESTE_SAIDA_BUZZER ||
                    !converter_uint32(proximo_campo(&cursor), &frequencia_hz) ||
                    !converter_uint32(proximo_campo(&cursor), &duracao_ms) ||
                    cursor != NULL || !teste_buzzer_parametros_validos(frequencia_hz, duracao_ms))
                    return false;
                solicitacao->valor = frequencia_hz;
                solicitacao->valor_2 = duracao_ms;
            }
            strcpy(solicitacao->texto, campo);
            return true;
        case ACAO_MESTRE_DEFINIR_AJUSTE_DESENVOLVEDOR:
            if (!converter_uint32(proximo_campo(&cursor), &valor) || valor >= AJUSTES_DESENVOLVEDOR_TOTAL)
                return false;
            solicitacao->alvo = (uint8_t)valor;
            if (!converter_uint32(proximo_campo(&cursor), &valor) || valor > INT32_MAX)
                return false;
            solicitacao->valor = valor;
            campo = proximo_campo(&cursor);
            if (campo == NULL || cursor != NULL || !campo[0] || strlen(campo) >= sizeof(solicitacao->texto))
                return false;
            strcpy(solicitacao->texto, campo);
            return true;
        case ACAO_MESTRE_DEFINIR_SENSOR:
            if (!converter_uint32(proximo_campo(&cursor), &valor) ||
                (valor > SENSOR_MESTRE_OLED && valor != SENSOR_MESTRE_TODOS))
                return false;
            solicitacao->alvo = (uint8_t)valor;
            campo = proximo_campo(&cursor);
            if (campo == NULL || (strcmp(campo, "0") != 0 && strcmp(campo, "1") != 0) ||
                (cursor && (!sensor_mestre_afeta_tracao(solicitacao->alvo) || !*cursor ||
                            strchr(cursor, '\n') || strchr(cursor, '\r') ||
                            strlen(cursor) >= sizeof(solicitacao->texto))))
                return false;
            solicitacao->valor = (uint32_t)(campo[0] - '0');
            if (cursor) strcpy(solicitacao->texto, cursor);
            return true;
        case ACAO_MESTRE_RESTAURAR_POLITICA_WIFI:
            campo = proximo_campo(&cursor);
            if (campo == NULL || cursor != NULL || !campo[0] ||
                strlen(campo) >= sizeof(solicitacao->texto))
                return false;
            strcpy(solicitacao->texto, campo);
            return true;
        case ACAO_MESTRE_DEFINIR_LOGS_TERMINAL: {
            uint32_t ajuste = 0;
            uint32_t alvo = 0;
            if (!converter_uint32(proximo_campo(&cursor), &ajuste) ||
                ajuste > AJUSTE_LOG_TERMINAL_FONTE ||
                !converter_uint32(proximo_campo(&cursor), &valor) ||
                valor > COMANDO_NIVEL_LOG_INFORMACOES ||
                !converter_uint32(proximo_campo(&cursor), &alvo))
                return false;
            if ((ajuste == AJUSTE_LOG_TERMINAL_FONTE ? alvo >= COMANDO_FONTES_LOG_TERMINAL : alvo != 0) ||
                ((ajuste == AJUSTE_LOG_TERMINAL_CORES || ajuste == AJUSTE_LOG_TERMINAL_APENAS_PROJETO) && valor > 1))
                return false;
            campo = proximo_campo(&cursor);
            if (campo == NULL || cursor != NULL || !campo[0] ||
                strlen(campo) >= sizeof(solicitacao->texto))
                return false;
            solicitacao->alvo = (uint8_t)alvo;
            solicitacao->valor = valor;
            solicitacao->valor_2 = ajuste;
            strcpy(solicitacao->texto, campo);
            return true;
        }
        case ACAO_MESTRE_DEFINIR_INTERVALO_RELATORIO:
            campo = proximo_campo(&cursor);
            if (!converter_uint32(campo, &valor) || valor > 3) return false;
            solicitacao->alvo = (uint8_t)valor;
            campo = proximo_campo(&cursor);
            if (!converter_uint32(campo, &valor)) return false;
            solicitacao->valor = valor;
            return true;
        case ACAO_MESTRE_DEFINIR_INTERVALO_OTA:
        case ACAO_MESTRE_DEFINIR_INTERVALO_TELEMETRIA_OTA:
            if (!converter_uint32(proximo_campo(&cursor), &valor))
                return false;
            solicitacao->valor = valor;
            return true;
        case ACAO_MESTRE_DEFINIR_LIMITE_MARCHA:
        case ACAO_MESTRE_DEFINIR_LIMITE_ACELERADOR:
        case ACAO_MESTRE_DEFINIR_ZONA_MORTA_PEDAL:
        case ACAO_MESTRE_DEFINIR_TENSAO_MINIMA_DAC:
        case ACAO_MESTRE_DEFINIR_REVERSAO:
        case ACAO_MESTRE_DEFINIR_VELOCIDADE_MAXIMA:
        case ACAO_MESTRE_DEFINIR_ACELERACAO_MAXIMA:
        case ACAO_MESTRE_DEFINIR_PARADA_REMOTA:
            if (!corpo[0]) return false;
            for (const char *p = corpo; *p; ++p) if (*p < '0' || *p > '9') return false;
            if (!converter_uint32(corpo, &valor)) return false;
            solicitacao->valor = valor;
            return true;
        case ACAO_MESTRE_DEFINIR_SIMULADOR:
        case ACAO_MESTRE_PERMITIR_REVERSAO:
            if (!converter_uint32(proximo_campo(&cursor), &valor) || valor > 1 ||
                cursor != NULL) return false;
            solicitacao->valor = valor;
            return true;
        case ACAO_MESTRE_PREPARAR_REDE_WIFI: {
            const char *ssid = proximo_campo(&cursor);
            const char *senha = proximo_campo(&cursor);
            if (ssid == NULL || senha == NULL || strlen(ssid) > 32 ||
                strlen(senha) > 63 ||
                strlen(ssid) + strlen(senha) + 2 >
                    sizeof(solicitacao->texto)) return false;
            strcpy(solicitacao->texto, ssid);
            strcpy(solicitacao->texto + strlen(ssid) + 1, senha);
            return true;
        }
        case ACAO_MESTRE_CONECTAR_REDE_WIFI_SALVA:
        case ACAO_MESTRE_EXCLUIR_REDE_WIFI_SALVA:
            if (!converter_uint32(proximo_campo(&cursor), &valor) ||
                valor < 1 || valor > 5) return false;
            solicitacao->alvo = (uint8_t)(valor - 1);
            return true;
        case ACAO_MESTRE_DEFINIR_WIFI_AUTOMATICO:
            if (!converter_uint32(proximo_campo(&cursor), &valor) ||
                valor > 1) return false;
            solicitacao->valor = valor;
            campo = proximo_campo(&cursor);
            if (campo == NULL || strlen(campo) >= sizeof(solicitacao->texto))
                return false;
            strcpy(solicitacao->texto, campo);
            return true;
        case ACAO_MESTRE_ALTERAR_REDE_WIFI_PRINCIPAL:
        case ACAO_MESTRE_RESTAURAR_REDE_WIFI_PRINCIPAL:
            campo = proximo_campo(&cursor);
            if (campo == NULL || strlen(campo) >= sizeof(solicitacao->texto))
                return false;
            strcpy(solicitacao->texto, campo);
            return true;
        case ACAO_MESTRE_DEFINIR_REDE_WIFI_SALVA_COMO_PRINCIPAL:
            if (!converter_uint32(proximo_campo(&cursor), &valor) ||
                valor < 1 || valor > 5) return false;
            solicitacao->alvo = (uint8_t)(valor - 1);
            campo = proximo_campo(&cursor);
            if (campo == NULL || !campo[0] ||
                strlen(campo) >= sizeof(solicitacao->texto)) return false;
            strcpy(solicitacao->texto, campo);
            return true;
        case ACAO_MESTRE_DEFINIR_POLITICA_WIFI: {
            uint32_t valores[4] = {0};
            for (size_t indice = 0; indice < 4; ++indice) {
                if (!converter_uint32(proximo_campo(&cursor),
                                      &valores[indice])) return false;
            }
            solicitacao->valor = valores[0];
            solicitacao->valor_2 = valores[1];
            solicitacao->valor_3 = valores[2];
            solicitacao->valor_4 = valores[3];
            campo = proximo_campo(&cursor);
            if (campo == NULL || strlen(campo) >= sizeof(solicitacao->texto))
                return false;
            strcpy(solicitacao->texto, campo);
            return true;
        }
        default:
            return corpo[0] == '\0';
    }
}

static const char *descrever_resultado_comando(
    codigo_resposta_comando_t resultado)
{
    switch (resultado) {
        case RESPOSTA_COMANDO_OK: return "comando aceito";
        case RESPOSTA_COMANDO_NAO_SUPORTADO: return "comando não suportado";
        case RESPOSTA_COMANDO_CARGA_INVALIDA: return "dados do comando inválidos";
        case RESPOSTA_COMANDO_OCUPADO:
            return "operação indisponível no estado atual";
        case RESPOSTA_COMANDO_NEGADO: return "permissão negada";
        case RESPOSTA_COMANDO_ERRO_INTERNO: return "erro interno no mestre";
        case RESPOSTA_COMANDO_TIMEOUT: return "tempo de resposta esgotado";
    }
    return "resultado desconhecido";
}

static esp_err_t enviar_json_comando(httpd_req_t *requisicao,
                                     const char *estado_http,
                                     const char *json)
{
    if (estado_http != NULL) httpd_resp_set_status(requisicao, estado_http);
    httpd_resp_set_hdr(requisicao, "Cache-Control", "no-store, max-age=0");
    httpd_resp_set_type(requisicao, "application/json");
    return httpd_resp_send(requisicao, json, HTTPD_RESP_USE_STRLEN);
}

static void codificar_hexadecimal(char *destino, size_t capacidade,
                                  const uint8_t *dados, size_t tamanho)
{
    static const char DIGITOS[] = "0123456789ABCDEF";
    if (destino == NULL || capacidade == 0) return;
    size_t saida = 0;
    for (size_t indice = 0; indice < tamanho && saida + 2 < capacidade; ++indice) {
        destino[saida++] = DIGITOS[dados[indice] >> 4];
        destino[saida++] = DIGITOS[dados[indice] & 0x0Fu];
    }
    destino[saida] = '\0';
}

static esp_err_t processar_mestre_api(httpd_req_t *requisicao)
{
    char consulta_url[64] = {0};
    char consulta[32] = {0};
    if (httpd_req_get_url_query_str(requisicao, consulta_url,
                                    sizeof(consulta_url)) != ESP_OK ||
        httpd_query_key_value(consulta_url, "consulta", consulta,
                              sizeof(consulta)) != ESP_OK) {
        return enviar_json_comando(requisicao, "400 Bad Request",
                                   "{\"ok\":false,\"erro\":\"consulta ausente\"}");
    }
    const codigo_comando_t comando =
        requisicao->method == HTTP_POST &&
                (strcmp(consulta, "sensores") == 0 || strcmp(consulta, "logs_terminal") == 0)
            ? COMANDO_EXECUTAR_ACAO_MESTRE
            : localizar_consulta_mestre(consulta);
    if (comando == 0) {
        return enviar_json_comando(requisicao, "400 Bad Request",
                                   "{\"ok\":false,\"erro\":\"consulta desconhecida\"}");
    }
    const bool acao = comando == COMANDO_AJUSTAR_RADIO_SATELITE || comando == COMANDO_REGISTRO_AUTONOMIA
        ? requisicao->method == HTTP_POST : comando_exige_confirmacao(comando);
    if ((acao && requisicao->method != HTTP_POST) ||
        (!acao && requisicao->method != HTTP_GET)) {
        return enviar_json_comando(requisicao, "405 Method Not Allowed",
            "{\"ok\":false,\"erro\":\"método HTTP não permitido\"}");
    }

    ESP_LOGI(TAG, "Painel solicitou '%s' ao mestre via %s", consulta,
             acao ? "POST" : "GET");

    const void *carga_solicitacao = NULL;
    uint16_t tamanho_carga_solicitacao = 0;
    solicitacao_acao_mestre_t solicitacao_acao = {0};
    solicitacao_rede_wifi_salva_t solicitacao_rede = {0};
    solicitacao_consulta_satelite_t solicitacao_satelite = {0};
    solicitacao_gestao_wifi_satelite_t solicitacao_wifi_satelite = {0};
    solicitacao_radio_satelite_t solicitacao_radio = {0};
    solicitacao_registro_autonomia_t solicitacao_autonomia = {0};
    uint8_t inicio_tarefas = 0;
    const uint8_t formato_controle_remoto = CONTROLE_REMOTO_FORMATO;
    const uint8_t formato_sensores = COMANDO_FORMATO_SENSORES_COM_DISPOSITIVOS;
    char corpo[256] = {0};
    TickType_t tempo_limite = pdMS_TO_TICKS(1500);
    if (comando == COMANDO_REGISTRO_AUTONOMIA && acao) {
        if (receber_corpo_texto(requisicao, corpo, sizeof(corpo)) != ESP_OK ||
            strlen(corpo) != requisicao->content_len ||
            !preparar_registro_autonomia(corpo, &solicitacao_autonomia))
            return enviar_json_comando(requisicao, "400 Bad Request",
                "{\"ok\":false,\"erro\":\"Confira o arquivo, o condutor e os parâmetros do teste.\"}");
        carga_solicitacao = &solicitacao_autonomia;
        tamanho_carga_solicitacao = sizeof(solicitacao_autonomia);
    } else if (comando == COMANDO_AJUSTAR_RADIO_SATELITE) {
        solicitacao_radio.alvo = strcmp(consulta, "satelite_equipe_radio") == 0
            ? NO_COMANDO_EQUIPE : NO_COMANDO_VISITANTES;
        solicitacao_radio.alterar = acao;
        if (acao) {
            char *cursor = corpo;
            uint32_t canal, largura, potencia, clientes;
            if (receber_corpo_texto(requisicao, corpo, sizeof(corpo)) != ESP_OK ||
                !converter_uint32(proximo_campo(&cursor), &canal) || canal > UINT8_MAX ||
                !converter_uint32(proximo_campo(&cursor), &largura) || largura > UINT8_MAX ||
                !converter_uint32(proximo_campo(&cursor), &potencia) || potencia > UINT8_MAX ||
                !converter_uint32(proximo_campo(&cursor), &clientes) || clientes > UINT8_MAX ||
                !cursor || !cursor[0] || strchr(cursor, '\n') ||
                strlen(cursor) >= sizeof(solicitacao_radio.permissao))
                return enviar_json_comando(requisicao, "400 Bad Request",
                    "{\"ok\":false,\"erro\":\"preencha o perfil Wi-Fi e a senha dos ajustes\"}");
            solicitacao_radio.perfil = (perfil_radio_satelite_t){
                .canal = (uint8_t)canal, .largura_mhz = (uint8_t)largura,
                .potencia_quartos_dbm = (uint8_t)potencia, .maximo_clientes = (uint8_t)clientes,
            };
            strcpy(solicitacao_radio.permissao, cursor);
        }
        carga_solicitacao = &solicitacao_radio;
        tamanho_carga_solicitacao = sizeof(solicitacao_radio);
        tempo_limite = pdMS_TO_TICKS(3500);
    } else if (comando == COMANDO_GERIR_WIFI_SATELITE) {
        if (receber_corpo_texto(requisicao, corpo, sizeof(corpo)) != ESP_OK)
            return enviar_json_comando(requisicao, "400 Bad Request",
                "{\"ok\":false,\"erro\":\"corpo inválido\"}");
        solicitacao_wifi_satelite.alvo = NO_COMANDO_VISITANTES;
        if (strcmp(consulta, "satelite_visitantes_limite") == 0) {
            uint32_t minutos = 0;
            if (!converter_uint32(corpo, &minutos) || minutos > 1440)
                return enviar_json_comando(requisicao, "400 Bad Request",
                    "{\"ok\":false,\"erro\":\"limite inválido\"}");
            solicitacao_wifi_satelite.acao = GESTAO_WIFI_SATELITE_LIMITE;
            solicitacao_wifi_satelite.limite_sessao_minutos = (uint16_t)minutos;
        } else {
            unsigned partes[6] = {0};
            int consumidos = 0;
            if (sscanf(corpo, "%2x:%2x:%2x:%2x:%2x:%2x%n",
                       &partes[0], &partes[1], &partes[2], &partes[3],
                       &partes[4], &partes[5], &consumidos) != 6 ||
                consumidos != (int)strlen(corpo))
                return enviar_json_comando(requisicao, "400 Bad Request",
                    "{\"ok\":false,\"erro\":\"MAC inválido\"}");
            solicitacao_wifi_satelite.acao = GESTAO_WIFI_SATELITE_DESCONECTAR;
            for (size_t i = 0; i < 6; ++i)
                solicitacao_wifi_satelite.mac[i] = (uint8_t)partes[i];
        }
        carga_solicitacao = &solicitacao_wifi_satelite;
        tamanho_carga_solicitacao = sizeof(solicitacao_wifi_satelite);
        tempo_limite = pdMS_TO_TICKS(3500);
    } else if (comando == COMANDO_EXECUTAR_ACAO_MESTRE) {
        if (receber_corpo_texto(requisicao, corpo, sizeof(corpo)) != ESP_OK ||
            !preparar_acao_mestre(consulta, corpo, &solicitacao_acao)) {
            return enviar_json_comando(
                requisicao, "400 Bad Request",
                "{\"ok\":false,\"erro\":\"dados da ação inválidos\"}");
        }
        if (solicitacao_acao.acao == ACAO_MESTRE_SINCRONIZAR_GOOGLE)
            solicitacao_acao.reservado =
                SOLICITACAO_ACAO_CONFIRMACAO_SINCRONIZACAO_DETALHADA;
        carga_solicitacao = &solicitacao_acao;
        tamanho_carga_solicitacao = sizeof(solicitacao_acao);
        if (solicitacao_acao.acao == ACAO_MESTRE_TESTAR_SAIDA) {
            tempo_limite = pdMS_TO_TICKS(3500);
        } else if (solicitacao_acao.acao ==
                ACAO_MESTRE_CONECTAR_REDE_WIFI_PREPARADA ||
            solicitacao_acao.acao == ACAO_MESTRE_CONECTAR_REDE_WIFI_SALVA ||
            solicitacao_acao.acao ==
                ACAO_MESTRE_ALTERAR_REDE_WIFI_PRINCIPAL ||
            solicitacao_acao.acao ==
                ACAO_MESTRE_DEFINIR_REDE_WIFI_SALVA_COMO_PRINCIPAL) {
            // A política do mestre permite sessões Wi-Fi de até 180 s.
            tempo_limite = pdMS_TO_TICKS(185000);
        }
    } else if (comando == COMANDO_OBTER_SENSORES_MESTRE) {
        carga_solicitacao = &formato_sensores;
        tamanho_carga_solicitacao = sizeof(formato_sensores);
    } else if (comando == COMANDO_OBTER_CONTROLE_REMOTO) {
        carga_solicitacao = &formato_controle_remoto;
        tamanho_carga_solicitacao = sizeof(formato_controle_remoto);
    } else if (comando == COMANDO_OBTER_TAREFAS_MESTRE) {
        char inicio_texto[8] = {0};
        uint32_t inicio = 0;
        const esp_err_t leitura = httpd_query_key_value(consulta_url, "inicio", inicio_texto,
                                                       sizeof(inicio_texto));
        if (leitura != ESP_ERR_NOT_FOUND &&
            (leitura != ESP_OK || !converter_uint32(inicio_texto, &inicio) ||
             inicio >= COMANDO_MAXIMO_TAREFAS_MESTRE || inicio % COMANDO_TAREFAS_MESTRE_POR_PAGINA != 0)) {
            return enviar_json_comando(requisicao, "400 Bad Request",
                "{\"ok\":false,\"erro\":\"página de tarefas inválida\"}");
        }
        inicio_tarefas = (uint8_t)inicio;
        carga_solicitacao = &inicio_tarefas;
        tamanho_carga_solicitacao = sizeof(inicio_tarefas);
    } else if (comando == COMANDO_OBTER_REDE_WIFI_SALVA) {
        char indice_texto[8] = {0};
        uint32_t indice = 0;
        if (httpd_query_key_value(consulta_url, "indice", indice_texto,
                                  sizeof(indice_texto)) != ESP_OK ||
            !converter_uint32(indice_texto, &indice) || indice < 1 ||
            indice > 5) {
            return enviar_json_comando(
                requisicao, "400 Bad Request",
                "{\"ok\":false,\"erro\":\"índice de rede inválido\"}");
        }
        solicitacao_rede.indice = (uint8_t)(indice - 1);
        carga_solicitacao = &solicitacao_rede;
        tamanho_carga_solicitacao = sizeof(solicitacao_rede);
    } else if (comando == COMANDO_CONSULTAR_SATELITE) {
        solicitacao_satelite.alvo = strstr(consulta, "visitantes") != NULL
                                         ? NO_COMANDO_VISITANTES
                                         : NO_COMANDO_EQUIPE;
        solicitacao_satelite.tipo = strstr(consulta, "versao") != NULL
                                        ? CONSULTA_SATELITE_VERSAO
                                        : strstr(consulta, "diagnostico") != NULL
                                        ? CONSULTA_SATELITE_DIAGNOSTICO
                                        : strstr(consulta, "clientes") != NULL
                                        ? CONSULTA_SATELITE_CLIENTES_WIFI
                                        : CONSULTA_SATELITE_PING;
        if (solicitacao_satelite.tipo == CONSULTA_SATELITE_CLIENTES_WIFI) {
            char inicio_texto[8] = {0};
            uint32_t inicio = 0;
            if (httpd_query_key_value(consulta_url, "inicio", inicio_texto,
                                      sizeof(inicio_texto)) != ESP_OK ||
                !converter_uint32(inicio_texto, &inicio) ||
                (inicio != 0 && inicio != 5))
                return enviar_json_comando(requisicao, "400 Bad Request",
                    "{\"ok\":false,\"erro\":\"página inválida\"}");
            solicitacao_satelite.reservado = (uint16_t)inicio;
        }
        carga_solicitacao = &solicitacao_satelite;
        tamanho_carga_solicitacao = sizeof(solicitacao_satelite);
        tempo_limite = pdMS_TO_TICKS(3500);
    }

    uint8_t resposta[COMANDO_TAMANHO_MAXIMO_CARGA] = {0};
    uint16_t tamanho_resposta = 0;
    codigo_resposta_comando_t resultado = RESPOSTA_COMANDO_TIMEOUT;
    informacoes_solicitacao_comando_t informacoes = {0};
    esp_err_t erro = servico_comandos_satelite_solicitar_detalhado(
        comando, carga_solicitacao, tamanho_carga_solicitacao, resposta,
        sizeof(resposta), &tamanho_resposta, &resultado, tempo_limite,
        &informacoes);
    if (erro == ESP_OK && resultado == RESPOSTA_COMANDO_CARGA_INVALIDA &&
        comando == COMANDO_EXECUTAR_ACAO_MESTRE &&
        solicitacao_acao.acao == ACAO_MESTRE_SINCRONIZAR_GOOGLE) {
        // O mestre antigo recusou a extensão antes de executar a ação.
        solicitacao_acao.reservado = 0;
        tamanho_resposta = 0;
        erro = servico_comandos_satelite_solicitar_detalhado(
            comando, &solicitacao_acao, sizeof(solicitacao_acao), resposta,
            sizeof(resposta), &tamanho_resposta, &resultado, tempo_limite,
            &informacoes);
    }
    if (erro == ESP_OK && resultado == RESPOSTA_COMANDO_CARGA_INVALIDA &&
        comando == COMANDO_OBTER_SENSORES_MESTRE) {
        tamanho_resposta = 0;
        erro = servico_comandos_satelite_solicitar_detalhado(comando, NULL, 0, resposta,
            sizeof(resposta), &tamanho_resposta, &resultado, tempo_limite, &informacoes);
    }
    if (erro == ESP_OK && resultado == RESPOSTA_COMANDO_CARGA_INVALIDA &&
        comando == COMANDO_OBTER_CONTROLE_REMOTO) {
        const uint8_t formatos[] = {CONTROLE_REMOTO_FORMATO_CORTE_RELE, CONTROLE_REMOTO_FORMATO_DAC,
                                    CONTROLE_REMOTO_FORMATO_REARME, 0};
        for (size_t i = 0; i < sizeof(formatos); ++i) {
            const uint8_t formato = formatos[i];
            tamanho_resposta = 0;
            erro = servico_comandos_satelite_solicitar_detalhado(
                comando, formato ? &formato : NULL, formato ? sizeof(formato) : 0,
                resposta, sizeof(resposta), &tamanho_resposta,
                &resultado, tempo_limite, &informacoes);
            if (erro != ESP_OK || resultado != RESPOSTA_COMANDO_CARGA_INVALIDA) break;
        }
    }
    if (erro != ESP_OK) {
        if (acao) {
            ESP_LOGW(TAG, "Mestre não confirmou a ação '%s': %s",
                     consulta, esp_err_to_name(erro));
        }
        char json[384];
        snprintf(json, sizeof(json),
                 "{\"ok\":false,\"consulta\":\"%s\",\"comando\":%u,"
                 "\"solicitacao\":%lu,\"tentativas\":%u,\"duracao_ms\":%lu,"
                 "\"erro\":\"%s\",\"codigo_esp\":%ld}",
                 consulta, (unsigned)comando,
                 (unsigned long)informacoes.identificador,
                 (unsigned)informacoes.tentativas,
                 (unsigned long)informacoes.duracao_ms,
                 esp_err_to_name(erro), (long)erro);
        return enviar_json_comando(
            requisicao, erro == ESP_ERR_TIMEOUT
                             ? "504 Gateway Timeout" : "502 Bad Gateway",
            json);
    }
    if (resultado != RESPOSTA_COMANDO_OK) {
        if (acao) {
            ESP_LOGW(TAG, "Mestre recusou a ação '%s' com resultado %u",
                     consulta, (unsigned)resultado);
        }
        char json[384];
        snprintf(json, sizeof(json),
                 "{\"ok\":false,\"consulta\":\"%s\",\"comando\":%u,"
                 "\"solicitacao\":%lu,\"resultado\":%u,\"tentativas\":%u,"
                 "\"duracao_ms\":%lu,\"erro\":\"%.63s\"}",
                 consulta, (unsigned)comando,
                 (unsigned long)informacoes.identificador, (unsigned)resultado,
                 (unsigned)informacoes.tentativas,
                 (unsigned long)informacoes.duracao_ms,
                 descrever_resultado_comando(resultado));
        return enviar_json_comando(requisicao, "409 Conflict", json);
    }

    char json[3072];
    int tamanho = -1;
    if (comando == COMANDO_PING && tamanho_resposta == sizeof(resposta_comando_ping_t)) {
        resposta_comando_ping_t dados;
        memcpy(&dados, resposta, sizeof(dados));
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"ping\",\"comando\":%u,\"solicitacao\":%lu,"
            "\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,"
            "\"rtt_ms\":%lu,\"tempo_ativo_ms\":%lu}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms,
            (unsigned long)informacoes.duracao_ms,
            (unsigned long)dados.tempo_ativo_ms);
    } else if (comando == COMANDO_REGISTRO_AUTONOMIA &&
               tamanho_resposta == sizeof(resposta_registro_autonomia_t)) {
        resposta_registro_autonomia_t dados;
        memcpy(&dados, resposta, sizeof(dados));
        dados.arquivo[sizeof(dados.arquivo) - 1] = '\0';
        char nome[2 * sizeof(dados.arquivo) + 1];
        escapar_texto_json(nome, sizeof(nome), dados.arquivo);
        const bool fechado = dados.estado == AUTONOMIA_ENSAIO_FECHADO;
        const float valores[] = {dados.distancia_km, dados.consumo_medio_wh_km, dados.soc_consumido_pp,
            dados.corrente_media_a, dados.tensao_media_v, dados.carga_liquida_ah, dados.energia_liquida_wh,
            dados.velocidade_maxima_kmh, dados.tempo_eletrico_valido_s,
            fechado ? dados.velocidade_media_consolidada_kmh : NAN};
        char numeros[sizeof(valores) / sizeof(valores[0])][32];
        for (size_t i = 0; i < sizeof(valores) / sizeof(valores[0]); ++i) {
            if (isfinite(valores[i])) snprintf(numeros[i], sizeof(numeros[i]), "%.6f", (double)valores[i]);
            else strcpy(numeros[i], "null");
        }
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"estado\":%u,\"motivo\":%u,\"cartao_disponivel\":%s,"
            "\"arquivo\":\"%s\",\"tempo_ms\":%lu,\"amostras\":%lu,\"ciclo\":%lu,"
            "\"duracao_s\":%lu,\"distancia_m\":%lu,\"distancia_km\":%s,\"consumo_medio_wh_km\":%s,"
            "\"soc_consumido_pp\":%s,\"corrente_media_a\":%s,\"tensao_media_v\":%s,\"carga_liquida_ah\":%s,"
            "\"energia_liquida_wh\":%s,\"velocidade_maxima_kmh\":%s,\"tempo_eletrico_valido_s\":%s,\"velocidade_media_kmh\":%s}",
            (unsigned)dados.estado, (unsigned)dados.motivo,
            dados.cartao_disponivel ? "true" : "false", nome,
            (unsigned long)dados.tempo_ms, (unsigned long)dados.amostras, (unsigned long)dados.ciclo,
            (unsigned long)dados.duracao_s, fechado ? 0UL : (unsigned long)dados.distancia_m,
            numeros[0], numeros[1], numeros[2], numeros[3], numeros[4], numeros[5], numeros[6], numeros[7], numeros[8], numeros[9]);
    } else if (comando == COMANDO_OBTER_VERSAO &&
               tamanho_resposta == sizeof(resposta_comando_versao_t)) {
        resposta_comando_versao_t dados;
        char versao[65];
        memcpy(&dados, resposta, sizeof(dados));
        dados.versao[sizeof(dados.versao) - 1] = '\0';
        escapar_texto_json(versao, sizeof(versao), dados.versao);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"versao\",\"comando\":%u,\"solicitacao\":%lu,"
            "\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,"
            "\"firmware\":\"%s\",\"capacidades\":%lu,\"no\":%u}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms, versao,
            (unsigned long)dados.capacidades, (unsigned)dados.no);
    } else if (comando == COMANDO_OBTER_SAUDE &&
               tamanho_resposta == sizeof(resposta_comando_saude_t)) {
        resposta_comando_saude_t dados;
        memcpy(&dados, resposta, sizeof(dados));
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"saude\",\"comando\":%u,\"solicitacao\":%lu,"
            "\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,\"estado\":%u,"
            "\"causas_ativas\":%lu,\"tempo_ativo_ms\":%lu,\"heap_livre\":%lu,\"erros_historicos\":%lu}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms, (unsigned)dados.estado,
            (unsigned long)dados.causas_ativas,
            (unsigned long)dados.tempo_ativo_ms, (unsigned long)dados.heap_livre,
            (unsigned long)dados.erros_historicos);
    } else if (comando == COMANDO_OBTER_TAREFAS_MESTRE) {
        resposta_tarefas_mestre_t dados;
        if (tamanho_resposta != sizeof(dados) || resposta[0] != COMANDO_FORMATO_TAREFAS_MESTRE)
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"formato de tarefas não suportado\"}");
        memcpy(&dados, resposta, sizeof(dados));
        const unsigned disponiveis = dados.total > dados.inicio ? dados.total - dados.inicio : 0;
        if (dados.inicio != inicio_tarefas || dados.total > COMANDO_MAXIMO_TAREFAS_MESTRE ||
            dados.quantidade > COMANDO_TAREFAS_MESTRE_POR_PAGINA || dados.quantidade > disponiveis)
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"página de tarefas incompatível\"}");
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"tarefas_mestre\",\"comando\":%u,\"solicitacao\":%lu,"
            "\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,\"versao_formato\":%u,\"valido\":%s,"
            "\"coletado_em_ms\":%llu,\"inicio\":%u,\"total\":%u,\"quantidade\":%u,\"tarefas\":[",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas, (unsigned long)informacoes.duracao_ms,
            (unsigned)dados.versao_formato, dados.valido ? "true" : "false",
            (unsigned long long)dados.coletado_em_ms, (unsigned)dados.inicio,
            (unsigned)dados.total, (unsigned)dados.quantidade);
        for (unsigned i = 0; i < dados.quantidade && tamanho >= 0 && tamanho < (int)sizeof(json); ++i) {
            tarefa_diagnostico_mestre_t *tarefa = &dados.tarefas[i];
            char nome[sizeof(tarefa->nome) * 2];
            tarefa->nome[sizeof(tarefa->nome) - 1] = '\0';
            escapar_texto_json(nome, sizeof(nome), tarefa->nome);
            const int escrito = snprintf(json + tamanho, sizeof(json) - (size_t)tamanho,
                "%s{\"nome\":\"%s\",\"pilha_reservada_bytes\":%lu,\"pilha_minima_livre_bytes\":%lu,"
                "\"prioridade\":%u,\"nucleo\":%d,\"estado\":%u,\"cpu_decimos\":%u,\"cpu_valida\":%s}",
                i == 0 ? "" : ",", nome, (unsigned long)tarefa->pilha_reservada_bytes,
                (unsigned long)tarefa->pilha_minima_livre_bytes, (unsigned)tarefa->prioridade,
                (int)tarefa->nucleo, (unsigned)tarefa->estado, (unsigned)tarefa->cpu_decimos,
                tarefa->cpu_valida ? "true" : "false");
            tamanho = escrito < 0 ? escrito : tamanho + escrito;
        }
        if (tamanho >= 0 && tamanho < (int)sizeof(json))
            tamanho += snprintf(json + tamanho, sizeof(json) - (size_t)tamanho, "]}");
    } else if (comando == COMANDO_OBTER_LOGS_TERMINAL) {
        resposta_logs_terminal_t dados;
        if (tamanho_resposta != sizeof(dados) || resposta[0] != COMANDO_FORMATO_LOGS_TERMINAL)
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"formato de logs do terminal não suportado\"}");
        memcpy(&dados, resposta, sizeof(dados));
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"logs_terminal\",\"comando\":%u,\"solicitacao\":%lu,"
            "\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,\"versao_formato\":%u,"
            "\"nivel_global\":%u,\"apenas_avisos_projeto\":%s,\"cores\":%s,\"fontes\":[",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas, (unsigned long)informacoes.duracao_ms,
            (unsigned)dados.versao_formato, (unsigned)dados.nivel_global,
            dados.apenas_avisos_projeto ? "true" : "false", dados.cores ? "true" : "false");
        for (unsigned i = 0; i < COMANDO_FONTES_LOG_TERMINAL &&
                             tamanho >= 0 && tamanho < (int)sizeof(json); ++i) {
            const unsigned nivel = dados.niveis_fontes[i];
            const unsigned efetivo = dados.apenas_avisos_projeto && nivel > COMANDO_NIVEL_LOG_AVISOS
                                        ? COMANDO_NIVEL_LOG_AVISOS : nivel;
            const int escrito = snprintf(json + tamanho, sizeof(json) - (size_t)tamanho,
                "%s{\"id\":%u,\"nivel\":%u,\"nivel_efetivo\":%u}", i == 0 ? "" : ",", i, nivel, efetivo);
            tamanho = escrito < 0 ? escrito : tamanho + escrito;
        }
        if (tamanho >= 0 && tamanho < (int)sizeof(json))
            tamanho += snprintf(json + tamanho, sizeof(json) - (size_t)tamanho, "]}");
    } else if (comando == COMANDO_OBTER_SENSORES_MESTRE) {
        resposta_sensores_mestre_t dados = {0};
        const bool legado = tamanho_resposta == RESPOSTA_SENSORES_MESTRE_TAMANHO_LEGADO &&
            resposta[0] == COMANDO_FORMATO_SENSORES_MESTRE;
        const bool com_dispositivos = tamanho_resposta == sizeof(dados) &&
            resposta[0] == COMANDO_FORMATO_SENSORES_COM_DISPOSITIVOS;
        if (!legado && !com_dispositivos)
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"formato de sensores não suportado\"}");
        memcpy(&dados, resposta, tamanho_resposta);
        if (legado && dados.controle_permitido) dados.pausaveis = (1u << SENSOR_MESTRE_OLED) - 1u;
        const bool adc_amostrado =
            (dados.validos & (COMANDO_SENSORES_ADC_AMOSTRADO | (1u << SENSOR_MESTRE_ADC))) != 0;
        dados.validos &= ~COMANDO_SENSORES_ADC_AMOSTRADO;
        char adc_bruto[sizeof("65535")] = "null";
        if (adc_amostrado) snprintf(adc_bruto, sizeof(adc_bruto), "%u", (unsigned)dados.adc_bruto);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"sensores\",\"comando\":%u,\"solicitacao\":%lu,"
            "\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,"
            "\"versao_formato\":%u,\"ativos\":%u,\"validos\":%u,\"controle_permitido\":%s,"
            "\"pausaveis\":%u,\"oled\":{\"endereco\":%u,\"erros\":%lu,\"ultimo_erro\":%ld},"
            "\"adc_bruto\":%s,\"acelerometro_bruto\":[%d,%d,%d],\"giroscopio_bruto\":[%d,%d,%d],"
            "\"temperatura_mpu_c\":%.2f,\"temperatura_esp_c\":%.2f,"
            "\"esquerda\":{\"contagem\":%llu,\"velocidade_kmh\":%.2f},"
            "\"direita\":{\"contagem\":%llu,\"velocidade_kmh\":%.2f},"
            "\"ina228\":{\"tensao_v\":%.4f,\"corrente_a\":%.4f,\"queda_shunt_mv\":%.4f,"
            "\"temperatura_c\":%.2f,\"diagnostico\":%u},"
            "\"i2c\":{\"operacoes_ok\":%lu,\"erros\":%lu,\"sondagens_ok\":%lu,"
            "\"enderecos_ausentes\":%lu,\"ultimo_erro\":%ld}}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas, (unsigned long)informacoes.duracao_ms,
            (unsigned)dados.versao_formato, (unsigned)dados.ativos,
            (unsigned)dados.validos, dados.controle_permitido ? "true" : "false",
            (unsigned)dados.pausaveis, (unsigned)dados.oled_endereco,
            (unsigned long)dados.oled_erros, (long)dados.oled_ultimo_erro,
            adc_bruto,
            dados.acelerometro_bruto[0], dados.acelerometro_bruto[1], dados.acelerometro_bruto[2],
            dados.giroscopio_bruto[0], dados.giroscopio_bruto[1], dados.giroscopio_bruto[2],
            (double)dados.temperatura_mpu_c, dados.temperatura_esp_centesimos / 100.0,
            (unsigned long long)dados.contagem_esquerda, (double)dados.velocidade_esquerda_kmh,
            (unsigned long long)dados.contagem_direita, (double)dados.velocidade_direita_kmh,
            (double)dados.tensao_ina_v, (double)dados.corrente_ina_a,
            (double)dados.queda_shunt_mv, (double)dados.temperatura_ina_c,
            (unsigned)dados.diagnostico_ina,
            (unsigned long)dados.i2c_operacoes_ok, (unsigned long)dados.i2c_erros,
            (unsigned long)dados.i2c_sondagens_ok, (unsigned long)dados.i2c_enderecos_ausentes,
            (long)dados.i2c_ultimo_erro);
    } else if (comando == COMANDO_OBTER_DIAGNOSTICO_MESTRE &&
               tamanho_resposta == sizeof(resposta_diagnostico_mestre_t)) {
        resposta_diagnostico_mestre_t dados;
        char tarefa_cpu[31];
        char tarefa_pilha[31];
        memcpy(&dados, resposta, sizeof(dados));
        if (dados.versao_formato != COMANDO_FORMATO_DIAGNOSTICO_MESTRE) {
            return enviar_json_comando(
                requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"formato de diagnóstico não suportado\"}");
        }
        dados.tarefa_cpu_pico[sizeof(dados.tarefa_cpu_pico) - 1] = '\0';
        dados.tarefa_menor_pilha[
            sizeof(dados.tarefa_menor_pilha) - 1] = '\0';
        escapar_texto_json(tarefa_cpu, sizeof(tarefa_cpu),
                           dados.tarefa_cpu_pico);
        escapar_texto_json(tarefa_pilha, sizeof(tarefa_pilha),
                           dados.tarefa_menor_pilha);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"diagnostico_mestre\",\"comando\":%u,"
            "\"solicitacao\":%lu,\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,"
            "\"formato\":%u,\"cpu_valida\":%s,\"cpu_total_decimos_percentual\":%u,"
            "\"cpu_nucleo_0_decimos_percentual\":%u,\"cpu_nucleo_1_decimos_percentual\":%u,"
            "\"cpu_tarefa_pico_decimos_percentual\":%u,\"cpu_tarefa_pico\":\"%s\","
            "\"temperatura_valida\":%s,\"temperatura_centesimos_c\":%d,"
            "\"temperatura_ultimo_erro\":%ld,\"tempo_ativo_ms\":%lu,"
            "\"heap_livre\":%lu,\"heap_minimo\":%lu,\"heap_interno_livre\":%lu,"
            "\"heap_interno_minimo\":%lu,\"heap_interno_maior_bloco\":%lu,"
            "\"heap_interno_menor_bloco\":%lu,\"psram_disponivel\":%s,"
            "\"psram_livre\":%lu,\"psram_minima\":%lu,\"psram_maior_bloco\":%lu,"
            "\"psram_menor_bloco\":%lu,\"pilha_valida\":%s,\"menor_pilha_livre_bytes\":%lu,"
            "\"tarefa_menor_pilha\":\"%s\",\"tarefas_ativas\":%u,\"causas_ativas\":%lu,"
            "\"motivo_ultimo_reset\":%lu,\"erros_sensores\":%lu,\"erros_i2c\":%lu,"
            "\"erros_uart\":%lu,\"descartes_uart\":%lu,\"falhas_ota\":%lu,"
            "\"falhas_supervisao\":%lu}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms,
            (unsigned)dados.versao_formato,
            (dados.indicadores & DIAGNOSTICO_MESTRE_CPU_VALIDO) ? "true" : "false",
            (unsigned)dados.cpu_total_decimos_percentual,
            (unsigned)dados.cpu_nucleo_0_decimos_percentual,
            (unsigned)dados.cpu_nucleo_1_decimos_percentual,
            (unsigned)dados.cpu_tarefa_pico_decimos_percentual, tarefa_cpu,
            (dados.indicadores & DIAGNOSTICO_MESTRE_TEMPERATURA_VALIDA) ? "true" : "false",
            dados.temperatura_centesimos_c,
            (long)dados.temperatura_ultimo_erro,
            (unsigned long)dados.tempo_ativo_ms,
            (unsigned long)dados.heap_livre,
            (unsigned long)dados.menor_heap_livre,
            (unsigned long)dados.heap_interno_livre,
            (unsigned long)dados.menor_heap_interno_livre,
            (unsigned long)dados.maior_bloco_heap_interno,
            (unsigned long)dados.menor_maior_bloco_heap_interno,
            (dados.indicadores & DIAGNOSTICO_MESTRE_PSRAM_DISPONIVEL) ? "true" : "false",
            (unsigned long)dados.psram_livre,
            (unsigned long)dados.menor_psram_livre,
            (unsigned long)dados.maior_bloco_psram,
            (unsigned long)dados.menor_maior_bloco_psram,
            (dados.indicadores & DIAGNOSTICO_MESTRE_PILHA_VALIDA) ? "true" : "false",
            (unsigned long)dados.menor_pilha_livre_bytes, tarefa_pilha,
            (unsigned)dados.tarefas_ativas,
            (unsigned long)dados.causas_ativas,
            (unsigned long)dados.motivo_ultimo_reset,
            (unsigned long)dados.erros_sensores,
            (unsigned long)dados.erros_i2c,
            (unsigned long)dados.erros_uart,
            (unsigned long)dados.descartes_uart,
            (unsigned long)dados.falhas_ota,
            (unsigned long)dados.falhas_supervisao);
    } else if (comando == COMANDO_OBTER_TELEMETRIA &&
               tamanho_resposta == sizeof(resposta_comando_telemetria_t)) {
        resposta_comando_telemetria_t dados;
        memcpy(&dados, resposta, sizeof(dados));
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"telemetria\",\"comando\":%u,\"solicitacao\":%lu,"
            "\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,\"sequencia\":%u,"
            "\"tempo_mestre_ms\":%lu,\"adc\":%u,\"velocidade_kmh\":%.2f,\"carga_percentual\":%.1f}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms, (unsigned)dados.sequencia,
            (unsigned long)dados.tempo_mestre_ms,
            (unsigned)dados.tensao_adc_bruta,
            dados.velocidade_centesimos_kmh / 100.0,
            dados.carga_decimos_percentual / 10.0);
    } else if (comando == COMANDO_OBTER_CONSUMO_VEICULO) {
        if (tamanho_resposta != sizeof(resposta_consumo_veiculo_t))
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"Formato de consumo incompatível\"}");
        resposta_consumo_veiculo_t dados;
        memcpy(&dados, resposta, sizeof(dados));
        char consumo[48] = "null";
        if (dados.valido && isfinite(dados.consumo_medio_wh_km))
            snprintf(consumo, sizeof(consumo), "%.3f", dados.consumo_medio_wh_km);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"tempo_mestre_ms\":%lu,\"simulado\":%s,\"consumo_medio_wh_km\":%s}",
            (unsigned long)dados.tempo_mestre_ms, dados.simulado ? "true" : "false", consumo);
    } else if (comando == COMANDO_OBTER_ESTADO_UART &&
               tamanho_resposta == sizeof(resposta_comando_uart_t)) {
        resposta_comando_uart_t dados;
        memcpy(&dados, resposta, sizeof(dados));
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"uart\",\"comando\":%u,\"solicitacao\":%lu,"
            "\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,\"envios\":%lu,"
            "\"recepcoes\":%lu,\"erros\":%lu,\"descartes\":%lu}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms,
            (unsigned long)dados.envios, (unsigned long)dados.recepcoes,
            (unsigned long)dados.erros, (unsigned long)dados.descartes);
    } else if (comando == COMANDO_OBTER_ESTADO_OTA &&
               tamanho_resposta == sizeof(resposta_comando_ota_detalhada_t)) {
        resposta_comando_ota_detalhada_t dados;
        char mestre_atual[37], mestre_disponivel[37];
        char equipe_atual[37], equipe_disponivel[37];
        char visitantes_atual[37], visitantes_disponivel[37];
        memcpy(&dados, resposta, sizeof(dados));
        if (dados.versao_formato != COMANDO_FORMATO_OTA_DETALHADO) {
            ESP_LOGW(TAG, "Resposta OTA detalhada com formato desconhecido: %u",
                     (unsigned)dados.versao_formato);
            return enviar_json_comando(
                requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"formato da resposta OTA não suportado\"}");
        }
        dados.versao_mestre_atual[sizeof(dados.versao_mestre_atual) - 1] = '\0';
        dados.versao_mestre_disponivel[sizeof(dados.versao_mestre_disponivel) - 1] = '\0';
        dados.versao_equipe_atual[sizeof(dados.versao_equipe_atual) - 1] = '\0';
        dados.versao_equipe_disponivel[sizeof(dados.versao_equipe_disponivel) - 1] = '\0';
        dados.versao_visitantes_atual[sizeof(dados.versao_visitantes_atual) - 1] = '\0';
        dados.versao_visitantes_disponivel[sizeof(dados.versao_visitantes_disponivel) - 1] = '\0';
        escapar_texto_json(mestre_atual, sizeof(mestre_atual), dados.versao_mestre_atual);
        escapar_texto_json(mestre_disponivel, sizeof(mestre_disponivel), dados.versao_mestre_disponivel);
        escapar_texto_json(equipe_atual, sizeof(equipe_atual), dados.versao_equipe_atual);
        escapar_texto_json(equipe_disponivel, sizeof(equipe_disponivel), dados.versao_equipe_disponivel);
        escapar_texto_json(visitantes_atual, sizeof(visitantes_atual), dados.versao_visitantes_atual);
        escapar_texto_json(visitantes_disponivel, sizeof(visitantes_disponivel), dados.versao_visitantes_disponivel);
        char progresso_equipe[8] = "null", progresso_visitantes[8] = "null";
        if (dados.progresso_equipe_decimos <= 1000)
            snprintf(progresso_equipe, sizeof(progresso_equipe), "%.1f",
                     dados.progresso_equipe_decimos / 10.0);
        if (dados.progresso_visitantes_decimos <= 1000)
            snprintf(progresso_visitantes, sizeof(progresso_visitantes), "%.1f",
                     dados.progresso_visitantes_decimos / 10.0);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"ota\",\"comando\":%u,\"solicitacao\":%lu,"
            "\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,\"formato\":%u,"
            "\"estado\":%u,\"alvo\":%u,\"falhas\":%lu,\"verificacoes\":%lu,"
            "\"mestre\":{\"estado\":%u,\"progresso_percentual\":%.1f,\"versao_atual\":\"%s\",\"versao_disponivel\":\"%s\"},"
            "\"equipe\":{\"estado\":%u,\"progresso_percentual\":%s,\"versao_atual\":\"%s\",\"versao_disponivel\":\"%s\"},"
            "\"visitantes\":{\"estado\":%u,\"progresso_percentual\":%s,\"versao_atual\":\"%s\",\"versao_disponivel\":\"%s\"}}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms,
            (unsigned)dados.versao_formato, (unsigned)dados.estado,
            (unsigned)dados.alvo_ativo, (unsigned long)dados.falhas,
            (unsigned long)dados.verificacoes, (unsigned)dados.estado_mestre,
            dados.progresso_mestre_decimos / 10.0, mestre_atual, mestre_disponivel,
            (unsigned)dados.estado_equipe,
            progresso_equipe, equipe_atual, equipe_disponivel,
            (unsigned)dados.estado_visitantes,
            progresso_visitantes, visitantes_atual, visitantes_disponivel);
    } else if (comando == COMANDO_OBTER_ESTADO_OTA &&
               tamanho_resposta == sizeof(resposta_comando_ota_t)) {
        resposta_comando_ota_t dados;
        char atual[65], disponivel[65];
        memcpy(&dados, resposta, sizeof(dados));
        dados.versao_atual[sizeof(dados.versao_atual) - 1] = '\0';
        dados.versao_disponivel[sizeof(dados.versao_disponivel) - 1] = '\0';
        escapar_texto_json(atual, sizeof(atual), dados.versao_atual);
        escapar_texto_json(disponivel, sizeof(disponivel), dados.versao_disponivel);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"ota\",\"comando\":%u,\"solicitacao\":%lu,"
            "\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,\"formato\":1,"
            "\"estado\":%u,\"alvo\":%u,\"progresso_percentual\":%.1f,\"falhas\":%lu,"
            "\"versao_atual\":\"%s\",\"versao_disponivel\":\"%s\"}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms,
            (unsigned)dados.estado, (unsigned)dados.alvo,
            dados.progresso_decimos / 10.0, (unsigned long)dados.falhas,
            atual, disponivel);
    } else if (comando == COMANDO_OBTER_ESTADO_WIFI &&
               tamanho_resposta == sizeof(resposta_comando_wifi_t)) {
        resposta_comando_wifi_t dados;
        char rede[67];
        memcpy(&dados, resposta, sizeof(dados));
        dados.rede[sizeof(dados.rede) - 1] = '\0';
        escapar_texto_json(rede, sizeof(rede), dados.rede);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"wifi\",\"comando\":%u,\"solicitacao\":%lu,"
            "\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,"
            "\"radio_ativo\":%s,\"conectado\":%s,\"rssi_dbm\":%d,\"canal\":%u,\"rede\":\"%s\"}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms,
            dados.radio_ativo ? "true" : "false",
            dados.conectado ? "true" : "false", dados.rssi_dbm,
            (unsigned)dados.canal, rede);
    } else if (comando == COMANDO_OBTER_CONFIGURACAO_MESTRE &&
               tamanho_resposta == sizeof(resposta_configuracao_mestre_t)) {
        resposta_configuracao_mestre_t dados;
        char rede_principal[200];
        memcpy(&dados, resposta, sizeof(dados));
        dados.rede_principal[sizeof(dados.rede_principal) - 1] = '\0';
        escapar_texto_json(rede_principal, sizeof(rede_principal),
                           dados.rede_principal);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"configuracao\",\"comando\":%u,"
            "\"solicitacao\":%lu,\"resultado\":0,\"tentativas\":%u,"
            "\"duracao_ms\":%lu,\"relatorios_pausados\":%s,"
            "\"intervalos_relatorios_ms\":[%lu,%lu,%lu,%lu],"
            "\"intervalo_ota_minutos\":%lu,\"intervalo_telemetria_ota_ms\":%lu,"
            "\"cartao_disponivel\":%s,\"amostras_sd\":%lu,"
            "\"arquivos_pendentes\":%lu,\"arquivos_enviados\":%lu,"
            "\"quantidade_redes_wifi\":%u,\"wifi_automatico\":%s,"
            "\"rede_principal\":\"%s\",\"principal_alterada\":%s,"
            "\"tentativas_wifi\":%u,\"tempo_tentativa_wifi_ms\":%lu,"
            "\"intervalo_tentativas_wifi_ms\":%lu,\"tempo_limite_wifi_ms\":%lu}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms,
            dados.relatorios_pausados ? "true" : "false",
            (unsigned long)dados.intervalos_relatorios_ms[0],
            (unsigned long)dados.intervalos_relatorios_ms[1],
            (unsigned long)dados.intervalos_relatorios_ms[2],
            (unsigned long)dados.intervalos_relatorios_ms[3],
            (unsigned long)dados.intervalo_ota_minutos,
            (unsigned long)dados.intervalo_telemetria_ota_ms,
            dados.cartao_disponivel ? "true" : "false",
            (unsigned long)dados.amostras_sd,
            (unsigned long)dados.arquivos_pendentes,
            (unsigned long)dados.arquivos_enviados,
            (unsigned)dados.quantidade_redes_wifi,
            dados.wifi_automatico ? "true" : "false",
            rede_principal, dados.principal_alterada ? "true" : "false",
            (unsigned)dados.tentativas_wifi,
            (unsigned long)dados.tempo_tentativa_wifi_ms,
            (unsigned long)dados.intervalo_tentativas_wifi_ms,
            (unsigned long)dados.tempo_limite_wifi_ms);
    } else if (comando == COMANDO_OBTER_AJUSTES_DESENVOLVEDOR) {
        resposta_ajustes_desenvolvedor_t dados;
        if (tamanho_resposta != sizeof(dados) || resposta[0] != 1)
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"formato de ajustes incompatível\"}");
        memcpy(&dados, resposta, sizeof(dados));
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"revisao\":%u,\"edicao_permitida\":%s,\"valores\":[",
            (unsigned)dados.revisao, dados.edicao_permitida ? "true" : "false");
        for (size_t i = 0; i < AJUSTE_soc_baterias_serie && tamanho >= 0 && (size_t)tamanho < sizeof(json); ++i)
            tamanho += snprintf(json + tamanho, sizeof(json) - (size_t)tamanho, "%s%ld",
                i ? "," : "", (long)dados.valores[i]);
        resposta_ajustes_desenvolvedor_extras_t extras;
        uint16_t tamanho_extras = 0;
        codigo_resposta_comando_t resultado_extras = RESPOSTA_COMANDO_TIMEOUT;
        const uint8_t formatos_extras[] = {AJUSTES_EXTRAS_FORMATO_COM_MARCHAS,
                                           AJUSTES_EXTRAS_FORMATO_COM_AUTONOMIA,
                                           AJUSTES_EXTRAS_FORMATO_COM_ARMAMENTO,
                                           AJUSTES_EXTRAS_FORMATO_COM_LED, 0};
        esp_err_t erro_extras = ESP_FAIL;
        for (size_t i = 0; i < sizeof(formatos_extras); ++i) {
            const uint8_t formato = formatos_extras[i];
            erro_extras = servico_comandos_satelite_solicitar_detalhado(
                COMANDO_OBTER_AJUSTES_DESENVOLVEDOR_EXTRAS,
                formato ? &formato : NULL, formato ? sizeof(formato) : 0,
                (uint8_t*)&extras, sizeof(extras), &tamanho_extras, &resultado_extras,
                tempo_limite, &informacoes);
            if (erro_extras != ESP_OK || resultado_extras != RESPOSTA_COMANDO_CARGA_INVALIDA) break;
        }
        if (erro_extras == ESP_OK && resultado_extras == RESPOSTA_COMANDO_OK &&
            (tamanho_extras == sizeof(extras) || tamanho_extras == AJUSTES_EXTRAS_TAMANHO_COM_AUTONOMIA ||
             tamanho_extras == AJUSTES_EXTRAS_TAMANHO_COM_ARMAMENTO ||
             tamanho_extras == AJUSTES_EXTRAS_TAMANHO_COM_LED || tamanho_extras == AJUSTES_EXTRAS_TAMANHO_LEGADO)) {
            for (size_t i = 0; i < tamanho_extras / sizeof(extras.valores[0]) &&
                 tamanho >= 0 && (size_t)tamanho < sizeof(json); ++i)
                tamanho += snprintf(json + tamanho, sizeof(json) - (size_t)tamanho, ",%ld",
                                    (long)extras.valores[i]);
        } else if (erro_extras != ESP_OK || (resultado_extras != RESPOSTA_COMANDO_NAO_SUPORTADO &&
                                            resultado_extras != RESPOSTA_COMANDO_CARGA_INVALIDA)) {
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"O Mestre não confirmou os ajustes adicionais\"}");
        }
        if (tamanho >= 0 && (size_t)tamanho < sizeof(json))
            tamanho += snprintf(json + tamanho, sizeof(json) - (size_t)tamanho, "]}");
    } else if (comando == COMANDO_OBTER_CONTROLE_REMOTO) {
        const bool atual = tamanho_resposta == sizeof(estado_controle_remoto_t) &&
            resposta[0] == CONTROLE_REMOTO_FORMATO;
        const bool com_corte_rele = tamanho_resposta == CONTROLE_REMOTO_TAMANHO_CORTE_RELE &&
            resposta[0] == CONTROLE_REMOTO_FORMATO_CORTE_RELE;
        const bool com_dac = tamanho_resposta == CONTROLE_REMOTO_TAMANHO_DAC &&
            resposta[0] == CONTROLE_REMOTO_FORMATO_DAC;
        const bool com_rearme = tamanho_resposta == CONTROLE_REMOTO_TAMANHO_REARME &&
            resposta[0] == CONTROLE_REMOTO_FORMATO_REARME;
        const bool legado = tamanho_resposta == CONTROLE_REMOTO_TAMANHO_LEGADO &&
            resposta[0] == CONTROLE_REMOTO_FORMATO_LEGADO;
        if (!atual && !com_corte_rele && !com_dac && !com_rearme && !legado)
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"formato de controle remoto incompatível\"}");
        estado_controle_remoto_t dados = {0};
        memcpy(&dados, resposta, tamanho_resposta);
        char rearme_restante[11] = "null";
        if (atual || com_corte_rele || com_dac || com_rearme)
            snprintf(rearme_restante, sizeof(rearme_restante), "%lu",
                (unsigned long)dados.rearme_restante_ms);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"formato\":%u,\"atuacao_habilitada\":%s,"
            "\"dac_isolado_habilitado\":%s,"
            "\"faixa_marcha_solicitada\":%u,\"faixa_marcha_fisica\":%u,"
            "\"faixa_marcha_maxima\":%u,"
            "\"parada_solicitada\":%s,\"corte_por_rele_solicitado\":%s,"
            "\"modo_a_aterrar_solicitado\":%s,\"modo_b_aterrar_solicitado\":%s,"
            "\"reversao_solicitada\":%s,\"reversao_acionar_solicitado\":%s,"
            "\"reversao_permitida\":%s,\"rearme_restante_ms\":%s,"
            "\"estado_operacao\":%u,\"bloqueios\":%u,"
            "\"ultimo_corte_rele\":%lu,"
            "\"acelerador_maximo_decimos_percentual\":%u,"
            "\"acelerador_lido_decimos_percentual\":%u,"
            "\"acelerador_permitido_decimos_percentual\":%u,"
            "\"velocidade_maxima_centesimos_kmh\":%lu,"
            "\"teto_velocidade_centesimos_kmh\":%lu,"
            "\"velocidade_medida_centesimos_kmh\":%lu,\"aceleracao_medida_milesimos_ms2\":%ld,"
            "\"parada_restante_ms\":%lu,\"amostra_pedal_restante_ms\":%lu,"
            "\"revisao\":%lu,\"alterado_em_ms\":%lu,"
            "\"zona_morta_decimos_percentual\":%u,"
            "\"tensao_minima_saida_mv\":%u,"
            "\"tensao_pedal_mv\":%u,\"tensao_dac_mv\":%u,"
            "\"dac_disponivel\":%s,\"pedal_disponivel\":%s,"
            "\"partida_concluida\":%s,\"armamento_inicial_pendente\":%s,"
            "\"ota_em_andamento\":%s,"
            "\"dac_zero_confirmado\":%s}",
            dados.formato, dados.atuacao_habilitada ? "true" : "false",
            (atual || com_corte_rele || com_dac) ? (dados.dac_isolado_habilitado ? "true" : "false") : "null",
            dados.faixa_marcha_solicitada, dados.faixa_marcha_fisica,
            dados.faixa_marcha_maxima,
            dados.parada_solicitada ? "true" : "false",
            dados.corte_por_rele_solicitado ? "true" : "false",
            dados.modo_a_aterrar_solicitado ? "true" : "false",
            dados.modo_b_aterrar_solicitado ? "true" : "false",
            dados.reversao_solicitada ? "true" : "false",
            dados.reversao_acionar_solicitado ? "true" : "false",
            dados.reversao_permitida ? "true" : "false", rearme_restante,
            dados.estado_operacao, dados.bloqueios,
            (unsigned long)dados.ultimo_corte_rele,
            dados.acelerador_maximo_decimos_percentual,
            dados.acelerador_lido_decimos_percentual,
            dados.acelerador_permitido_decimos_percentual,
            (unsigned long)dados.velocidade_maxima_centesimos_kmh,
            (unsigned long)(atual ? dados.teto_velocidade_centesimos_kmh : dados.velocidade_maxima_centesimos_kmh),
            (unsigned long)dados.velocidade_medida_centesimos_kmh,
            (long)dados.aceleracao_medida_milesimos_ms2,
            (unsigned long)dados.parada_restante_ms,
            (unsigned long)dados.amostra_pedal_restante_ms,
            (unsigned long)dados.revisao, (unsigned long)dados.alterado_em_ms,
            dados.zona_morta_decimos_percentual,
            dados.tensao_minima_saida_mv, dados.tensao_pedal_mv,
            dados.tensao_dac_mv,
            dados.dac_disponivel ? "true" : "false",
            dados.pedal_disponivel ? "true" : "false",
            dados.partida_concluida ? "true" : "false",
            dados.armamento_inicial_pendente ? "true" : "false",
            dados.ota_em_andamento ? "true" : "false",
            dados.dac_zero_confirmado ? "true" : "false");
    } else if (comando == COMANDO_OBTER_ESTADO_SIMULADOR &&
               tamanho_resposta == sizeof(resposta_simulador_mestre_t)) {
        resposta_simulador_mestre_t dados;
        memcpy(&dados, resposta, sizeof(dados));
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"simulador\",\"comando\":%u,"
            "\"solicitacao\":%lu,\"resultado\":0,\"tentativas\":%u,"
            "\"duracao_ms\":%lu,\"ativo\":%s,\"padrao_firmware\":%s,"
            "\"dinamica_percentual\":%u,\"amostras_geradas\":%lu}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms,
            dados.ativo ? "true" : "false",
            dados.padrao_firmware ? "true" : "false",
            (unsigned)dados.dinamica_percentual,
            (unsigned long)dados.amostras_geradas);
    } else if (comando == COMANDO_OBTER_ESTADO_SINCRONIZACAO &&
               tamanho_resposta == sizeof(resposta_sincronizacao_mestre_t)) {
        resposta_sincronizacao_mestre_t dados;
        char arquivo[256];
        memcpy(&dados, resposta, sizeof(dados));
        if (dados.versao_formato != COMANDO_FORMATO_SINCRONIZACAO) {
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"formato da sincronização não suportado\"}");
        }
        dados.arquivo_em_upload[sizeof(dados.arquivo_em_upload) - 1] = '\0';
        escapar_texto_json(arquivo, sizeof(arquivo), dados.arquivo_em_upload);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"sincronizacao\",\"comando\":%u,"
            "\"solicitacao\":%lu,\"resultado\":0,\"tentativas\":%u,"
            "\"duracao_ms\":%lu,\"formato\":%u,\"iniciado\":%s,"
            "\"cartao_disponivel\":%s,\"em_andamento\":%s,"
            "\"aguardando_confirmacao\":%s,\"falha_log_sd\":%s,"
            "\"sincronizacoes_iniciadas\":%lu,\"sincronizacoes_finalizadas\":%lu,"
            "\"arquivos_pendentes\":%lu,\"arquivos_upload_total\":%lu,"
            "\"arquivos_upload_concluidos\":%lu,"
            "\"arquivo_atual_bytes_enviados\":%lu,"
            "\"arquivo_atual_bytes_total\":%lu,"
            "\"velocidade_upload_bytes_s\":%lu,"
            "\"tempo_restante_upload_s\":%lu,"
            "\"ultimo_resultado_sincronizacao\":%ld,"
            "\"ultimo_resultado_nome\":\"%s\","
            "\"arquivos_ultima_sincronizacao\":%lu,"
            "\"bytes_ultima_sincronizacao\":%lu,"
            "\"duracao_ultima_sincronizacao_ms\":%lu,"
            "\"fim_ultima_sincronizacao_ms\":%lu,"
            "\"arquivo_em_upload\":\"%s\"}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms,
            (unsigned)dados.versao_formato,
            (dados.indicadores & SINCRONIZACAO_MESTRE_INICIADA) ? "true" : "false",
            (dados.indicadores & SINCRONIZACAO_MESTRE_CARTAO_DISPONIVEL) ? "true" : "false",
            (dados.indicadores & SINCRONIZACAO_MESTRE_EM_ANDAMENTO) ? "true" : "false",
            (dados.indicadores & SINCRONIZACAO_MESTRE_AGUARDANDO_CONFIRMACAO) ? "true" : "false",
            (dados.indicadores & SINCRONIZACAO_MESTRE_FALHA_LOG_SD) ? "true" : "false",
            (unsigned long)dados.sincronizacoes_iniciadas,
            (unsigned long)dados.sincronizacoes_finalizadas,
            (unsigned long)dados.arquivos_pendentes,
            (unsigned long)dados.arquivos_upload_total,
            (unsigned long)dados.arquivos_upload_concluidos,
            (unsigned long)dados.arquivo_atual_bytes_enviados,
            (unsigned long)dados.arquivo_atual_bytes_total,
            (unsigned long)dados.velocidade_upload_bytes_s,
            (unsigned long)dados.tempo_restante_upload_s,
            (long)dados.ultimo_resultado_sincronizacao,
            esp_err_to_name((esp_err_t)dados.ultimo_resultado_sincronizacao),
            (unsigned long)dados.arquivos_ultima_sincronizacao,
            (unsigned long)dados.bytes_ultima_sincronizacao,
            (unsigned long)dados.duracao_ultima_sincronizacao_ms,
            (unsigned long)dados.fim_ultima_sincronizacao_ms, arquivo);
    } else if (comando == COMANDO_OBTER_REDE_WIFI_SALVA &&
               tamanho_resposta == sizeof(resposta_rede_wifi_salva_t)) {
        resposta_rede_wifi_salva_t dados;
        char ssid[67];
        memcpy(&dados, resposta, sizeof(dados));
        dados.ssid[sizeof(dados.ssid) - 1] = '\0';
        escapar_texto_json(ssid, sizeof(ssid), dados.ssid);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"rede_wifi_salva\",\"comando\":%u,"
            "\"solicitacao\":%lu,\"resultado\":0,\"tentativas\":%u,"
            "\"duracao_ms\":%lu,\"indice\":%u,\"ssid\":\"%s\"}",
            (unsigned)comando, (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms,
            (unsigned)dados.indice + 1, ssid);
    } else if (comando == COMANDO_CONSULTAR_SATELITE &&
               tamanho_resposta == sizeof(resposta_consulta_diagnostico_satelite_t)) {
        resposta_consulta_diagnostico_satelite_t dados;
        memcpy(&dados, resposta, sizeof(dados));
        const resposta_diagnostico_satelite_t *d = &dados.diagnostico;
        if (dados.alvo != NO_COMANDO_VISITANTES ||
            dados.tipo != CONSULTA_SATELITE_DIAGNOSTICO ||
            d->versao_formato != COMANDO_FORMATO_DIAGNOSTICO_SATELITE)
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"diagnóstico incompatível\"}");
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"%s\",\"rtt_ms\":%lu,"
            "\"cpu_valida\":%s,\"cpu_total_decimos_percentual\":%u,"
            "\"cpu_nucleo_0_decimos_percentual\":%u,\"cpu_nucleo_1_decimos_percentual\":%u,"
            "\"temperatura_valida\":%s,\"temperatura_centesimos_c\":%d,"
            "\"temperatura_ultimo_erro\":%ld,\"tempo_ativo_ms\":%lu,"
            "\"heap_interno_livre\":%lu,\"heap_interno_minimo\":%lu,"
            "\"psram_total\":%lu,\"psram_livre\":%lu,\"clientes_wifi\":%u,"
            "\"tarefas_ativas\":%u,\"tarefas_truncadas\":%s,\"menor_pilha_livre_bytes\":%lu,"
            "\"motivo_reinicio\":%u}", consulta, (unsigned long)dados.rtt_ms,
            (d->indicadores & 1U) ? "true" : "false",
            (unsigned)d->cpu_total_decimos_percentual,
            (unsigned)d->cpu_nucleo_0_decimos_percentual,
            (unsigned)d->cpu_nucleo_1_decimos_percentual,
            (d->indicadores & 2U) ? "true" : "false",
            (int)d->temperatura_centesimos_c, (long)d->temperatura_ultimo_erro,
            (unsigned long)d->tempo_ativo_ms,
            (unsigned long)d->heap_interno_livre,
            (unsigned long)d->heap_interno_minimo,
            (unsigned long)d->psram_total, (unsigned long)d->psram_livre,
            (unsigned)d->clientes_wifi, (unsigned)d->tarefas_ativas,
            (d->indicadores & 4U) ? "true" : "false",
            (unsigned long)d->menor_pilha_livre_bytes,
            (unsigned)d->motivo_reinicio);
    } else if (comando == COMANDO_CONSULTAR_SATELITE &&
               tamanho_resposta == sizeof(resposta_consulta_clientes_wifi_satelite_t)) {
        resposta_consulta_clientes_wifi_satelite_t dados;
        memcpy(&dados, resposta, sizeof(dados));
        const resposta_clientes_wifi_satelite_t *s = &dados.situacao;
        if (dados.alvo != NO_COMANDO_VISITANTES ||
            dados.tipo != CONSULTA_SATELITE_CLIENTES_WIFI ||
            s->quantidade_pagina > 5 || s->quantidade_total > 10 ||
            (s->inicio != 0 && s->inicio != 5))
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"lista incompatível\"}");
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"%s\",\"rtt_ms\":%lu,"
            "\"limite_sessao_minutos\":%u,\"quantidade_total\":%u,"
            "\"inicio\":%u,\"clientes\":[", consulta,
            (unsigned long)dados.rtt_ms, (unsigned)s->limite_sessao_minutos,
            (unsigned)s->quantidade_total, (unsigned)s->inicio);
        for (uint8_t i = 0; i < s->quantidade_pagina && tamanho > 0 &&
                            tamanho < (int)sizeof(json); ++i) {
            const registro_cliente_wifi_satelite_t *c = &s->clientes[i];
            tamanho += snprintf(json + tamanho, sizeof(json) - (size_t)tamanho,
                "%s{\"mac\":\"%02X:%02X:%02X:%02X:%02X:%02X\","
                "\"aid\":%u,\"conectado_ms\":%lu}", i ? "," : "",
                c->mac[0], c->mac[1], c->mac[2], c->mac[3], c->mac[4], c->mac[5],
                (unsigned)c->aid, (unsigned long)c->conectado_ms);
        }
        if (tamanho > 0 && tamanho < (int)sizeof(json))
            tamanho += snprintf(json + tamanho, sizeof(json) - (size_t)tamanho, "]}");
    } else if (comando == COMANDO_AJUSTAR_RADIO_SATELITE &&
               tamanho_resposta == sizeof(resposta_radio_satelite_t)) {
        resposta_radio_satelite_t dados;
        memcpy(&dados, resposta, sizeof(dados));
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"canal_minimo\":%u,\"canal_maximo\":%u,\"capacidade_clientes\":%u,"
            "\"reinicio_pendente\":%s,\"salvo\":[%u,%u,%u,%u],\"ativo\":[%u,%u,%u,%u]}",
            (unsigned)dados.canal_minimo, (unsigned)dados.canal_maximo,
            (unsigned)dados.capacidade_clientes, dados.reinicio_pendente ? "true" : "false",
            (unsigned)dados.salvo.canal, (unsigned)dados.salvo.largura_mhz,
            (unsigned)dados.salvo.potencia_quartos_dbm, (unsigned)dados.salvo.maximo_clientes,
            (unsigned)dados.ativo.canal, (unsigned)dados.ativo.largura_mhz,
            (unsigned)dados.ativo.potencia_quartos_dbm, (unsigned)dados.ativo.maximo_clientes);
    } else if (comando == COMANDO_GERIR_WIFI_SATELITE &&
               tamanho_resposta == sizeof(resposta_gestao_wifi_satelite_t)) {
        resposta_gestao_wifi_satelite_t dados;
        memcpy(&dados, resposta, sizeof(dados));
        if (dados.alvo != NO_COMANDO_VISITANTES || !dados.aceito)
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"ação não confirmada\"}");
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"%s\",\"aceito\":true,"
            "\"limite_sessao_minutos\":%u}", consulta,
            (unsigned)dados.limite_sessao_minutos);
    } else if (comando == COMANDO_CONSULTAR_SATELITE &&
               tamanho_resposta == sizeof(resposta_consulta_satelite_t)) {
        resposta_consulta_satelite_t dados;
        char versao[65];
        memcpy(&dados, resposta, sizeof(dados));
        dados.versao[sizeof(dados.versao) - 1] = '\0';
        escapar_texto_json(versao, sizeof(versao), dados.versao);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"%s\",\"comando\":%u,"
            "\"solicitacao\":%lu,\"resultado\":0,\"tentativas\":%u,"
            "\"duracao_ms\":%lu,\"alvo\":%u,\"tipo\":%u,"
            "\"rtt_ms\":%lu,\"tempo_ativo_ms\":%lu,"
            "\"firmware\":\"%s\"}",
            consulta, (unsigned)comando,
            (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms, (unsigned)dados.alvo,
            (unsigned)dados.tipo, (unsigned long)dados.rtt_ms,
            (unsigned long)dados.tempo_ativo_ms, versao);
    } else if (acao && strcmp(consulta, "sincronizar_google") == 0 &&
               tamanho_resposta == sizeof(resposta_comando_acao_sincronizacao_t)) {
        resposta_comando_acao_sincronizacao_t dados;
        memcpy(&dados, resposta, sizeof(dados));
        if (!dados.confirmacao.aceito ||
            dados.confirmacao.comando != (uint16_t)comando ||
            dados.versao_formato != COMANDO_FORMATO_CONFIRMACAO_SINCRONIZACAO) {
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"confirmação de sincronização inválida\"}");
        }
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"%s\",\"acao\":\"%s\",\"comando\":%u,"
            "\"solicitacao\":%lu,\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,"
            "\"confirmada\":true,\"tempo_mestre_ms\":%lu,\"sincronizacao_id\":%lu,"
            "\"mensagem\":\"solicitação aceita pelo mestre\"}",
            consulta, consulta, (unsigned)comando,
            (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms,
            (unsigned long)dados.confirmacao.tempo_mestre_ms,
            (unsigned long)dados.sincronizacao_id);
    } else if (acao &&
               tamanho_resposta == sizeof(resposta_comando_acao_t)) {
        resposta_comando_acao_t dados;
        memcpy(&dados, resposta, sizeof(dados));
        if (!dados.aceito || dados.comando != (uint16_t)comando) {
            return enviar_json_comando(requisicao, "502 Bad Gateway",
                "{\"ok\":false,\"erro\":\"confirmação de ação inválida\"}");
        }
        ESP_LOGI(TAG, "Mestre confirmou a ação '%s'", consulta);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"%s\",\"acao\":\"%s\",\"comando\":%u,"
            "\"solicitacao\":%lu,\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,"
            "\"confirmada\":true,\"tempo_mestre_ms\":%lu,"
            "\"mensagem\":\"solicitação aceita pelo mestre\"}",
            consulta, consulta, (unsigned)comando,
            (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms,
            (unsigned long)dados.tempo_mestre_ms);
    } else if (acao && tamanho_resposta == 0) {
        // Compatibilidade durante a atualização gradual: a primeira versão
        // dos comandos confirmava a ação somente pelo código do cabeçalho.
        ESP_LOGW(TAG, "Mestre confirmou a ação '%s' no formato legado",
                 consulta);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"%s\",\"acao\":\"%s\",\"comando\":%u,"
            "\"solicitacao\":%lu,\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,"
            "\"confirmada\":true,\"formato\":\"legado\","
            "\"mensagem\":\"solicitação aceita pelo mestre\"}",
            consulta, consulta, (unsigned)comando,
            (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms);
    } else if (!acao) {
        char carga_hex[COMANDO_TAMANHO_MAXIMO_CARGA * 2 + 1];
        codificar_hexadecimal(carga_hex, sizeof(carga_hex), resposta,
                              tamanho_resposta);
        tamanho = snprintf(json, sizeof(json),
            "{\"ok\":true,\"consulta\":\"%s\",\"comando\":%u,\"solicitacao\":%lu,"
            "\"resultado\":0,\"tentativas\":%u,\"duracao_ms\":%lu,"
            "\"formato\":\"binario\",\"tamanho_resposta\":%u,\"carga_hex\":\"%s\"}",
            consulta, (unsigned)comando,
            (unsigned long)informacoes.identificador,
            (unsigned)informacoes.tentativas,
            (unsigned long)informacoes.duracao_ms,
            (unsigned)tamanho_resposta, carga_hex);
    }
    if (tamanho < 0 || tamanho >= (int)sizeof(json)) {
        return enviar_json_comando(requisicao, "502 Bad Gateway",
            "{\"ok\":false,\"erro\":\"resposta incompatível\"}");
    }
    return enviar_json_comando(requisicao, NULL, json);
}

static SemaphoreHandle_t vaga_mestre_api(httpd_req_t *requisicao)
{
    if (requisicao->method != HTTP_POST) return vagas_api_mestre_consultas;
    char query[64];
    char consulta[32];
    if (httpd_req_get_url_query_str(requisicao, query, sizeof(query)) == ESP_OK &&
        httpd_query_key_value(query, "consulta", consulta, sizeof(consulta)) == ESP_OK &&
        strcmp(consulta, "parada_emergencia") == 0)
        return vaga_api_mestre_parada;
    return vaga_api_mestre_acao;
}

static void concluir_requisicao_mestre_api(httpd_req_t *requisicao,
                                          SemaphoreHandle_t vaga)
{
    (void)processar_mestre_api(requisicao);
    httpd_req_async_handler_complete(requisicao);
    xSemaphoreGive(vaga);
}

static void tarefa_responder_mestre_api(void *argumento)
{
    httpd_req_t *requisicao = argumento;
    concluir_requisicao_mestre_api(requisicao, vaga_mestre_api(requisicao));
    vTaskDelete(NULL);
}

static void tarefa_responder_parada_mestre(void *argumento)
{
    (void)argumento;
    for (;;) {
        if (ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 0) continue;
        httpd_req_t *requisicao = requisicao_api_mestre_parada;
        requisicao_api_mestre_parada = NULL;
        concluir_requisicao_mestre_api(requisicao, vaga_api_mestre_parada);
    }
}

static esp_err_t responder_mestre_api(httpd_req_t *requisicao)
{
    if (!requisicao_local(requisicao)) return rejeitar_origem(requisicao);
    if (!atomic_load(&servidor_http_pronto))
        return enviar_json_comando(requisicao, "503 Service Unavailable",
            "{\"ok\":false,\"erro\":\"servidor iniciando\"}");
    SemaphoreHandle_t vagas = vaga_mestre_api(requisicao);
    if (xSemaphoreTake(vagas, 0) != pdTRUE)
        return enviar_json_comando(requisicao, "503 Service Unavailable",
            "{\"ok\":false,\"erro\":\"mestre ocupado; tente novamente\"}");
    httpd_req_t *requisicao_assincrona = NULL;
    esp_err_t erro = httpd_req_async_handler_begin(
        requisicao, &requisicao_assincrona);
    if (erro != ESP_OK) {
        xSemaphoreGive(vagas);
        return erro;
    }
    if (vagas == vaga_api_mestre_parada) {
        // A vaga só é liberada depois que a tarefa conclui a requisição.
        requisicao_api_mestre_parada = requisicao_assincrona;
        xTaskNotifyGive(tarefa_api_mestre_parada);
        return ESP_OK;
    }
    if (xTaskCreate(tarefa_responder_mestre_api, "api_mestre", PILHA_API_MESTRE_BYTES,
                    requisicao_assincrona, 4, NULL) != pdPASS) {
        (void)enviar_json_comando(
            requisicao_assincrona, "503 Service Unavailable",
            "{\"ok\":false,\"erro\":\"sem recursos para processar comando\"}");
        httpd_req_async_handler_complete(requisicao_assincrona);
        xSemaphoreGive(vagas);
        return ESP_OK;
    }
    return ESP_OK;
}

#define ARQUIVOS_SD_POR_PAGINA 6u
#define TEMPO_LEITURA_ARQUIVO_SD_MS 1500u

static codigo_resposta_comando_t solicitar_arquivo_sd(codigo_comando_t comando,
    const void *pedido, uint16_t tamanho, void *resposta, size_t capacidade, uint16_t *recebidos)
{
    const bool leitura = comando == COMANDO_LER_ARQUIVO_SD || comando == COMANDO_LER_ARQUIVO_SD_RAPIDO;
    const TickType_t prazo = pdMS_TO_TICKS(leitura ? TEMPO_LEITURA_ARQUIVO_SD_MS :
        comando == COMANDO_CATALOGO_ARQUIVOS_SD ? 2000 : 450);
    codigo_resposta_comando_t codigo = RESPOSTA_COMANDO_TIMEOUT;
    const unsigned limite = leitura ? 6 : 4;
    for (unsigned tentativa = 0; tentativa < limite; ++tentativa) {
        const esp_err_t erro = servico_comandos_satelite_solicitar_detalhado(
            comando, pedido, tamanho, resposta, capacidade, recebidos, &codigo, prazo, NULL);
        if (erro == ESP_ERR_TIMEOUT) codigo = RESPOSTA_COMANDO_TIMEOUT;
        else if (erro != ESP_OK) codigo = RESPOSTA_COMANDO_ERRO_INTERNO;
        if (comando == COMANDO_LIMPAR_CARTAO_SD) break;
        if (codigo != RESPOSTA_COMANDO_OCUPADO && !(leitura &&
            (codigo == RESPOSTA_COMANDO_TIMEOUT || codigo == RESPOSTA_COMANDO_ERRO_INTERNO))) break;
        if (tentativa + 1 < limite) vTaskDelay(pdMS_TO_TICKS(50u * (tentativa + 1)));
    }
    return codigo;
}

static esp_err_t responder_erro_arquivo_sd(httpd_req_t *req, codigo_resposta_comando_t codigo)
{
    switch (codigo) {
        case RESPOSTA_COMANDO_NEGADO:
            return enviar_json_comando(req, "403 Forbidden", "{\"erro\":\"Permissão recusada pelo Mestre.\"}");
        case RESPOSTA_COMANDO_NAO_SUPORTADO:
            return enviar_json_comando(req, "501 Not Implemented", "{\"erro\":\"Firmware do Mestre sem exportação de arquivos.\"}");
        case RESPOSTA_COMANDO_OCUPADO:
            return enviar_json_comando(req, "503 Service Unavailable", "{\"erro\":\"Cartão SD indisponível ou ocupado.\"}");
        case RESPOSTA_COMANDO_CARGA_INVALIDA:
            return enviar_json_comando(req, "404 Not Found", "{\"erro\":\"Arquivo indisponível. Atualize a lista.\"}");
        case RESPOSTA_COMANDO_TIMEOUT:
            return enviar_json_comando(req, "504 Gateway Timeout", "{\"erro\":\"O Mestre não respondeu a tempo.\"}");
        default:
            return enviar_json_comando(req, "502 Bad Gateway", "{\"erro\":\"Falha na leitura do cartão SD.\"}");
    }
}

static esp_err_t listar_arquivos_sd(httpd_req_t *req, solicitacao_arquivo_sd_t *pedido, bool recentes)
{
    char json[1024] = "{\"arquivos\":[";
    size_t usados = strlen(json);
    unsigned exibidos = 0;
    bool tem_mais = false;
    bool fim = false;
    bool legado = false;
    while (!fim && !tem_mais) {
        resposta_catalogo_arquivo_sd_t pagina = {0};
        uint16_t recebidos = 0;
        codigo_resposta_comando_t codigo;
        if (!legado) {
            if (recentes) {
                const solicitacao_catalogo_arquivo_sd_t ordenado = {*pedido, ARQUIVOS_SD_MAIS_RECENTES};
                codigo = solicitar_arquivo_sd(COMANDO_CATALOGO_ARQUIVOS_SD,
                    &ordenado, sizeof(ordenado), &pagina, sizeof(pagina), &recebidos);
                if (exibidos == 0 && (codigo == RESPOSTA_COMANDO_CARGA_INVALIDA ||
                                     codigo == RESPOSTA_COMANDO_NAO_SUPORTADO)) {
                    recentes = false;
                    continue;
                }
            } else {
                codigo = solicitar_arquivo_sd(COMANDO_CATALOGO_ARQUIVOS_SD,
                    pedido, sizeof(*pedido), &pagina, sizeof(pagina), &recebidos);
            }
            if (codigo == RESPOSTA_COMANDO_NAO_SUPORTADO) {
                if (pedido->nome[0] != '\0')
                    return enviar_json_comando(req, "501 Not Implemented",
                        "{\"erro\":\"Atualize o Mestre para usar a busca por nome.\"}");
                legado = true;
                continue;
            }
        } else {
            codigo = solicitar_arquivo_sd(COMANDO_LISTAR_ARQUIVO_SD, pedido, sizeof(*pedido),
                &pagina.itens[0].arquivo, sizeof(pagina.itens[0].arquivo), &recebidos);
        }
        if (codigo != RESPOSTA_COMANDO_OK) return responder_erro_arquivo_sd(req, codigo);
        if (recebidos != (legado ? sizeof(resposta_item_arquivo_sd_t) : sizeof(pagina)))
            return responder_erro_arquivo_sd(req, RESPOSTA_COMANDO_ERRO_INTERNO);
        for (unsigned i = 0; i < (legado ? 1u : ARQUIVO_SD_ITENS_POR_CONSULTA); ++i) {
            const item_catalogo_arquivo_sd_t item = pagina.itens[i];
            if (!memchr(item.arquivo.nome, 0, sizeof(item.arquivo.nome)))
                return responder_erro_arquivo_sd(req, RESPOSTA_COMANDO_ERRO_INTERNO);
            if (item.arquivo.nome[0] == '\0') {
                fim = true;
                break;
            }
            if (exibidos == ARQUIVOS_SD_POR_PAGINA) {
                tem_mais = true;
                break;
            }
            char nome[ARQUIVO_SD_NOME_MAX * 2u];
            escapar_texto_json(nome, sizeof(nome), item.arquivo.nome);
            const int escritos = snprintf(json + usados, sizeof(json) - usados,
                "%s{\"nome\":\"%s\",\"bytes\":%lu,\"modificado_em_s\":%lu}",
                exibidos ? "," : "", nome, (unsigned long)item.arquivo.tamanho,
                (unsigned long)item.modificado_em_s);
            if (escritos < 0 || (size_t)escritos >= sizeof(json) - usados - 48)
                return responder_erro_arquivo_sd(req, RESPOSTA_COMANDO_ERRO_INTERNO);
            usados += (size_t)escritos;
            ++exibidos;
            ++pedido->posicao;
        }
    }
    snprintf(json + usados, sizeof(json) - usados, "],\"mais\":%s,\"ordem\":\"%s\"}",
        tem_mais ? "true" : "false", recentes ? "recentes" : "cartao");
    return enviar_json_comando(req, NULL, json);
}

static esp_err_t baixar_arquivo_sd(httpd_req_t *req, solicitacao_arquivo_sd_t *pedido, bool com_crc)
{
    const size_t cabecalho = offsetof(resposta_trecho_rapido_arquivo_sd_t, bytes);
    codigo_comando_t comando = COMANDO_LER_ARQUIVO_SD_RAPIDO;
    uint32_t tamanho = 0;
    uint32_t crc = 0;
    bool iniciou = false;
    char lote[1024];
    char disposicao[ARQUIVO_SD_NOME_MAX + 32u], total[16];
    size_t usados = 0;
    do {
        resposta_trecho_rapido_arquivo_sd_t trecho;
        uint16_t recebidos = 0;
        codigo_resposta_comando_t codigo = solicitar_arquivo_sd(comando,
            pedido, sizeof(*pedido), &trecho, sizeof(trecho), &recebidos);
        if (!iniciou && comando == COMANDO_LER_ARQUIVO_SD_RAPIDO &&
            codigo == RESPOSTA_COMANDO_NAO_SUPORTADO) {
            comando = COMANDO_LER_ARQUIVO_SD;
            continue;
        }
        if (codigo == RESPOSTA_COMANDO_OK && recebidos < cabecalho)
            codigo = RESPOSTA_COMANDO_ERRO_INTERNO;
        if (codigo == RESPOSTA_COMANDO_OK && !iniciou) tamanho = trecho.tamanho;
        if (codigo == RESPOSTA_COMANDO_OK && (trecho.tamanho < tamanho ||
            (tamanho > pedido->posicao && recebidos == cabecalho)))
            codigo = RESPOSTA_COMANDO_ERRO_INTERNO;
        if (codigo != RESPOSTA_COMANDO_OK) {
            ESP_LOGW(TAG, "Download SD %s interrompido em %lu/%lu bytes: código=%u",
                pedido->nome, (unsigned long)pedido->posicao, (unsigned long)tamanho, (unsigned)codigo);
            if (!iniciou) return responder_erro_arquivo_sd(req, codigo);
            return ESP_FAIL;
        }
        if (!iniciou) {
            snprintf(disposicao, sizeof(disposicao), "attachment; filename=\"%s\"", pedido->nome);
            snprintf(total, sizeof(total), "%lu", (unsigned long)tamanho);
            httpd_resp_set_type(req, "application/octet-stream");
            httpd_resp_set_hdr(req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(req, "Content-Disposition", disposicao);
            httpd_resp_set_hdr(req, "X-File-Bytes", total);
            if (com_crc) httpd_resp_set_hdr(req, "X-Log-CRC32", "trailer");
            if (tamanho == 0) return httpd_resp_send(req, "", 0);
        }
        size_t bytes = recebidos - cabecalho;
        if (bytes > tamanho - pedido->posicao) bytes = tamanho - pedido->posicao;
        if (com_crc) crc = protocolo_atualizar_crc32(crc, trecho.bytes, bytes);
        // Envia o primeiro trecho junto dos cabeçalhos para anunciar o tamanho cedo.
        if (!iniciou) {
            if (httpd_resp_send_chunk(req, (const char*)trecho.bytes, bytes) != ESP_OK) return ESP_FAIL;
            iniciou = true;
        } else {
            if (usados + bytes > sizeof(lote)) {
                if (httpd_resp_send_chunk(req, lote, usados) != ESP_OK) return ESP_FAIL;
                usados = 0;
            }
            memcpy(lote + usados, trecho.bytes, bytes);
            usados += bytes;
        }
        pedido->posicao += bytes;
    } while (!iniciou || pedido->posicao < tamanho);
    if (usados != 0 && httpd_resp_send_chunk(req, lote, usados) != ESP_OK) return ESP_FAIL;
    if (com_crc) {
        char rodape[9];
        snprintf(rodape, sizeof(rodape), "%08lx", (unsigned long)crc);
        if (httpd_resp_send_chunk(req, rodape, sizeof(rodape) - 1u) != ESP_OK) return ESP_FAIL;
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t processar_arquivos_sd(httpd_req_t *req)
{
    char corpo[COMANDO_TAMANHO_MAXIMO_CARGA + ARQUIVO_SD_NOME_MAX + 12u];
    if (receber_corpo_texto(req, corpo, sizeof(corpo)) != ESP_OK || strlen(corpo) != req->content_len)
        return enviar_json_comando(req, "400 Bad Request", "{\"erro\":\"Pedido de arquivo inválido.\"}");
    char *cursor = corpo;
    char *tipo = proximo_campo(&cursor);
    char *alvo = proximo_campo(&cursor);
    char *senha = proximo_campo(&cursor);
    if (strcmp(tipo, "limpar") == 0) {
        if (!alvo || !senha || *senha == '\0' || cursor != NULL ||
            strlen(senha) >= COMANDO_TAMANHO_MAXIMO_CARGA ||
            (strcmp(alvo, "APAGAR") != 0 && strcmp(alvo, "estado") != 0))
            return enviar_json_comando(req, "400 Bad Request", "{\"erro\":\"Pedido de limpeza inválido.\"}");
        uint32_t sessao = 0;
        uint16_t recebidos = 0;
        codigo_resposta_comando_t codigo = solicitar_arquivo_sd(COMANDO_AUTORIZAR_ARQUIVOS_SD,
            senha, (uint16_t)(strlen(senha) + 1), &sessao, sizeof(sessao), &recebidos);
        if (codigo != RESPOSTA_COMANDO_OK) return responder_erro_arquivo_sd(req, codigo);
        if (recebidos != sizeof(sessao) || sessao == 0)
            return responder_erro_arquivo_sd(req, RESPOSTA_COMANDO_ERRO_INTERNO);
        const solicitacao_limpeza_sd_t pedido = {sessao, strcmp(alvo, "APAGAR") == 0};
        resposta_limpeza_sd_t resultado = {0};
        codigo = solicitar_arquivo_sd(COMANDO_LIMPAR_CARTAO_SD, &pedido, sizeof(pedido),
            &resultado, sizeof(resultado), &recebidos);
        if (codigo == RESPOSTA_COMANDO_OCUPADO)
            return enviar_json_comando(req, "409 Conflict",
                "{\"erro\":\"Confira o SD. Encerre qualquer teste ou envio ao Google antes de apagar.\"}");
        if (codigo != RESPOSTA_COMANDO_OK) return responder_erro_arquivo_sd(req, codigo);
        if (recebidos != sizeof(resultado) || resultado.etapa > LIMPEZA_SD_FALHOU)
            return responder_erro_arquivo_sd(req, RESPOSTA_COMANDO_ERRO_INTERNO);
        char json[80];
        snprintf(json, sizeof(json), "{\"etapa\":%u,\"excluidos\":%lu}",
            (unsigned)resultado.etapa, (unsigned long)resultado.excluidos);
        return enviar_json_comando(req, NULL, json);
    }
    uint32_t categoria = 0;
    if (!alvo || (cursor && *cursor) || !converter_uint32(tipo, &categoria) ||
        categoria > ARQUIVO_SD_AUTONOMIA)
        return enviar_json_comando(req, "400 Bad Request", "{\"erro\":\"Pedido de arquivo inválido.\"}");
    solicitacao_arquivo_sd_t pedido = {0};
    pedido.tipo = (uint8_t)categoria;
    uint32_t posicao = 0;
    char *busca = strchr(alvo, ':');
    if (busca != NULL) *busca++ = '\0';
    const bool listar = converter_uint32(alvo, &posicao);
    if (busca != NULL) {
        const size_t tamanho = strlen(busca);
        if (!listar || tamanho >= sizeof(pedido.nome) ||
            strspn(busca, "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_.-") != tamanho)
            return enviar_json_comando(req, "400 Bad Request", "{\"erro\":\"Busca por nome inválida.\"}");
        memcpy(pedido.nome, busca, tamanho + 1);
    }
    if (listar) {
        if (posicao > UINT32_MAX - ARQUIVOS_SD_POR_PAGINA)
            return enviar_json_comando(req, "400 Bad Request", "{\"erro\":\"Página inválida.\"}");
        pedido.posicao = posicao;
    } else {
        const size_t tamanho = strlen(alvo);
        if (tamanho == 0 || tamanho >= sizeof(pedido.nome) || strspn(alvo,
            "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_.-") != tamanho)
            return enviar_json_comando(req, "400 Bad Request", "{\"erro\":\"Nome de arquivo inválido.\"}");
        memcpy(pedido.nome, alvo, tamanho + 1);
    }
    char query[64], ordem[16];
    const bool tem_query = httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK;
    if (!listar) {
        char integridade[4];
        const bool com_crc = categoria == ARQUIVO_SD_LOGS && tem_query &&
            httpd_query_key_value(query, "integridade", integridade, sizeof(integridade)) == ESP_OK &&
            strcmp(integridade, "1") == 0;
        return baixar_arquivo_sd(req, &pedido, com_crc);
    }
    const bool recentes = tem_query &&
        httpd_query_key_value(query, "ordem", ordem, sizeof(ordem)) == ESP_OK && strcmp(ordem, "recentes") == 0;
    return listar_arquivos_sd(req, &pedido, recentes);
}

static void tarefa_arquivos_sd(void *arg)
{
    httpd_req_t *req = arg;
    const httpd_handle_t servidor = req->handle;
    const int socket = httpd_req_to_sockfd(req);
    const esp_err_t erro = processar_arquivos_sd(req);
    httpd_req_async_handler_complete(req);
    if (erro != ESP_OK) httpd_sess_trigger_close(servidor, socket);
    xSemaphoreGive(vaga_api_arquivos_sd);
    vTaskDelete(NULL);
}

static esp_err_t responder_arquivos_sd(httpd_req_t *req)
{
    if (!requisicao_local(req)) return rejeitar_origem(req);
    if (!atomic_load(&servidor_http_pronto) || xSemaphoreTake(vaga_api_arquivos_sd, 0) != pdTRUE)
        return enviar_json_comando(req, "503 Service Unavailable", "{\"erro\":\"Aguarde a consulta ou download em andamento.\"}");
    httpd_req_t *copia = NULL;
    esp_err_t erro = httpd_req_async_handler_begin(req, &copia);
    if (erro == ESP_OK && xTaskCreate(tarefa_arquivos_sd, "api_arquivo", PILHA_API_MESTRE_BYTES,
        copia, 3, NULL) == pdPASS) return ESP_OK;
    if (copia != NULL) {
        (void)enviar_json_comando(copia, "503 Service Unavailable", "{\"erro\":\"Sem memória para o download.\"}");
        httpd_req_async_handler_complete(copia);
        erro = ESP_OK;
    }
    xSemaphoreGive(vaga_api_arquivos_sd);
    return erro;
}

static esp_err_t responder_telemetria(httpd_req_t *requisicao)
{
    if (!requisicao_local(requisicao)) return rejeitar_origem(requisicao);
    dados_telemetria_t dados = { 0 };
    receptor_uart_obter_dados(&dados);
    uint32_t agora_ms = (uint32_t)(esp_timer_get_time() / 1000);
    uint32_t idade_ms = dados.ultimo_recebimento_ms == 0 ? UINT32_MAX : agora_ms - dados.ultimo_recebimento_ms;
    char autonomia[6] = "null";
    if (dados.valido && (dados.simulado || (dados.autonomia_decimos_km & TELEMETRIA_AUTONOMIA_REAL_VALIDA))) {
        unsigned distancia = dados.autonomia_decimos_km;
        if (!dados.simulado) distancia &= TELEMETRIA_AUTONOMIA_DISTANCIA_MASCARA;
        snprintf(autonomia, sizeof(autonomia), "%u", distancia);
    }
    char json[2048];
    int tamanho = snprintf(json, sizeof(json),
        "{\"valido\":%s,\"idade_ms\":%lu,\"sequencia\":%u,\"tempo_mestre_ms\":%lu,\"tensao_adc_bruta\":%u,"
        "\"aceleracao_x\":%d,\"aceleracao_y\":%d,\"aceleracao_z\":%d,\"giroscopio_x\":%d,\"giroscopio_y\":%d,\"giroscopio_z\":%d,"
        "\"aceleracao_x_milesimos_g\":%d,\"aceleracao_y_milesimos_g\":%d,\"aceleracao_z_milesimos_g\":%d,"
        "\"giroscopio_x_centesimos_graus_s\":%d,\"giroscopio_y_centesimos_graus_s\":%d,\"giroscopio_z_centesimos_graus_s\":%d,"
        "\"aceleracao_longitudinal_milesimos_g\":%d,\"temperatura_mpu_centesimos_c\":%d,\"estado_mpu\":%u,\"pacotes_validos\":%lu,\"pacotes_invalidos\":%lu,"
        "\"marcha\":%u,\"simulado\":%s,\"velocidade_centesimos_kmh\":%u,\"aceleracao_milesimos_ms2\":%d,"
        "\"acelerador_decimos_percentual\":%u,\"freio_decimos_percentual\":%u,\"tensao_pacote_mv\":%u,\"corrente_centesimos_a\":%d,\"carga_decimos_percentual\":%u,"
        "\"tensoes_celulas_mv\":[%u,%u,%u,%u],\"latitude_micrograus\":%ld,\"longitude_micrograus\":%ld,\"rumo_decimos_grau\":%u,"
        "\"distancias_cm\":[%u,%u,%u,%u,%u,%u,%u,%u],\"potencia_w\":%.2f,\"autonomia_decimos_km\":%s,\"percurso_metros\":%lu,\"odometro_metros\":%lu,"
        "\"falhas_crc\":%lu,\"falhas_cabecalho\":%lu,\"falhas_conteudo\":%lu,\"pacotes_perdidos\":%lu,\"pacotes_duplicados\":%lu,\"reinicios_mestre\":%lu,"
        "\"intervalo_medio_ms\":%lu,\"jitter_medio_ms\":%lu,\"latencia_relativa_ms\":%lu,\"taxa_pacotes_centesimos_hz\":%lu,\"taxa_perda_centesimos_percentual\":%lu,"
        "\"ina_shunt_microvolts\":%ld,\"ina_temperatura_centesimos_c\":%d,\"ina_energia_mwh\":%lu,\"ina_carga_mah\":%ld,\"ina_diagnostico\":%u,\"estado_ina\":%u}",
        dados.valido ? "true" : "false", (unsigned long)idade_ms,
        (unsigned)dados.sequencia,
        (unsigned long)dados.tempo_mestre_ms, (unsigned)dados.tensao_adc_bruta,
        dados.aceleracao_x,
        dados.aceleracao_y, dados.aceleracao_z, dados.giroscopio_x, dados.giroscopio_y,
        dados.giroscopio_z,
        dados.aceleracao_x_milesimos_g, dados.aceleracao_y_milesimos_g,
        dados.aceleracao_z_milesimos_g,
        dados.giroscopio_x_centesimos_graus_s,
        dados.giroscopio_y_centesimos_graus_s,
        dados.giroscopio_z_centesimos_graus_s,
        dados.aceleracao_longitudinal_milesimos_g,
        dados.temperatura_mpu_centesimos_c, (unsigned)dados.estado_mpu,
        (unsigned long)dados.pacotes_validos, (unsigned long)dados.pacotes_invalidos,
        (unsigned)dados.marcha, dados.simulado ? "true" : "false",
        (unsigned)dados.velocidade_centesimos_kmh, dados.aceleracao_milesimos_ms2,
        (unsigned)dados.acelerador_decimos_percentual, (unsigned)dados.freio_decimos_percentual,
        (unsigned)dados.tensao_pacote_mv, dados.corrente_centesimos_a,
        (unsigned)dados.carga_decimos_percentual,
        (unsigned)dados.tensoes_celulas_mv[0], (unsigned)dados.tensoes_celulas_mv[1],
        (unsigned)dados.tensoes_celulas_mv[2], (unsigned)dados.tensoes_celulas_mv[3],
        (long)dados.latitude_micrograus, (long)dados.longitude_micrograus,
        (unsigned)dados.rumo_decimos_grau,
        (unsigned)dados.distancias_cm[0], (unsigned)dados.distancias_cm[1],
        (unsigned)dados.distancias_cm[2], (unsigned)dados.distancias_cm[3],
        (unsigned)dados.distancias_cm[4], (unsigned)dados.distancias_cm[5],
        (unsigned)dados.distancias_cm[6], (unsigned)dados.distancias_cm[7],
        dados.potencia_w,
        autonomia, (unsigned long)dados.percurso_metros,
        (unsigned long)dados.odometro_metros,
        (unsigned long)dados.falhas_crc, (unsigned long)dados.falhas_cabecalho,
        (unsigned long)dados.falhas_conteudo,
        (unsigned long)dados.pacotes_perdidos, (unsigned long)dados.pacotes_duplicados,
        (unsigned long)dados.reinicios_mestre,
        (unsigned long)dados.intervalo_medio_ms,
        (unsigned long)dados.jitter_medio_ms,
        (unsigned long)dados.latencia_relativa_ms,
        (unsigned long)dados.taxa_pacotes_centesimos_hz,
        (unsigned long)dados.taxa_perda_centesimos_percentual,
        (long)dados.ina_shunt_microvolts,
        dados.ina_temperatura_centesimos_c,
        (unsigned long)dados.ina_energia_mwh,
        (long)dados.ina_carga_mah,
        (unsigned)dados.ina_diagnostico,
        (unsigned)dados.estado_ina);
    if (tamanho < 0 || tamanho >= (int)sizeof(json)) {
        ESP_LOGE(TAG, "JSON de telemetria excedeu o buffer interno");
        return httpd_resp_send_err(requisicao, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "telemetria indisponivel");
    }
    httpd_resp_set_type(requisicao, "application/json");
    return httpd_resp_send(requisicao, json, tamanho);
}

static esp_err_t responder_diagnostico_api(httpd_req_t *requisicao)
{
    if (!requisicao_local(requisicao)) return rejeitar_origem(requisicao);
    dados_telemetria_t dados = {0};
    estatisticas_gerenciador_uart_t uart = {0};
    const estatisticas_servico_comandos_satelite_t comandos =
        servico_comandos_satelite_obter_estatisticas();
    const situacao_servico_ota_satelite_t ota =
        servico_ota_satelite_obter_situacao();
    const diagnostico_sistema_t sistema = diagnostico_sistema_obter();
    receptor_uart_obter_dados(&dados);
    gerenciador_uart_obter_estatisticas(&uart);
    const situacao_radio_wifi_t radio = gerenciador_wifi_obter_radio();
    const uint32_t agora_ms = (uint32_t)(esp_timer_get_time() / 1000);
    const uint32_t idade_ms = dados.ultimo_recebimento_ms == 0
                                  ? UINT32_MAX : agora_ms - dados.ultimo_recebimento_ms;
    char versao_ota[sizeof(ota.versao_destino) * 2 + 1];
    escapar_texto_json(versao_ota, sizeof(versao_ota), ota.versao_destino);
    char tarefa_cpu[sizeof(sistema.cpu_tarefa_pico) * 2 + 1];
    char tarefa_pilha[sizeof(sistema.tarefa_menor_pilha) * 2 + 1];
    escapar_texto_json(tarefa_cpu, sizeof(tarefa_cpu),
                       sistema.cpu_tarefa_pico);
    escapar_texto_json(tarefa_pilha, sizeof(tarefa_pilha),
                       sistema.tarefa_menor_pilha);
    char json[4096];
    const int tamanho = snprintf(json, sizeof(json),
        "{\"valido\":%s,\"idade_ms\":%lu,\"versao_firmware\":\"%s\",\"versao_protocolo\":%u,"
        "\"compilacao_data\":\"%s\",\"compilacao_hora\":\"%s\",\"tempo_ativo_ms\":%lu,\"motivo_reinicio\":%u,"
        "\"heap_livre\":%lu,\"heap_minimo\":%lu,\"heap_maior_bloco\":%lu,\"clientes_wifi\":%u,"
        "\"heap_interno_total\":%lu,\"heap_interno_livre\":%lu,\"heap_interno_minimo\":%lu,\"heap_interno_maior_bloco\":%lu,"
        "\"psram_total\":%lu,\"psram_livre\":%lu,\"psram_minima\":%lu,\"psram_maior_bloco\":%lu,"
        "\"dma_livre\":%lu,\"dma_maior_bloco\":%lu,\"cpu_valida\":%s,\"cpu_total_decimos_percentual\":%u,"
        "\"cpu_nucleo_0_decimos_percentual\":%u,\"cpu_nucleo_1_decimos_percentual\":null,\"cpu_tarefa_pico_decimos_percentual\":%u,"
        "\"cpu_tarefa_pico\":\"%s\",\"tarefas_ativas\":%lu,\"tarefas_truncadas\":%s,\"menor_pilha_livre_bytes\":%lu,\"tarefa_menor_pilha\":\"%s\","
        "\"temperatura_valida\":%s,\"temperatura_centesimos_c\":%ld,\"temperatura_ultimo_erro\":%ld,"
        "\"nome_local\":\"%s\",\"wifi_ssid\":\"%s\",\"wifi_ip\":\"%s\",\"wifi_largura_mhz\":%u,"
        "\"wifi_canal\":%u,\"wifi_potencia_quartos_dbm\":%d,"
        "\"sequencia\":%u,\"reinicios_mestre\":%lu,\"taxa_perda_centesimos_percentual\":%lu,"
        "\"taxa_pacotes_centesimos_hz\":%lu,\"intervalo_medio_ms\":%lu,\"jitter_medio_ms\":%lu,\"latencia_relativa_ms\":%lu,"
        "\"pacotes_validos\":%lu,\"pacotes_invalidos\":%lu,\"pacotes_perdidos\":%lu,\"pacotes_duplicados\":%lu,"
        "\"falhas_crc\":%lu,\"falhas_cabecalho\":%lu,\"falhas_conteudo\":%lu,"
        "\"uart_inicializada\":%s,\"uart_envios_ok\":%lu,\"uart_erros_envio\":%lu,\"uart_recepcoes_ok\":%lu,\"uart_erros_recepcao\":%lu,"
        "\"bytes_recebidos\":%llu,\"bytes_enviados\":%llu,\"uart_estouros_fifo\":%lu,\"uart_buffers_cheios\":%lu,"
        "\"uart_erros_quadro\":%lu,\"uart_erros_paridade\":%lu,\"uart_sinais_break\":%lu,\"uart_ultimo_erro_envio\":%ld,\"uart_ultimo_erro_recepcao\":%ld,"
        "\"comandos_solicitacoes_recebidas\":%lu,\"comandos_respostas_enviadas\":%lu,\"comandos_solicitacoes_enviadas\":%lu,"
        "\"comandos_ok\":%lu,\"comandos_repeticoes\":%lu,\"comandos_timeout\":%lu,\"comandos_invalidos\":%lu,\"comandos_ultimo_erro\":%ld,"
        "\"ota_iniciado\":%s,\"ota_recebendo\":%s,\"ota_sessao\":%lu,\"ota_tamanho_total\":%lu,\"ota_bytes_recebidos\":%lu,"
        "\"ota_quadros_recebidos\":%lu,\"ota_falhas\":%lu,\"ota_ultimo_erro\":%ld,\"ota_versao_destino\":\"%s\"}",
        dados.valido ? "true" : "false", (unsigned long)idade_ms,
        esp_app_get_description()->version,
        (unsigned)TELEMETRIA_VERSAO_PROTOCOLO,
        esp_app_get_description()->date, esp_app_get_description()->time,
        (unsigned long)agora_ms, (unsigned)esp_reset_reason(),
        (unsigned long)esp_get_free_heap_size(),
        (unsigned long)esp_get_minimum_free_heap_size(),
        (unsigned long)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
        radio.clientes,
        (unsigned long)sistema.heap_interno_total,
        (unsigned long)sistema.heap_interno_livre,
        (unsigned long)sistema.heap_interno_minimo,
        (unsigned long)sistema.heap_interno_maior_bloco,
        (unsigned long)sistema.psram_total,
        (unsigned long)sistema.psram_livre,
        (unsigned long)sistema.psram_minima,
        (unsigned long)sistema.psram_maior_bloco,
        (unsigned long)sistema.dma_livre,
        (unsigned long)sistema.dma_maior_bloco,
        sistema.cpu_valida ? "true" : "false",
        (unsigned)sistema.cpu_total_decimos_percentual,
        (unsigned)sistema.cpu_nucleo_0_decimos_percentual,
        (unsigned)sistema.cpu_tarefa_pico_decimos_percentual,
        tarefa_cpu, (unsigned long)sistema.tarefas_ativas,
        sistema.tarefas_truncadas ? "true" : "false",
        (unsigned long)sistema.menor_pilha_livre_bytes, tarefa_pilha,
        sistema.temperatura_valida ? "true" : "false",
        (long)sistema.temperatura_centesimos_c,
        (long)sistema.temperatura_ultimo_erro,
        WIFI_IP_AP_TEXTO, WIFI_SSID, WIFI_IP_AP_TEXTO,
        (unsigned)radio.largura_mhz, (unsigned)radio.canal,
        (int)radio.potencia_quartos_dbm, (unsigned)dados.sequencia,
        (unsigned long)dados.reinicios_mestre,
        (unsigned long)dados.taxa_perda_centesimos_percentual,
        (unsigned long)dados.taxa_pacotes_centesimos_hz,
        (unsigned long)dados.intervalo_medio_ms, (unsigned long)dados.jitter_medio_ms,
        (unsigned long)dados.latencia_relativa_ms,
        (unsigned long)dados.pacotes_validos, (unsigned long)dados.pacotes_invalidos,
        (unsigned long)dados.pacotes_perdidos, (unsigned long)dados.pacotes_duplicados,
        (unsigned long)dados.falhas_crc, (unsigned long)dados.falhas_cabecalho,
        (unsigned long)dados.falhas_conteudo,
        uart.inicializado ? "true" : "false",
        (unsigned long)uart.envios_ok, (unsigned long)uart.erros_envio,
        (unsigned long)uart.recepcoes_ok, (unsigned long)uart.erros_recepcao,
        (unsigned long long)uart.bytes_recebidos, (unsigned long long)uart.bytes_enviados,
        (unsigned long)uart.estouros_fifo, (unsigned long)uart.buffers_cheios,
        (unsigned long)uart.erros_quadro, (unsigned long)uart.erros_paridade,
        (unsigned long)uart.sinais_break, (long)uart.ultimo_erro_envio,
        (long)uart.ultimo_erro_recepcao,
        (unsigned long)comandos.solicitacoes_recebidas,
        (unsigned long)comandos.respostas_enviadas,
        (unsigned long)comandos.solicitacoes_enviadas,
        (unsigned long)comandos.respostas_recebidas,
        (unsigned long)comandos.repeticoes,
        (unsigned long)comandos.timeouts,
        (unsigned long)comandos.quadros_invalidos, (long)comandos.ultimo_erro,
        ota.iniciado ? "true" : "false", ota.recebendo ? "true" : "false",
        (unsigned long)ota.sessao, (unsigned long)ota.tamanho_total,
        (unsigned long)ota.bytes_recebidos,
        (unsigned long)ota.quadros_recebidos, (unsigned long)ota.falhas,
        (long)ota.ultimo_erro, versao_ota);
    if (tamanho < 0 || tamanho >= (int)sizeof(json)) {
        return httpd_resp_send_err(requisicao, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "diagnostico indisponivel");
    }
    httpd_resp_set_type(requisicao, "application/json");
    return httpd_resp_send(requisicao, json, tamanho);
}

static esp_err_t responder_redirecionamento_cativo(
    httpd_req_t *requisicao, httpd_err_code_t codigo)
{
    (void)codigo;
    if (requisicao->method != HTTP_GET ||
        (host_do_painel(requisicao) && strncmp(requisicao->uri, "/api/", 5) == 0)) {
        return httpd_resp_send_err(requisicao, HTTPD_404_NOT_FOUND, "Rota indisponivel");
    }
    static uint32_t redirecionamentos;
    if (++redirecionamentos == 1 || redirecionamentos % 20 == 0) {
        ESP_LOGI(TAG, "Portal HTTP: %lu redirecionamento(s); último caminho=%s",
                 (unsigned long)redirecionamentos, requisicao->uri);
    }
    httpd_resp_set_status(requisicao, "302 Found");
    httpd_resp_set_hdr(requisicao, "Location", URL_IP_PORTAL_ENTRADA);
    httpd_resp_set_hdr(requisicao, "Cache-Control", "no-store, max-age=0");
    return httpd_resp_send(requisicao, "Abrindo o painel local...",
                           HTTPD_RESP_USE_STRLEN);
}

esp_err_t servidor_web_iniciar(void)
{
    if (atomic_load(&servidor_http_pronto)) return ESP_OK;
    // Uma nova tentativa encerra primeiro um servidor com rotas incompletas.
    if (servidor_http != NULL) {
        const esp_err_t erro = httpd_stop(servidor_http);
        if (erro != ESP_OK) return erro;
        servidor_http = NULL;
    }

    if (vagas_api_mestre_consultas == NULL)
        vagas_api_mestre_consultas = xSemaphoreCreateCounting(
            MAXIMO_CONSULTAS_MESTRE_SIMULTANEAS,
            MAXIMO_CONSULTAS_MESTRE_SIMULTANEAS);
    if (vaga_api_mestre_acao == NULL)
        vaga_api_mestre_acao = xSemaphoreCreateCounting(1, 1);
    if (vaga_api_arquivos_sd == NULL)
        vaga_api_arquivos_sd = xSemaphoreCreateCounting(1, 1);
    if (vaga_api_mestre_parada == NULL) {
        vaga_api_mestre_parada = xSemaphoreCreateBinaryStatic(&memoria_vaga_api_mestre_parada);
        if (vaga_api_mestre_parada != NULL) xSemaphoreGive(vaga_api_mestre_parada);
    }
    if (vagas_api_mestre_consultas == NULL || vaga_api_mestre_acao == NULL ||
        vaga_api_mestre_parada == NULL || vaga_api_arquivos_sd == NULL)
        return ESP_ERR_NO_MEM;
    if (tarefa_api_mestre_parada == NULL) {
        tarefa_api_mestre_parada = xTaskCreateStatic(
            tarefa_responder_parada_mestre, "api_parada", sizeof(pilha_api_mestre_parada),
            NULL, 6, pilha_api_mestre_parada, &memoria_tarefa_api_mestre_parada);
        if (tarefa_api_mestre_parada == NULL) return ESP_ERR_NO_MEM;
    }

    httpd_config_t configuracao = HTTPD_DEFAULT_CONFIG();
    configuracao.server_port = PORTA_HTTP;
    configuracao.max_uri_handlers = 13;
    // Reserva descritores para as demais tarefas de rede do ESP.
    configuracao.max_open_sockets = 10;
    configuracao.lru_purge_enable = true;
    // Os manipuladores montam respostas de diagnóstico e OTA na pilha.
    configuracao.stack_size = 8192;
    esp_err_t erro = httpd_start(&servidor_http, &configuracao);
    if (erro != ESP_OK) {
        ESP_LOGE(TAG, "HTTP não iniciou na porta %u: %s",
                 (unsigned)PORTA_HTTP, esp_err_to_name(erro));
        return erro;
    }
    const httpd_uri_t rota_painel = { .uri = "/", .method = HTTP_GET, .handler = responder_painel };
    const httpd_uri_t rota_painel_direta = { .uri = "/painel", .method = HTTP_GET, .handler = responder_painel };
    const httpd_uri_t rota_logo = { .uri = "/assets/logo.png", .method = HTTP_GET, .handler = responder_logo };
    const httpd_uri_t rota_api = { .uri = "/api/telemetria", .method = HTTP_GET, .handler = responder_telemetria };
    const httpd_uri_t rota_diagnostico = { .uri = "/diagnostico", .method = HTTP_GET, .handler = responder_painel };
    const httpd_uri_t rota_api_diagnostico = { .uri = "/api/diagnostico", .method = HTTP_GET, .handler = responder_diagnostico_api };
    const httpd_uri_t rota_mestre = { .uri = "/mestre", .method = HTTP_GET, .handler = responder_painel };
    const httpd_uri_t rota_api_mestre = { .uri = "/api/mestre", .method = HTTP_GET, .handler = responder_mestre_api };
    const httpd_uri_t rota_api_mestre_acao = { .uri = "/api/mestre", .method = HTTP_POST, .handler = responder_mestre_api };
    const httpd_uri_t rota_arquivos_sd = { .uri = "/api/arquivos-mestre", .method = HTTP_POST, .handler = responder_arquivos_sd };
    const httpd_uri_t rota_clientes_wifi = { .uri = "/api/wifi/clientes", .method = HTTP_GET, .handler = responder_clientes_wifi };
    const httpd_uri_t rota_limite_wifi = { .uri = "/api/wifi/limite", .method = HTTP_POST, .handler = responder_limite_wifi };
    const httpd_uri_t rota_desconexao_wifi = { .uri = "/api/wifi/desconectar", .method = HTTP_POST, .handler = responder_desconexao_wifi };
    const httpd_handle_t servidor = servidor_http;
    erro = httpd_register_err_handler(servidor, HTTPD_404_NOT_FOUND,
                                      responder_redirecionamento_cativo);
    if (erro == ESP_OK) erro = httpd_register_uri_handler(servidor, &rota_painel);
    if (erro == ESP_OK) erro = httpd_register_uri_handler(servidor, &rota_painel_direta);
    if (erro == ESP_OK) erro = httpd_register_uri_handler(servidor, &rota_logo);
    if (erro == ESP_OK) erro = httpd_register_uri_handler(servidor, &rota_api);
    if (erro == ESP_OK) erro = httpd_register_uri_handler(servidor, &rota_diagnostico);
    if (erro == ESP_OK) erro = httpd_register_uri_handler(servidor, &rota_api_diagnostico);
    if (erro == ESP_OK) erro = httpd_register_uri_handler(servidor, &rota_mestre);
    if (erro == ESP_OK) erro = httpd_register_uri_handler(servidor, &rota_api_mestre);
    if (erro == ESP_OK) erro = httpd_register_uri_handler(servidor, &rota_api_mestre_acao);
    if (erro == ESP_OK) erro = httpd_register_uri_handler(servidor, &rota_arquivos_sd);
    if (erro == ESP_OK) erro = httpd_register_uri_handler(servidor, &rota_clientes_wifi);
    if (erro == ESP_OK) erro = httpd_register_uri_handler(servidor, &rota_limite_wifi);
    if (erro == ESP_OK) erro = httpd_register_uri_handler(servidor, &rota_desconexao_wifi);
    if (erro != ESP_OK) {
        if (httpd_stop(servidor) == ESP_OK) servidor_http = NULL;
        ESP_LOGE(TAG, "Não foi possível registrar todas as rotas HTTP: %s",
                 esp_err_to_name(erro));
        return erro;
    }
    atomic_store(&servidor_http_pronto, true);
    ESP_LOGI(TAG, "Painéis HTTP disponíveis em %s, %s e %s",
             URL_IP_PORTAL_ENTRADA, URL_IP_LOCAL_EQUIPE, URL_IP_LOCAL_BASE "/diagnostico");
    return ESP_OK;
}
