// Mantém o ponto de acesso da Equipe, as sessões e o DNS do portal local.
#include "gerenciadores/gerenciador_wifi.h"

#include <stdbool.h>
#include <string.h>

#include "nucleo/configuracao.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "rede_wifi";

static portMUX_TYPE trava_clientes = portMUX_INITIALIZER_UNLOCKED;
static struct {
    uint8_t mac[6];
    uint16_t aid;
    int64_t entrada_us;
    bool expirando;
} sessoes[WIFI_AP_CLIENTES_CAPACIDADE];
static uint16_t limite_sessao_minutos;
static esp_ip4_addr_t ip_portal;
static const perfil_radio_satelite_t perfil_padrao = {
    .canal = WIFI_CANAL, .largura_mhz = WIFI_LARGURA_CANAL_MHZ,
    .potencia_quartos_dbm = WIFI_POTENCIA_MAXIMA_DBM * 4,
    .maximo_clientes = WIFI_MAXIMO_CLIENTES,
};
static perfil_radio_satelite_t perfil_partida;
static perfil_radio_satelite_t perfil_salvo;

static esp_err_t limites_de_canal(uint8_t *minimo, uint8_t *maximo)
{
    wifi_country_t pais = {0};
    const esp_err_t erro = esp_wifi_get_country(&pais);
    if (erro != ESP_OK) return erro;
    if (pais.schan == 0 || pais.nchan == 0) return ESP_ERR_INVALID_STATE;
    *minimo = pais.schan;
    *maximo = (uint8_t)(pais.schan + pais.nchan - 1);
    if (*maximo > 13) *maximo = 13;
    return ESP_OK;
}

static bool perfil_valido(const perfil_radio_satelite_t *perfil, uint8_t minimo, uint8_t maximo)
{
    return perfil->canal >= minimo && perfil->canal <= maximo &&
           (perfil->largura_mhz == 20 || perfil->largura_mhz == 40) &&
           (perfil->potencia_quartos_dbm == 0 ||
            (perfil->potencia_quartos_dbm >= 8 && perfil->potencia_quartos_dbm <= 80)) &&
           perfil->maximo_clientes >= 1 && perfil->maximo_clientes <= WIFI_MAXIMO_CLIENTES;
}

static perfil_radio_satelite_t carregar_perfil(uint8_t minimo, uint8_t maximo)
{
    perfil_radio_satelite_t perfil = {0};
    nvs_handle_t nvs;
    if (nvs_open("wifi_sessao", NVS_READONLY, &nvs) == ESP_OK) {
        size_t tamanho = sizeof(perfil);
        const esp_err_t erro = nvs_get_blob(nvs, "radio_v1", &perfil, &tamanho);
        nvs_close(nvs);
        if (erro == ESP_OK && tamanho == sizeof(perfil) && perfil_valido(&perfil, minimo, maximo))
            return perfil;
    }
    perfil = perfil_padrao;
    if (perfil.canal < minimo || perfil.canal > maximo) perfil.canal = minimo;
    return perfil;
}

esp_err_t gerenciador_wifi_salvar_perfil(const perfil_radio_satelite_t *perfil)
{
    uint8_t minimo, maximo;
    ESP_RETURN_ON_ERROR(limites_de_canal(&minimo, &maximo), TAG, "consultar canais");
    if (!perfil || !perfil_valido(perfil, minimo, maximo)) return ESP_ERR_INVALID_ARG;
    nvs_handle_t nvs;
    esp_err_t erro = nvs_open("wifi_sessao", NVS_READWRITE, &nvs);
    if (erro != ESP_OK) return erro;
    erro = nvs_set_blob(nvs, "radio_v1", perfil, sizeof(*perfil));
    if (erro == ESP_OK) erro = nvs_commit(nvs);
    nvs_close(nvs);
    if (erro == ESP_OK) {
        portENTER_CRITICAL(&trava_clientes);
        perfil_salvo = *perfil;
        portEXIT_CRITICAL(&trava_clientes);
    }
    return erro;
}

