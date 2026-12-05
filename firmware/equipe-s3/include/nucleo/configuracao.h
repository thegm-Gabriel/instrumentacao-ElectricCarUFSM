// Centraliza pinagem, rede e limites do satélite da equipe.
#pragma once

#include "driver/gpio.h"
#include "driver/uart.h"
#include "configuracao_enlace_uart.h"

#define WIFI_SSID "NEXUS-Equipe"
#ifndef WIFI_SENHA
#define WIFI_SENHA "telemetria2026"
#endif
#define WIFI_IP_AP_TEXTO "192.168.4.1"
#define URL_IP_LOCAL_BASE "http://" WIFI_IP_AP_TEXTO
#define URL_IP_LOCAL_EQUIPE URL_IP_LOCAL_BASE "/painel"
#define URL_IP_PORTAL_ENTRADA URL_IP_LOCAL_BASE "/"
#ifndef WIFI_CANAL
#define WIFI_CANAL 6
#endif
#ifndef WIFI_LARGURA_CANAL_MHZ
#define WIFI_LARGURA_CANAL_MHZ 20
#endif
#ifndef WIFI_POTENCIA_MAXIMA_DBM
#define WIFI_POTENCIA_MAXIMA_DBM 0
#endif
#define WIFI_MAXIMO_CLIENTES 5

#if WIFI_CANAL < 1 || WIFI_CANAL > 13
#error "WIFI_CANAL deve estar entre 1 e 13"
#endif
#define UART_TELEMETRIA UART_NUM_1
#define UART_BAUD_RATE ENLACE_UART_BAUD_RATE
// GPIOs do SuperMini Plus. A USB nativa usa GPIO18/19.
#define PINO_UART_TX GPIO_NUM_21
#define PINO_UART_RX GPIO_NUM_20
#define UART_TAMANHO_BUFFER_RX 8192
#define UART_TAMANHO_BUFFER_TX 2048
#define UART_TEMPO_LIMITE_TX_MS 20

#define PORTA_HTTP 80
#define HTTP_INTERVALO_NOVA_TENTATIVA_MS 5000u
#define HTTP_TENTATIVAS_INICIAIS_POS_OTA 3u
