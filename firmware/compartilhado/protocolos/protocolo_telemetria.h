// Define o formato, CRC e validações dos pacotes de telemetria.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define TELEMETRIA_INICIO_1 0xAAu
#define TELEMETRIA_INICIO_2 0x55u
#define TELEMETRIA_INICIO_CONFIRMACAO_2 0x56u
#define TELEMETRIA_VERSAO_PROTOCOLO 5u
#define TELEMETRIA_TIPO_DADOS 1u
#define TELEMETRIA_TIPO_CONFIRMACAO 2u
#define TELEMETRIA_TAMANHO_CARGA_DADOS 115u
#define TAMANHO_PACOTE_TELEMETRIA 122u
#define TAMANHO_CONFIRMACAO_TELEMETRIA 20u

#define CAPACIDADE_SATELITE_PAINEL_WEB (1u << 0)
#define CAPACIDADE_SATELITE_PORTAL_CATIVO (1u << 1)
#define CAPACIDADE_SATELITE_METRICAS_LINK (1u << 2)
#define CAPACIDADE_SATELITE_COMANDOS (1u << 3)
#define CAPACIDADE_SATELITE_OTA_UART (1u << 4)
#define CAPACIDADE_SATELITE_OTA_BLOCO_4096 (1u << 5)
#define CAPACIDADE_SATELITE_OTA_ESTADO_BOOT (1u << 6)
// Estado dinâmico dentro do campo de capacidades, válido se o bit acima estiver presente.
#define ESTADO_SATELITE_OTA_EM_OBSERVACAO (1u << 7)
#define CAPACIDADE_SATELITE_TELEMETRIA_SOC (1u << 8)
#define CAPACIDADE_SATELITE_POTENCIA_FRACIONARIA (1u << 9)
// A confirmação UART anuncia o progresso da etapa pós-OTA sem mudar o quadro.
#define CAPACIDADE_SATELITE_OTA_PROGRESSO (1u << 10)
#define ESTADO_SATELITE_OTA_VALIDANDO (1u << 11)
#define SATELITE_OTA_PROGRESSO_DESLOCAMENTO 16u
#define SATELITE_OTA_PROGRESSO_MASCARA 0x7fu

#define TELEMETRIA_MPU_ATIVO (1u << 0)
#define TELEMETRIA_MPU_CALIBRADO (1u << 1)
#define TELEMETRIA_MPU_EIXO_COMPATIVEL (1u << 2)
#define TELEMETRIA_MPU_SENTIDO_DESLOCAMENTO 3u
#define TELEMETRIA_MPU_SENTIDO_MASCARA (3u << TELEMETRIA_MPU_SENTIDO_DESLOCAMENTO)
#define TELEMETRIA_MPU_SENTIDO_NEUTRO 0u
#define TELEMETRIA_MPU_SENTIDO_FRENTE 1u
#define TELEMETRIA_MPU_SENTIDO_TRAS 2u
#define TELEMETRIA_MPU_EIXO_DESLOCAMENTO 5u
#define TELEMETRIA_MPU_EIXO_MASCARA (3u << TELEMETRIA_MPU_EIXO_DESLOCAMENTO)
/* Bit livre do byte de estado: zero elétrico é válido quando este bit está ativo. */
#define TELEMETRIA_ELETRICA_VALIDA (1u << 7)
#define TELEMETRIA_INA_PRESENTE (1u << 0)
#define TELEMETRIA_INA_ENERGIA_VALIDA (1u << 1)
#define TELEMETRIA_INA_CARGA_VALIDA (1u << 2)
#define TELEMETRIA_SOC_ESTIMADO (1u << 3)
#define TELEMETRIA_ESTADO_INA_MASCARA 0x0Fu
/* O bit alto distingue estimativa real disponível, inclusive 0 km, dos quadros antigos. */
#define TELEMETRIA_AUTONOMIA_REAL_VALIDA 0x8000u
#define TELEMETRIA_AUTONOMIA_DISTANCIA_MASCARA 0x7FFFu

typedef enum {
    SATELITE_TELEMETRIA_DESCONHECIDO = 0,
    SATELITE_TELEMETRIA_EQUIPE = 1,
    SATELITE_TELEMETRIA_VISITANTES = 2,
} tipo_satelite_telemetria_t;

/*
 * Formato binario comum aos tres firmwares. Campos inteiros usam little-endian,
 * que e a ordem nativa dos ESP32. Alteracoes incompativeis exigem nova versao.
 */