esp_err_t gerenciador_wifi_consultar_perfil(resposta_radio_satelite_t *dados)
{
    if (!dados) return ESP_ERR_INVALID_ARG;
    uint8_t minimo, maximo, canal;
    wifi_second_chan_t secundario;
    wifi_bandwidth_t largura;
    int8_t potencia;
    ESP_RETURN_ON_ERROR(limites_de_canal(&minimo, &maximo), TAG, "consultar canais");
    ESP_RETURN_ON_ERROR(esp_wifi_get_channel(&canal, &secundario), TAG, "consultar canal");
    ESP_RETURN_ON_ERROR(esp_wifi_get_bandwidth(WIFI_IF_AP, &largura), TAG, "consultar largura");
    ESP_RETURN_ON_ERROR(esp_wifi_get_max_tx_power(&potencia), TAG, "consultar potência");
    portENTER_CRITICAL(&trava_clientes);
    const perfil_radio_satelite_t salvo = perfil_salvo;
    portEXIT_CRITICAL(&trava_clientes);
    *dados = (resposta_radio_satelite_t){
        .salvo = salvo,
        .ativo = {canal, largura == WIFI_BW_HT40 ? 40 : 20,
                  potencia > 0 ? (uint8_t)potencia : 0, perfil_partida.maximo_clientes},
        .canal_minimo = minimo, .canal_maximo = maximo,
        .capacidade_clientes = WIFI_MAXIMO_CLIENTES,
        .reinicio_pendente = memcmp(&salvo, &perfil_partida, sizeof(salvo)) != 0,
    };
    return ESP_OK;
}

static void registrar_entrada(const uint8_t mac[6], uint16_t aid)
{
    portENTER_CRITICAL(&trava_clientes);
    unsigned indice = WIFI_AP_CLIENTES_CAPACIDADE;
    for (unsigned i = 0; i < WIFI_AP_CLIENTES_CAPACIDADE; ++i) {
        if (sessoes[i].aid == aid && memcmp(sessoes[i].mac, mac, 6) == 0) { indice = i; break; }
        if (indice == WIFI_AP_CLIENTES_CAPACIDADE && sessoes[i].aid == 0) indice = i;
    }
    if (indice < WIFI_AP_CLIENTES_CAPACIDADE) {
        memcpy(sessoes[indice].mac, mac, 6);
        sessoes[indice].aid = aid;
        sessoes[indice].entrada_us = esp_timer_get_time();
        sessoes[indice].expirando = false;
    }
    portEXIT_CRITICAL(&trava_clientes);
}

static void registrar_saida(const uint8_t mac[6], uint16_t aid)
{
    portENTER_CRITICAL(&trava_clientes);
    for (unsigned i = 0; i < WIFI_AP_CLIENTES_CAPACIDADE; ++i) {
        if (sessoes[i].aid == aid && memcmp(sessoes[i].mac, mac, 6) == 0) {
            sessoes[i].aid = 0;
            break;
        }
    }
    portEXIT_CRITICAL(&trava_clientes);
}

static void monitorar_sessoes(void *argumento)
{
    (void)argumento;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        const int64_t agora = esp_timer_get_time();
        uint16_t expulsar[WIFI_AP_CLIENTES_CAPACIDADE];
        unsigned quantidade = 0;
        portENTER_CRITICAL(&trava_clientes);
        const uint16_t limite = limite_sessao_minutos;
        if (limite != 0) for (unsigned i = 0; i < WIFI_AP_CLIENTES_CAPACIDADE; ++i) {
            if (sessoes[i].aid && !sessoes[i].expirando &&
                agora - sessoes[i].entrada_us >= (int64_t)limite * 60000000LL) {
                sessoes[i].expirando = true;
                expulsar[quantidade++] = sessoes[i].aid;
            }
        }
        portEXIT_CRITICAL(&trava_clientes);
        for (unsigned i = 0; i < quantidade; ++i) {
            const esp_err_t erro = esp_wifi_deauth_sta(expulsar[i]);
            ESP_LOGW(TAG, "Limite de sessão: AID=%u, %u min, resultado=%s",
                     (unsigned)expulsar[i], (unsigned)limite, esp_err_to_name(erro));
            if (erro != ESP_OK) {
                portENTER_CRITICAL(&trava_clientes);
                for (unsigned j = 0; j < WIFI_AP_CLIENTES_CAPACIDADE; ++j)
                    if (sessoes[j].aid == expulsar[i]) sessoes[j].expirando = false;
                portEXIT_CRITICAL(&trava_clientes);
            }
        }
    }
}

esp_err_t gerenciador_wifi_obter_total_clientes(uint8_t *total)
{
    if (total == NULL) return ESP_ERR_INVALID_ARG;
    wifi_sta_list_t estacoes = {0};
    const esp_err_t erro = esp_wifi_ap_get_sta_list(&estacoes);
    if (erro == ESP_OK) *total = (uint8_t)estacoes.num;
    return erro;
}

