// Declara o gerenciamento da rede Wi-Fi do satélite da equipe.
#pragma once

#include <stdint.h>
#include "esp_err.h"
#include "protocolo_comandos.h"

#define WIFI_AP_CLIENTES_CAPACIDADE 10
typedef struct {
    uint8_t mac[6];
    uint16_t aid;
    uint32_t conectado_ms;
} cliente_wifi_ap_t;

typedef struct {
    uint16_t limite_sessao_minutos;
    uint8_t quantidade;
    cliente_wifi_ap_t clientes[WIFI_AP_CLIENTES_CAPACIDADE];
} situacao_clientes_wifi_t;

esp_err_t gerenciador_wifi_obter_clientes(situacao_clientes_wifi_t *saida);
esp_err_t gerenciador_wifi_definir_limite_sessao(uint16_t minutos);
esp_err_t gerenciador_wifi_salvar_perfil(const perfil_radio_satelite_t *perfil);
esp_err_t gerenciador_wifi_consultar_perfil(resposta_radio_satelite_t *dados);
esp_err_t gerenciador_wifi_desconectar_cliente(const uint8_t mac[6]);
esp_err_t gerenciador_wifi_obter_total_clientes(uint8_t *total);

typedef struct {
    unsigned clientes;
    uint8_t canal;
    uint8_t largura_mhz;
    int8_t potencia_quartos_dbm;
} situacao_radio_wifi_t;

esp_err_t gerenciador_wifi_iniciar(void);
void gerenciador_wifi_iniciar_portal(void);
situacao_radio_wifi_t gerenciador_wifi_obter_radio(void);