typedef struct __attribute__((packed)) {
    uint8_t inicio_1;
    uint8_t inicio_2;
    uint8_t versao;
    uint8_t tipo;
    uint8_t tamanho_carga;
    uint16_t sequencia;
    uint32_t tempo_mestre_ms;
    uint16_t tensao_adc_bruta;
    int16_t aceleracao_x;
    int16_t aceleracao_y;
    int16_t aceleracao_z;
    int16_t giroscopio_x;
    int16_t giroscopio_y;
    int16_t giroscopio_z;
    uint8_t marcha; /* bits 0..6: marcha; bit 7: origem simulada */
    uint16_t velocidade_centesimos_kmh;
    int16_t aceleracao_milesimos_ms2;
    uint16_t acelerador_decimos_percentual;
    uint16_t freio_decimos_percentual;
    uint16_t tensao_pacote_mv;
    int16_t corrente_centesimos_a;
    uint16_t carga_decimos_percentual;
    uint16_t tensoes_celulas_mv[4];
    int32_t latitude_micrograus;
    int32_t longitude_micrograus;
    uint16_t rumo_decimos_grau;
    uint16_t distancias_cm[8];
    int16_t potencia_w;
    uint16_t autonomia_decimos_km; /* No modo real, bit 15 indica estimativa disponível. */
    uint32_t percurso_metros;
    uint32_t odometro_metros;
    int16_t aceleracao_x_milesimos_g;
    int16_t aceleracao_y_milesimos_g;
    int16_t aceleracao_z_milesimos_g;
    int16_t giroscopio_x_centesimos_graus_s;
    int16_t giroscopio_y_centesimos_graus_s;
    int16_t giroscopio_z_centesimos_graus_s;
    int16_t aceleracao_longitudinal_milesimos_g;
    int16_t temperatura_mpu_centesimos_c;
    uint8_t estado_mpu; /* bits 0..6: MPU; bit 7: medição elétrica válida */
    int32_t ina_shunt_microvolts;
    int16_t ina_temperatura_centesimos_c;
    uint32_t ina_energia_mwh;
    int32_t ina_carga_mah;
    uint16_t ina_diagnostico;
    uint8_t estado_ina; /* bits 0..3: INA/SOC; bits 4..7: fração assinada de potência em 1/16 W */
    uint16_t crc16;
} pacote_telemetria_t;

static inline float protocolo_telemetria_potencia_w(const pacote_telemetria_t *pacote)
{
    const int fracao = pacote->estado_ina >> 4;
    return pacote->potencia_w + (fracao < 8 ? fracao : fracao - 16) / 16.0f;
}

/* Preserva watts inteiros para leitores v5 anteriores. A fração legada era zero. */
static inline void protocolo_telemetria_definir_potencia(pacote_telemetria_t *pacote,
                                                         int32_t potencia_em_16_avos)
{
    int32_t watts = potencia_em_16_avos / 16;
    int fracao = (int)(potencia_em_16_avos % 16);
    if (fracao >= 8) { ++watts; fracao -= 16; }
    else if (fracao < -8) { --watts; fracao += 16; }
    pacote->potencia_w = (int16_t)watts;
    pacote->estado_ina = (uint8_t)((pacote->estado_ina & TELEMETRIA_ESTADO_INA_MASCARA) |
                                  (((unsigned)fracao & 0x0Fu) << 4));
}

/* Resposta curta do satelite para medir o tempo de ida e volta. */
typedef struct __attribute__((packed)) {
    uint8_t inicio_1;
    uint8_t inicio_2;
    uint8_t versao;
    uint8_t tipo;
    uint16_t sequencia;
    uint32_t tempo_mestre_ms;
    uint8_t tipo_satelite;
    uint8_t versao_maior;
    uint8_t versao_menor;
    uint8_t versao_correcao;
    uint32_t capacidades;
    uint16_t crc16;
} confirmacao_telemetria_t;

typedef enum {
    SEQUENCIA_TELEMETRIA_INICIAL,
    SEQUENCIA_TELEMETRIA_CONTINUA,
    SEQUENCIA_TELEMETRIA_COM_PERDA,
    SEQUENCIA_TELEMETRIA_DUPLICADA,
    SEQUENCIA_TELEMETRIA_FORA_DE_ORDEM,
} resultado_sequencia_telemetria_t;

#ifdef __cplusplus
static_assert(sizeof(pacote_telemetria_t) == TAMANHO_PACOTE_TELEMETRIA,
              "O pacote de telemetria v5 deve ter 122 bytes");