esp_err_t gerenciador_wifi_obter_clientes(situacao_clientes_wifi_t *saida)
{
    if (!saida) return ESP_ERR_INVALID_ARG;
    memset(saida, 0, sizeof(*saida));
    wifi_sta_list_t lista = {0};
    const esp_err_t erro = esp_wifi_ap_get_sta_list(&lista);
    if (erro != ESP_OK) return erro;
    const int64_t agora = esp_timer_get_time();
    portENTER_CRITICAL(&trava_clientes);
    saida->limite_sessao_minutos = limite_sessao_minutos;
    for (int i = 0; i < lista.num && saida->quantidade < WIFI_AP_CLIENTES_CAPACIDADE; ++i) {
        cliente_wifi_ap_t *cliente = &saida->clientes[saida->quantidade++];
        memcpy(cliente->mac, lista.sta[i].mac, 6);
        for (unsigned j = 0; j < WIFI_AP_CLIENTES_CAPACIDADE; ++j) {
            if (sessoes[j].aid && memcmp(sessoes[j].mac, cliente->mac, 6) == 0) {
                cliente->aid = sessoes[j].aid;
                cliente->conectado_ms = (uint32_t)((agora - sessoes[j].entrada_us) / 1000);
                break;
            }
        }
    }
    portEXIT_CRITICAL(&trava_clientes);
    return ESP_OK;
}

esp_err_t gerenciador_wifi_definir_limite_sessao(uint16_t minutos)
{
    if (minutos > 1440) return ESP_ERR_INVALID_ARG;
    nvs_handle_t nvs;
    esp_err_t erro = nvs_open("wifi_sessao", NVS_READWRITE, &nvs);
    if (erro != ESP_OK) return erro;
    erro = nvs_set_u16(nvs, "limite_min", minutos);
    if (erro == ESP_OK) erro = nvs_commit(nvs);
    nvs_close(nvs);
    if (erro == ESP_OK) {
        portENTER_CRITICAL(&trava_clientes);
        limite_sessao_minutos = minutos;
        portEXIT_CRITICAL(&trava_clientes);
        ESP_LOGI(TAG, "Limite de sessão Wi-Fi: %u min", (unsigned)minutos);
    }
    return erro;
}

esp_err_t gerenciador_wifi_desconectar_cliente(const uint8_t mac[6])
{
    if (!mac) return ESP_ERR_INVALID_ARG;
    uint16_t aid = 0;
    esp_err_t erro = esp_wifi_ap_get_sta_aid(mac, &aid);
    if (erro != ESP_OK) return erro;
    erro = esp_wifi_deauth_sta(aid);
    ESP_LOGW(TAG, "Desconexão manual: cliente " MACSTR " AID=%u resultado=%s",
             MAC2STR(mac), (unsigned)aid, esp_err_to_name(erro));
    return erro;
}

static esp_err_t iniciar_monitoramento_clientes(void)
{
    nvs_handle_t nvs_sessao;
    if (nvs_open("wifi_sessao", NVS_READONLY, &nvs_sessao) == ESP_OK) {
        uint16_t salvo;
        if (nvs_get_u16(nvs_sessao, "limite_min", &salvo) == ESP_OK && salvo <= 1440)
            limite_sessao_minutos = salvo;
        nvs_close(nvs_sessao);
    }
    if (xTaskCreate(monitorar_sessoes, "wifi_sessoes", 3072, NULL, 4, NULL) != pdPASS)
        return ESP_ERR_NO_MEM;
    return ESP_OK;
}

situacao_radio_wifi_t gerenciador_wifi_obter_radio(void)
{
    situacao_radio_wifi_t radio = {0};
    uint8_t clientes = 0;
    wifi_second_chan_t canal_secundario = WIFI_SECOND_CHAN_NONE;
    wifi_bandwidth_t largura = WIFI_BW_HT20;
    (void)gerenciador_wifi_obter_total_clientes(&clientes);
    (void)esp_wifi_get_channel(&radio.canal, &canal_secundario);
    (void)esp_wifi_get_bandwidth(WIFI_IF_AP, &largura);
    (void)esp_wifi_get_max_tx_power(&radio.potencia_quartos_dbm);
    radio.clientes = clientes;
    radio.largura_mhz = largura == WIFI_BW_HT40 ? 40u : 20u;
    return radio;
}

_Static_assert(sizeof(WIFI_SSID) - 1 <= 32, "SSID do SoftAP muito longo");
_Static_assert(sizeof(WIFI_SENHA) - 1 >= 8 &&
               sizeof(WIFI_SENHA) - 1 <= 63, "Senha WPA2 inválida");

static void ao_evento_wifi(void *argumento, esp_event_base_t base,
                            int32_t id, void *dados)
{
    (void)argumento;
    (void)base;
    if (id == WIFI_EVENT_AP_START) {
        ESP_LOGI(TAG, "SoftAP iniciado");
    } else if (id == WIFI_EVENT_AP_STOP) {
        ESP_LOGW(TAG, "SoftAP parou");
    } else if (id == WIFI_EVENT_AP_STACONNECTED) {
        const wifi_event_ap_staconnected_t *cliente = dados;
        registrar_entrada(cliente->mac, cliente->aid);
        ESP_LOGI(TAG, "Cliente " MACSTR " associado, AID=%u",
                 MAC2STR(cliente->mac), (unsigned)cliente->aid);
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        const wifi_event_ap_stadisconnected_t *cliente = dados;
        registrar_saida(cliente->mac, cliente->aid);
        ESP_LOGI(TAG, "Cliente " MACSTR " saiu, AID=%u motivo=%u",
                 MAC2STR(cliente->mac), (unsigned)cliente->aid,
                 (unsigned)cliente->reason);
    }
}

static void ao_ip_cliente(void *argumento, esp_event_base_t base,
                          int32_t id, void *dados)
{
    (void)argumento;
    (void)base;
    (void)id;
    const ip_event_ap_staipassigned_t *cliente = dados;
    ESP_LOGI(TAG, "DHCP entregou IP " IPSTR, IP2STR(&cliente->ip));
}

static void responder_dns_portal(void *argumento)
{
    const int soquete = (int)(intptr_t)argumento;
    uint8_t resposta_ipv4[] = {
        0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 0, 0, 4, 0, 0, 0, 0,
    };
    memcpy(resposta_ipv4 + 12, &ip_portal.addr, sizeof(ip_portal.addr));
    for (;;) {
        uint8_t pacote[512];
        struct sockaddr_in cliente;
        socklen_t tamanho_cliente = sizeof(cliente);
        const int recebido = recvfrom(soquete, pacote, sizeof(pacote), 0,
                                      (struct sockaddr *)&cliente, &tamanho_cliente);
        if (recebido < 0) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        // Consulta padrão com uma pergunta e nome sem compressão.
        if (recebido < 17 || recebido >= (int)sizeof(pacote) ||
            (pacote[2] & 0xF8u) != 0 || pacote[4] != 0 || pacote[5] != 1) continue;
        int fim_nome = 12;
        while (fim_nome < recebido && pacote[fim_nome] != 0) {
            const uint8_t tamanho_rotulo = pacote[fim_nome];
            if (tamanho_rotulo > 63) break;
            fim_nome += 1 + tamanho_rotulo;
        }
        if (fim_nome >= 267 || fim_nome + 5 > recebido || pacote[fim_nome] != 0)
            continue;
        const uint8_t *tipo_classe = &pacote[fim_nome + 1];
        const bool ipv4 = tipo_classe[0] == 0 && tipo_classe[1] == 1 &&
                          tipo_classe[2] == 0 && tipo_classe[3] == 1;
        size_t tamanho_resposta = fim_nome + 5;
        pacote[2] = (uint8_t)(0x84u | (pacote[2] & 1u));
        pacote[3] = 0;
        memset(&pacote[6], 0, 6);
        if (ipv4) {
            pacote[7] = 1;
            memcpy(&pacote[tamanho_resposta], resposta_ipv4, sizeof(resposta_ipv4));
            tamanho_resposta += sizeof(resposta_ipv4);
        }
        (void)sendto(soquete, pacote, tamanho_resposta, 0,
                     (struct sockaddr *)&cliente, tamanho_cliente);
    }
}

void gerenciador_wifi_iniciar_portal(void)
{
    const int soquete = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (soquete >= 0) {
        const struct sockaddr_in local = {
            .sin_family = AF_INET, .sin_port = htons(53),
            .sin_addr.s_addr = ip_portal.addr,
        };
        if (bind(soquete, (const struct sockaddr *)&local, sizeof(local)) == 0 &&
            xTaskCreate(responder_dns_portal, "dns_equipe", 3072,
                        (void *)(intptr_t)soquete, 4, NULL) == pdPASS) {
            ESP_LOGI(TAG, "Portal automático disponível em " IPSTR, IP2STR(&ip_portal));
            return;
        }
        close(soquete);
    }
    ESP_LOGW(TAG, "DNS do portal indisponível. Acesse %s", URL_IP_PORTAL_ENTRADA);
}