static_assert(sizeof(confirmacao_telemetria_t) == TAMANHO_CONFIRMACAO_TELEMETRIA,
              "A confirmacao de telemetria deve ter 20 bytes");
#else
_Static_assert(sizeof(pacote_telemetria_t) == TAMANHO_PACOTE_TELEMETRIA,
               "O pacote de telemetria v5 deve ter 122 bytes");
_Static_assert(sizeof(confirmacao_telemetria_t) == TAMANHO_CONFIRMACAO_TELEMETRIA,
               "A confirmacao de telemetria deve ter 20 bytes");
#endif

/* CRC-16/CCITT-FALSE: polinomio 0x1021, valor inicial 0xFFFF. */
static inline uint16_t protocolo_telemetria_calcular_crc16(
    const pacote_telemetria_t *pacote)
{
    if (pacote == NULL) return 0;

    const uint8_t *bytes = (const uint8_t *)pacote;
    uint16_t crc = 0xFFFFu;
    for (size_t indice = 0; indice < sizeof(*pacote) - sizeof(pacote->crc16); ++indice) {
        crc ^= (uint16_t)bytes[indice] << 8;
        for (uint8_t bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000u) != 0u ? (uint16_t)((crc << 1) ^ 0x1021u)
                                        : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static inline uint16_t protocolo_telemetria_calcular_crc_confirmacao(
    const confirmacao_telemetria_t *confirmacao)
{
    if (confirmacao == NULL) return 0;
    const uint8_t *bytes = (const uint8_t *)confirmacao;
    uint16_t crc = 0xFFFFu;
    for (size_t indice = 0;
         indice < sizeof(*confirmacao) - sizeof(confirmacao->crc16); ++indice) {
        crc ^= (uint16_t)bytes[indice] << 8;
        for (uint8_t bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000u) != 0u ? (uint16_t)((crc << 1) ^ 0x1021u)
                                        : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

static inline confirmacao_telemetria_t protocolo_telemetria_montar_confirmacao(
    const pacote_telemetria_t *pacote, uint8_t tipo_satelite,
    uint32_t capacidades, const char *versao_firmware)
{
    confirmacao_telemetria_t confirmacao;
    confirmacao.inicio_1 = TELEMETRIA_INICIO_1;
    confirmacao.inicio_2 = TELEMETRIA_INICIO_CONFIRMACAO_2;
    confirmacao.versao = TELEMETRIA_VERSAO_PROTOCOLO;
    confirmacao.tipo = TELEMETRIA_TIPO_CONFIRMACAO;
    confirmacao.sequencia = pacote->sequencia;
    confirmacao.tempo_mestre_ms = pacote->tempo_mestre_ms;
    confirmacao.tipo_satelite = tipo_satelite;
    confirmacao.versao_maior = 0;
    confirmacao.versao_menor = 0;
    confirmacao.versao_correcao = 0;
    confirmacao.capacidades = capacidades;

    unsigned maior = 0, menor = 0, correcao = 0;
    if (versao_firmware != NULL &&
        sscanf(versao_firmware, "%u.%u.%u", &maior, &menor, &correcao) == 3 &&
        maior <= UINT8_MAX && menor <= UINT8_MAX && correcao <= UINT8_MAX) {
        confirmacao.versao_maior = (uint8_t)maior;
        confirmacao.versao_menor = (uint8_t)menor;
        confirmacao.versao_correcao = (uint8_t)correcao;
    }
    confirmacao.crc16 = protocolo_telemetria_calcular_crc_confirmacao(&confirmacao);
    return confirmacao;
}

static inline int protocolo_telemetria_confirmacao_valida(
    const confirmacao_telemetria_t *confirmacao)
{
    return confirmacao != NULL && confirmacao->inicio_1 == TELEMETRIA_INICIO_1 &&
           confirmacao->inicio_2 == TELEMETRIA_INICIO_CONFIRMACAO_2 &&
           confirmacao->versao == TELEMETRIA_VERSAO_PROTOCOLO &&
           confirmacao->tipo == TELEMETRIA_TIPO_CONFIRMACAO &&
           confirmacao->tipo_satelite >= SATELITE_TELEMETRIA_EQUIPE &&
           confirmacao->tipo_satelite <= SATELITE_TELEMETRIA_VISITANTES &&
           protocolo_telemetria_calcular_crc_confirmacao(confirmacao) ==
               confirmacao->crc16;
}

static inline resultado_sequencia_telemetria_t
protocolo_telemetria_classificar_sequencia(int possui_anterior, uint16_t anterior,
                                           uint16_t atual, uint16_t *perdidos)
{
    if (perdidos != NULL) *perdidos = 0;
    if (!possui_anterior) return SEQUENCIA_TELEMETRIA_INICIAL;
    const uint16_t diferenca = (uint16_t)(atual - anterior);
    if (diferenca == 0u) return SEQUENCIA_TELEMETRIA_DUPLICADA;
    if (diferenca >= 0x8000u) return SEQUENCIA_TELEMETRIA_FORA_DE_ORDEM;
    if (diferenca == 1u) return SEQUENCIA_TELEMETRIA_CONTINUA;
    if (perdidos != NULL) *perdidos = (uint16_t)(diferenca - 1u);
    return SEQUENCIA_TELEMETRIA_COM_PERDA;
}

static inline int protocolo_telemetria_cabecalho_valido(
    const pacote_telemetria_t *pacote)
{
    return pacote != NULL && pacote->inicio_1 == TELEMETRIA_INICIO_1 &&
           pacote->inicio_2 == TELEMETRIA_INICIO_2 &&
           pacote->versao == TELEMETRIA_VERSAO_PROTOCOLO &&
           pacote->tipo == TELEMETRIA_TIPO_DADOS &&
           pacote->tamanho_carga == TELEMETRIA_TAMANHO_CARGA_DADOS;
}

static inline int protocolo_telemetria_pacote_valido(
    const pacote_telemetria_t *pacote)
{
    return protocolo_telemetria_cabecalho_valido(pacote) &&
           protocolo_telemetria_calcular_crc16(pacote) == pacote->crc16;
}

static inline int protocolo_telemetria_conteudo_valido(
    const pacote_telemetria_t *pacote)
{
    if (pacote == NULL) return 0;
    const uint8_t marcha = pacote->marcha & 0x7Fu;
    const uint8_t sentido_mpu =
        (pacote->estado_mpu & TELEMETRIA_MPU_SENTIDO_MASCARA) >>
        TELEMETRIA_MPU_SENTIDO_DESLOCAMENTO;
    const uint8_t eixo_mpu =
        (pacote->estado_mpu & TELEMETRIA_MPU_EIXO_MASCARA) >>
        TELEMETRIA_MPU_EIXO_DESLOCAMENTO;
    return pacote->tensao_adc_bruta <= 4095u && marcha <= 3u &&
           pacote->velocidade_centesimos_kmh <= 25000u &&
           pacote->acelerador_decimos_percentual <= 1000u &&
           pacote->freio_decimos_percentual <= 1000u &&
           pacote->carga_decimos_percentual <= 1000u &&
           pacote->rumo_decimos_grau <= 3600u &&
           pacote->latitude_micrograus >= -90000000 &&
           pacote->latitude_micrograus <= 90000000 &&
           pacote->longitude_micrograus >= -180000000 &&
           pacote->longitude_micrograus <= 180000000 &&
           ((pacote->estado_ina & (uint8_t)~TELEMETRIA_ESTADO_INA_MASCARA) == 0u ||
            (pacote->estado_mpu & TELEMETRIA_ELETRICA_VALIDA) != 0u) &&
           ((pacote->estado_ina & TELEMETRIA_INA_PRESENTE) == 0u ||
            (pacote->estado_mpu & TELEMETRIA_ELETRICA_VALIDA) != 0u) &&
           ((pacote->estado_ina & TELEMETRIA_INA_PRESENTE) != 0u ||
            (pacote->estado_ina & (TELEMETRIA_INA_ENERGIA_VALIDA | TELEMETRIA_INA_CARGA_VALIDA)) == 0u) &&
           ((pacote->estado_ina & TELEMETRIA_INA_PRESENTE) == 0u ||
            (pacote->ina_shunt_microvolts >= -163840 &&
             pacote->ina_shunt_microvolts <= 163840 &&
             pacote->ina_temperatura_centesimos_c >= -4000 &&
             pacote->ina_temperatura_centesimos_c <= 12500)) &&
           eixo_mpu <= 2u &&
           sentido_mpu <= TELEMETRIA_MPU_SENTIDO_TRAS &&
           pacote->temperatura_mpu_centesimos_c >= -4000 &&
           pacote->temperatura_mpu_centesimos_c <= 8500;
}