static void configurar_dns_do_dhcp(esp_netif_t *interface_ap)
{
    // O ESP-IDF inicia o DHCP na subida do AP. Aplique a opção antes do rádio.
    esp_netif_dns_info_t dns = {
        .ip.type = ESP_IPADDR_TYPE_V4, .ip.u_addr.ip4 = ip_portal,
    };
    esp_err_t erro = esp_netif_set_dns_info(interface_ap, ESP_NETIF_DNS_MAIN, &dns);
    if (erro == ESP_OK) {
        uint8_t oferecer_dns = 1;
        erro = esp_netif_dhcps_option(interface_ap, ESP_NETIF_OP_SET,
                                      ESP_NETIF_DOMAIN_NAME_SERVER,
                                      &oferecer_dns, sizeof(oferecer_dns));
    }
    if (erro != ESP_OK)
        ESP_LOGW(TAG, "DNS do portal não configurado no DHCP: %s", esp_err_to_name(erro));
}

esp_err_t gerenciador_wifi_iniciar(void)
{
    esp_err_t erro = nvs_flash_init();
    if (erro == ESP_ERR_NVS_NO_FREE_PAGES || erro == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "limpar NVS incompatível");
        erro = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(erro, TAG, "inicializar NVS");
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "inicializar rede");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop");

    esp_netif_t *interface_ap = esp_netif_create_default_wifi_ap();
    if (interface_ap == NULL) return ESP_FAIL;
    esp_netif_ip_info_t ip;
    ESP_RETURN_ON_ERROR(esp_netif_get_ip_info(interface_ap, &ip),
                        TAG, "consultar IP do SoftAP");
    ip_portal = ip.ip;
    configurar_dns_do_dhcp(interface_ap);

    wifi_init_config_t inicializacao = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&inicializacao), TAG, "inicializar rádio");
    // O perfil do projeto já é persistido em wifi_sessao. Use-o como fonte
    // para configurar o AP a cada partida.
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "configurar armazenamento Wi-Fi");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, ao_evento_wifi, NULL, NULL),
        TAG, "registrar eventos Wi-Fi");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_AP_STAIPASSIGNED, ao_ip_cliente, NULL, NULL),
        TAG, "registrar eventos DHCP");

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_AP), TAG, "modo SoftAP");
    uint8_t canal_minimo, canal_maximo;
    ESP_RETURN_ON_ERROR(limites_de_canal(&canal_minimo, &canal_maximo), TAG, "consultar canais de partida");
    perfil_partida = carregar_perfil(canal_minimo, canal_maximo);
    perfil_salvo = perfil_partida;
    wifi_config_t configuracao = {0};
    memcpy(configuracao.ap.ssid, WIFI_SSID, sizeof(WIFI_SSID) - 1);
    memcpy(configuracao.ap.password, WIFI_SENHA, sizeof(WIFI_SENHA) - 1);
    configuracao.ap.ssid_len = sizeof(WIFI_SSID) - 1;
    configuracao.ap.channel = perfil_partida.canal;
    configuracao.ap.max_connection = perfil_partida.maximo_clientes;
    configuracao.ap.authmode = WIFI_AUTH_WPA2_PSK;

    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &configuracao),
                        TAG, "configurar SoftAP");
    if (esp_wifi_set_bandwidth(WIFI_IF_AP, perfil_partida.largura_mhz == 40
            ? WIFI_BW_HT40 : WIFI_BW_HT20) != ESP_OK)
        ESP_LOGW(TAG, "Não foi possível aplicar a largura solicitada");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "iniciar SoftAP");
    if (perfil_partida.potencia_quartos_dbm != 0 &&
        esp_wifi_set_max_tx_power((int8_t)perfil_partida.potencia_quartos_dbm) != ESP_OK)
        ESP_LOGW(TAG, "Não foi possível aplicar a potência solicitada");
    ESP_RETURN_ON_ERROR(iniciar_monitoramento_clientes(), TAG, "monitorar sessões Wi-Fi");
    ESP_LOGI(TAG, "Rede '%s' pronta em " IPSTR " (canal=%u, clientes=%u)",
             WIFI_SSID, IP2STR(&ip.ip), (unsigned)perfil_partida.canal,
             (unsigned)perfil_partida.maximo_clientes);
    return ESP_OK;
}
