// Define quadros, códigos e validações do protocolo de comandos.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "protocolo_crc32.h"
#include "controle_remoto.h"
#include "ajustes_desenvolvedor.h"

#define COMANDO_INICIO_1 0xC7u
#define COMANDO_INICIO_2 0x7Cu
#define COMANDO_VERSAO_PROTOCOLO 1u
#define COMANDO_TAMANHO_MAXIMO_CARGA 128u
#define COMANDO_FORMATO_OTA_DETALHADO 2u
#define COMANDO_OTA_MESTRE_VALIDANDO 10u
#define COMANDO_OTA_MESTRE_EM_OBSERVACAO 11u
#define COMANDO_OTA_MESTRE_VALIDADO 12u
#define COMANDO_OTA_MESTRE_VALIDACAO_FALHOU 13u
#define COMANDO_OTA_MESTRE_REVERTIDO 14u
#define COMANDO_OTA_MESTRE_REDE_INDISPONIVEL 15u

#define CAPACIDADE_COMANDO_PING (1u << 0)
#define CAPACIDADE_COMANDO_VERSAO (1u << 1)
#define CAPACIDADE_COMANDO_SAUDE (1u << 2)
#define CAPACIDADE_COMANDO_TELEMETRIA (1u << 3)
#define CAPACIDADE_COMANDO_UART (1u << 4)
#define CAPACIDADE_COMANDO_OTA (1u << 5)
#define CAPACIDADE_COMANDO_WIFI (1u << 6)
#define CAPACIDADE_COMANDO_CONTROLE_OTA (1u << 7)
#define CAPACIDADE_COMANDO_TERMINAL (1u << 8)
#define CAPACIDADE_COMANDO_CONTROLE_OPERACIONAL (1u << 9)
#define CAPACIDADE_COMANDO_DIAGNOSTICO (1u << 10)
#define CAPACIDADE_COMANDO_SINCRONIZACAO (1u << 11)
#define CAPACIDADE_COMANDO_CONTROLE_REMOTO (1u << 13)
#define CAPACIDADE_COMANDO_SIMULADOR (1u << 12)
#define CAPACIDADE_COMANDO_SENSORES_MESTRE (1u << 14)
#define CAPACIDADE_COMANDO_RESTAURAR_POLITICA_WIFI (1u << 15)
#define CAPACIDADE_COMANDO_LOGS_TERMINAL (1u << 16)
#define CAPACIDADE_COMANDO_TAREFAS_MESTRE (1u << 17)
#define CAPACIDADE_COMANDO_PERMISSAO_REVERSAO (1u << 18)
#define CAPACIDADE_COMANDO_DAC_ISOLADO (1u << 20)
#define CAPACIDADE_COMANDO_AJUSTES_DESENVOLVEDOR (1u << 21)
#define CAPACIDADE_COMANDO_ARQUIVOS_SD (1u << 22)
#define CAPACIDADE_COMANDO_TESTE_INDICADORES (1u << 23)
#define CAPACIDADE_COMANDO_TESTE_TRACAO_BANCADA (1u << 24)
#define CAPACIDADE_COMANDO_TESTE_BUZZER_CONTINUO (1u << 25)
#define CAPACIDADE_COMANDO_REGISTRO_AUTONOMIA (1u << 26)
#define CAPACIDADE_COMANDO_FECHAR_ENSAIO (1u << 27)

#define COMANDO_FORMATO_DIAGNOSTICO_MESTRE 1u
#define COMANDO_FORMATO_SENSORES_MESTRE 1u
#define COMANDO_FORMATO_SENSORES_COM_DISPOSITIVOS 2u
// Bit adicional em validos, separado da validade do pedal para o controle.
#define COMANDO_SENSORES_ADC_AMOSTRADO (1u << 7)
#define COMANDO_FORMATO_LOGS_TERMINAL 1u
#define COMANDO_FONTES_LOG_TERMINAL 18u
#define COMANDO_NIVEL_LOG_AVISOS 2u
#define COMANDO_NIVEL_LOG_INFORMACOES 3u
#define COMANDO_FORMATO_TAREFAS_MESTRE 1u
#define COMANDO_TAREFAS_MESTRE_POR_PAGINA 3u
#define COMANDO_MAXIMO_TAREFAS_MESTRE 48u
#define COMANDO_FORMATO_DIAGNOSTICO_SATELITE 1u
#define COMANDO_FORMATO_SINCRONIZACAO 1u
#define COMANDO_FORMATO_CONFIRMACAO_SINCRONIZACAO 1u
#define SOLICITACAO_ACAO_CONFIRMACAO_SINCRONIZACAO_DETALHADA 1u
#define SINCRONIZACAO_MESTRE_INICIADA (1u << 0)
#define SINCRONIZACAO_MESTRE_CARTAO_DISPONIVEL (1u << 1)
#define SINCRONIZACAO_MESTRE_EM_ANDAMENTO (1u << 2)
#define SINCRONIZACAO_MESTRE_AGUARDANDO_CONFIRMACAO (1u << 3)
#define SINCRONIZACAO_MESTRE_FALHA_LOG_SD (1u << 4)
#define DIAGNOSTICO_MESTRE_CPU_VALIDO (1u << 0)
#define DIAGNOSTICO_MESTRE_TEMPERATURA_VALIDA (1u << 1)
#define DIAGNOSTICO_MESTRE_PSRAM_DISPONIVEL (1u << 2)
#define DIAGNOSTICO_MESTRE_PILHA_VALIDA (1u << 3)

typedef enum {
    NO_COMANDO_DESCONHECIDO = 0,
    NO_COMANDO_MESTRE = 1,
    NO_COMANDO_EQUIPE = 2,
    NO_COMANDO_VISITANTES = 3,
} no_protocolo_comando_t;

typedef enum {
    TIPO_QUADRO_COMANDO_SOLICITACAO = 1,
    TIPO_QUADRO_COMANDO_RESPOSTA = 2,
} tipo_quadro_comando_t;

typedef enum {
    COMANDO_PING = 1,
    COMANDO_OBTER_VERSAO = 2,
    COMANDO_OBTER_CAPACIDADES = 3,
    COMANDO_OBTER_SAUDE = 4,
    COMANDO_OBTER_TELEMETRIA = 5,
    COMANDO_OBTER_ESTADO_UART = 6,
    COMANDO_OBTER_ESTADO_OTA = 7,
    COMANDO_OBTER_ESTADO_WIFI = 8,
    COMANDO_SOLICITAR_VERIFICACAO_OTA = 20,
    COMANDO_AUTORIZAR_OTA_MESTRE = 21,
    COMANDO_AUTORIZAR_OTA_EQUIPE = 22,
    COMANDO_AUTORIZAR_OTA_VISITANTES = 23,
    COMANDO_CANCELAR_OTA = 24,
    COMANDO_AUTORIZAR_OTA_TODOS = 25,
    COMANDO_SOLICITAR_RESUMO_TERMINAL = 30,
    COMANDO_EXECUTAR_ACAO_MESTRE = 31,
    COMANDO_OBTER_CONFIGURACAO_MESTRE = 32,
    COMANDO_OBTER_REDE_WIFI_SALVA = 33,
    COMANDO_CONSULTAR_SATELITE = 34,
    COMANDO_OBTER_DIAGNOSTICO_MESTRE = 35,
    COMANDO_OBTER_ESTADO_SINCRONIZACAO = 36,
    COMANDO_OBTER_ESTADO_SIMULADOR = 37,
    COMANDO_OBTER_DIAGNOSTICO_SATELITE = 38,
    COMANDO_OBTER_CLIENTES_WIFI_SATELITE = 39,
    COMANDO_GERIR_WIFI_SATELITE = 40,
    COMANDO_OBTER_CONTROLE_REMOTO = 41,
    COMANDO_OBTER_SENSORES_MESTRE = 42,
    COMANDO_OBTER_LOGS_TERMINAL = 43,
    COMANDO_OBTER_TAREFAS_MESTRE = 44,
    COMANDO_OBTER_AJUSTES_DESENVOLVEDOR = 45,
    COMANDO_AJUSTAR_RADIO_SATELITE = 46,
    COMANDO_OBTER_AJUSTES_DESENVOLVEDOR_EXTRAS = 47,
    COMANDO_AUTORIZAR_ARQUIVOS_SD = 48,
    COMANDO_LISTAR_ARQUIVO_SD = 49,
    COMANDO_LER_ARQUIVO_SD = 50,
    COMANDO_CATALOGO_ARQUIVOS_SD = 51,
    COMANDO_LER_ARQUIVO_SD_RAPIDO = 52,
    COMANDO_REGISTRO_AUTONOMIA = 53,
    COMANDO_LIMPAR_CARTAO_SD = 54,
    COMANDO_OBTER_CONSUMO_VEICULO = 55,
} codigo_comando_t;

typedef struct __attribute__((packed)) {
    uint32_t tempo_mestre_ms;
    float consumo_medio_wh_km;
    uint8_t valido;
    uint8_t simulado;
} resposta_consumo_veiculo_t;

enum { LIMPEZA_SD_OCIOSA, LIMPEZA_SD_EM_ANDAMENTO, LIMPEZA_SD_CONCLUIDA, LIMPEZA_SD_FALHOU };
typedef struct __attribute__((packed)) {
    uint32_t sessao;
    uint8_t iniciar;
} solicitacao_limpeza_sd_t;
typedef struct __attribute__((packed)) {
    uint32_t excluidos;
    uint8_t etapa;
} resposta_limpeza_sd_t;

#define ARQUIVO_SD_NOME_MAX 48u
// 236 bytes de carga + 20 de enquadramento cabem na fila UART de 256 bytes.
#define ARQUIVO_SD_CARGA_RAPIDA_MAX 236u
#define ARQUIVO_SD_BLOCO_BYTES (COMANDO_TAMANHO_MAXIMO_CARGA - 4u)
#define ARQUIVO_SD_BLOCO_RAPIDO_BYTES (ARQUIVO_SD_CARGA_RAPIDA_MAX - 4u)
#define ARQUIVO_SD_ITENS_POR_CONSULTA 2u
enum {
    ARQUIVO_SD_LOGS = 0,
    ARQUIVO_SD_TELEMETRIA = 1,
    ARQUIVO_SD_TELEMETRIA_ENVIADA = 2,
    ARQUIVO_SD_TELEMETRIA_EM_GRAVACAO = 3,
    ARQUIVO_SD_AUTONOMIA = 4,
};

#define AUTONOMIA_NOME_BYTES 32u
#define AUTONOMIA_OBSERVACAO_BYTES 52u
#define AUTONOMIA_CONDUTOR_BYTES 32u
#define AUTONOMIA_DURACAO_MAX_S 86400u
#define AUTONOMIA_DISTANCIA_MAX_M 1000000u

enum {
    AUTONOMIA_INICIAR = 1, AUTONOMIA_PARAR = 2, AUTONOMIA_ADICIONAR_CICLO = 3,
    AUTONOMIA_GRAVAR_SESSAO = 4, AUTONOMIA_FECHAR_ENSAIO = 5,
};
enum { AUTONOMIA_TESTE_VELOCIDADE = 1, AUTONOMIA_TESTE_CONSUMO = 2 };
enum { AUTONOMIA_ASFALTO, AUTONOMIA_GRAMA, AUTONOMIA_TERRA, AUTONOMIA_MISTO, AUTONOMIA_OUTRO_PISO };
enum {
    AUTONOMIA_OCIOSO, AUTONOMIA_ABRINDO, AUTONOMIA_GRAVANDO,
    AUTONOMIA_FECHANDO, AUTONOMIA_CONCLUIDO, AUTONOMIA_FALHOU,
    AUTONOMIA_CONSOLIDANDO, AUTONOMIA_ENSAIO_FECHADO,
};
enum {
    AUTONOMIA_SEM_MOTIVO, AUTONOMIA_MANUAL, AUTONOMIA_TEMPO, AUTONOMIA_DISTANCIA,
    AUTONOMIA_NOME_EXISTENTE, AUTONOMIA_ERRO_SD, AUTONOMIA_ARQUIVO_INEXISTENTE,
    AUTONOMIA_CSV_INCOMPATIVEL,
    AUTONOMIA_SD_ABRIR, AUTONOMIA_SD_ESCREVER, AUTONOMIA_SD_SINCRONIZAR,
    AUTONOMIA_SD_FECHAR, AUTONOMIA_SD_VERIFICAR,
    AUTONOMIA_SD_VERIFICAR_CABECALHO, AUTONOMIA_SD_SEM_ESPACO,
    AUTONOMIA_SEM_SESSOES, AUTONOMIA_CSV_FECHADO,
};

typedef struct __attribute__((packed)) {
    uint32_t duracao_s;
    uint32_t distancia_m;
    uint8_t operacao;
    uint8_t tipo;
    uint8_t piso;
    uint8_t reservado;
    char nome[AUTONOMIA_NOME_BYTES];
    char observacao[AUTONOMIA_OBSERVACAO_BYTES];
    char condutor[AUTONOMIA_CONDUTOR_BYTES];
} solicitacao_registro_autonomia_t;

typedef struct __attribute__((packed)) {
    uint32_t amostras;
    uint32_t tempo_ms;
    uint32_t ciclo;
    uint32_t duracao_s;
    union {
        uint32_t distancia_m;
        float velocidade_media_consolidada_kmh; /* Somente em AUTONOMIA_ENSAIO_FECHADO. */
    };
    float distancia_km;
    float consumo_medio_wh_km;
    float soc_consumido_pp;
    float corrente_media_a;
    float tensao_media_v;
    float carga_liquida_ah;
    float energia_liquida_wh;
    float velocidade_maxima_kmh;
    float tempo_eletrico_valido_s;
    uint8_t estado;
    uint8_t motivo;
    uint8_t cartao_disponivel;
    char arquivo[ARQUIVO_SD_NOME_MAX];
} resposta_registro_autonomia_t;

static inline int autonomia_caractere_nome(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_';
}

static inline int autonomia_tipo_teste_valido(uint32_t tipo)
{
    return tipo == AUTONOMIA_TESTE_CONSUMO || tipo == AUTONOMIA_TESTE_VELOCIDADE;
}

static inline int autonomia_nome_valido(const char nome[AUTONOMIA_NOME_BYTES])
{
    if (!nome[0] || !memchr(nome, 0, AUTONOMIA_NOME_BYTES)) return 0;
    for (const char* c = nome; *c; ++c) if (!autonomia_caractere_nome(*c)) return 0;
    return 1;
}

static inline int autonomia_configuracao_valida(const solicitacao_registro_autonomia_t* p)
{
    if (!autonomia_nome_valido(p->nome) ||
        !memchr(p->observacao, 0, sizeof(p->observacao)) ||
        !p->condutor[0] || !memchr(p->condutor, 0, sizeof(p->condutor)) ||
        !autonomia_tipo_teste_valido(p->tipo) || p->piso > AUTONOMIA_OUTRO_PISO || p->reservado != 0 ||
        p->duracao_s > AUTONOMIA_DURACAO_MAX_S || p->distancia_m > AUTONOMIA_DISTANCIA_MAX_M) return 0;
    if (strspn(p->condutor, " ") == strlen(p->condutor)) return 0;
    for (const unsigned char* c = (const unsigned char*)p->observacao; *c; ++c)
        if (*c < 32 || *c == 127) return 0;
    for (const unsigned char* c = (const unsigned char*)p->condutor; *c; ++c)
        if (*c < 32 || *c == 127) return 0;
    return 1;
}

typedef struct __attribute__((packed)) {
    uint32_t sessao;
    uint32_t posicao; /* Índice no catálogo ou offset em bytes na leitura. */
    uint8_t tipo;
    char nome[ARQUIVO_SD_NOME_MAX];
} solicitacao_arquivo_sd_t;

enum { ARQUIVOS_SD_ORDEM_CARTAO = 0, ARQUIVOS_SD_MAIS_RECENTES = 1 };

typedef struct __attribute__((packed)) {
    solicitacao_arquivo_sd_t arquivo;
    uint8_t ordem;
} solicitacao_catalogo_arquivo_sd_t;

typedef struct __attribute__((packed)) {
    uint32_t tamanho;
    char nome[ARQUIVO_SD_NOME_MAX]; /* Nome vazio encerra a listagem. */
} resposta_item_arquivo_sd_t;

typedef struct __attribute__((packed)) {
    resposta_item_arquivo_sd_t arquivo;
    uint32_t modificado_em_s;
} item_catalogo_arquivo_sd_t;

typedef struct __attribute__((packed)) {
    item_catalogo_arquivo_sd_t itens[ARQUIVO_SD_ITENS_POR_CONSULTA];
} resposta_catalogo_arquivo_sd_t;

typedef struct __attribute__((packed)) {
    uint32_t tamanho;
    uint8_t bytes[ARQUIVO_SD_BLOCO_BYTES];
} resposta_trecho_arquivo_sd_t;

typedef struct __attribute__((packed)) {
    uint32_t tamanho;
    uint8_t bytes[ARQUIVO_SD_BLOCO_RAPIDO_BYTES];
} resposta_trecho_rapido_arquivo_sd_t;

// Uma única ação estruturada transporta as operações do menu serial sem
// reproduzir na UART o estado interativo do terminal físico.
typedef enum {
    ACAO_MESTRE_ALTERNAR_RELATORIOS = 1,
    ACAO_MESTRE_ZERAR_PERCURSO = 2,
    ACAO_MESTRE_SINCRONIZAR_GOOGLE = 3,
    ACAO_MESTRE_DEFINIR_INTERVALO_RELATORIO = 4,
    ACAO_MESTRE_DEFINIR_INTERVALO_OTA = 5,
    ACAO_MESTRE_DEFINIR_INTERVALO_TELEMETRIA_OTA = 6,
    ACAO_MESTRE_PREPARAR_REDE_WIFI = 7,
    ACAO_MESTRE_CONECTAR_REDE_WIFI_PREPARADA = 8,
    ACAO_MESTRE_SALVAR_REDE_WIFI_PREPARADA = 9,
    ACAO_MESTRE_CONECTAR_REDE_WIFI_SALVA = 10,
    ACAO_MESTRE_EXCLUIR_REDE_WIFI_SALVA = 11,
    ACAO_MESTRE_DEFINIR_WIFI_AUTOMATICO = 12,
    ACAO_MESTRE_ALTERAR_REDE_WIFI_PRINCIPAL = 13,
    ACAO_MESTRE_RESTAURAR_REDE_WIFI_PRINCIPAL = 14,
    ACAO_MESTRE_DEFINIR_POLITICA_WIFI = 15,
    ACAO_MESTRE_DEFINIR_SIMULADOR = 16,
    ACAO_MESTRE_DEFINIR_MARCHA = 17,
    ACAO_MESTRE_DEFINIR_VELOCIDADE_MAXIMA = 18,
    ACAO_MESTRE_DEFINIR_ACELERACAO_MAXIMA = 19,
    ACAO_MESTRE_DEFINIR_PARADA_REMOTA = 20,
    ACAO_MESTRE_DEFINIR_REDE_WIFI_SALVA_COMO_PRINCIPAL = 21,
    ACAO_MESTRE_DEFINIR_FAIXA_MARCHA = 22,
    ACAO_MESTRE_DEFINIR_LIMITE_MARCHA = 23,
    ACAO_MESTRE_DEFINIR_LIMITE_ACELERADOR = 24,
    ACAO_MESTRE_DEFINIR_REVERSAO = 25,
    ACAO_MESTRE_DEFINIR_ZONA_MORTA_PEDAL = 26,
    ACAO_MESTRE_DEFINIR_TENSAO_MINIMA_DAC = 27,
    ACAO_MESTRE_DEFINIR_SENSOR = 28,
    ACAO_MESTRE_RESTAURAR_POLITICA_WIFI = 29,
    ACAO_MESTRE_DEFINIR_LOGS_TERMINAL = 30,
    ACAO_MESTRE_PERMITIR_REVERSAO = 31,
    ACAO_MESTRE_DEFINIR_AJUSTE_DESENVOLVEDOR = 32,
    ACAO_MESTRE_TESTAR_SAIDA = 33,
} acao_mestre_t;

typedef enum {
    TESTE_SAIDA_BUZZER = 1,
    TESTE_SAIDA_LEDS = 2,
    TESTE_SAIDA_RELE = 3,
    TESTE_SAIDA_DAC = 4,
} teste_saida_mestre_t;

#define TESTE_BUZZER_FREQUENCIA_MIN_HZ 200u
#define TESTE_BUZZER_FREQUENCIA_MAX_HZ 5000u
#define TESTE_BUZZER_FREQUENCIA_PADRAO_HZ 2000u
#define TESTE_BUZZER_DURACAO_MIN_MS 100u
#define TESTE_BUZZER_DURACAO_MAX_MS 10000u
#define TESTE_BUZZER_DURACAO_PADRAO_MS 2000u

static inline int teste_buzzer_parametros_validos(uint32_t frequencia_hz, uint32_t duracao_ms)
{
    return frequencia_hz >= TESTE_BUZZER_FREQUENCIA_MIN_HZ &&
           frequencia_hz <= TESTE_BUZZER_FREQUENCIA_MAX_HZ &&
           duracao_ms >= TESTE_BUZZER_DURACAO_MIN_MS &&
           duracao_ms <= TESTE_BUZZER_DURACAO_MAX_MS;
}

typedef enum {
    AJUSTE_LOG_TERMINAL_GLOBAL = 0,
    AJUSTE_LOG_TERMINAL_APENAS_PROJETO = 1,
    AJUSTE_LOG_TERMINAL_CORES = 2,
    AJUSTE_LOG_TERMINAL_FONTE = 3,
} ajuste_log_terminal_t;

typedef enum {
    SENSOR_MESTRE_ADC = 0,
    SENSOR_MESTRE_MPU6050 = 1,
    SENSOR_MESTRE_ENCODERS = 2,
    SENSOR_MESTRE_INA228 = 3,
    SENSOR_MESTRE_TEMPERATURA_ESP = 4,
    SENSOR_MESTRE_OLED = 5,
    SENSOR_MESTRE_TODOS = 255,
} sensor_mestre_t;

static inline int sensor_mestre_afeta_tracao(uint8_t sensor)
{
    return sensor == SENSOR_MESTRE_ADC || sensor == SENSOR_MESTRE_ENCODERS || sensor == SENSOR_MESTRE_TODOS;
}

typedef enum {
    RESPOSTA_COMANDO_OK = 0,
    RESPOSTA_COMANDO_NAO_SUPORTADO = 1,
    RESPOSTA_COMANDO_CARGA_INVALIDA = 2,
    RESPOSTA_COMANDO_OCUPADO = 3,
    RESPOSTA_COMANDO_NEGADO = 4,
    RESPOSTA_COMANDO_ERRO_INTERNO = 5,
    RESPOSTA_COMANDO_TIMEOUT = 6,
} codigo_resposta_comando_t;

typedef struct __attribute__((packed)) {
    uint8_t inicio_1;
    uint8_t inicio_2;
    uint8_t versao_protocolo;
    uint8_t tipo;
    uint8_t origem;
    uint8_t destino;
    uint16_t comando;
    uint32_t solicitacao;
    uint16_t tamanho_carga;
    uint8_t resultado;
    uint8_t reservado;
} cabecalho_quadro_comando_t;

typedef struct __attribute__((packed)) {
    uint32_t tempo_ativo_ms;
} resposta_comando_ping_t;

typedef struct __attribute__((packed)) {
    char versao[32];
    uint32_t capacidades;
    uint8_t no;
} resposta_comando_versao_t;

typedef struct __attribute__((packed)) {
    uint32_t capacidades;
} resposta_comando_capacidades_t;

typedef struct __attribute__((packed)) {
    uint8_t estado;
    uint32_t causas_ativas;
    uint32_t tempo_ativo_ms;
    uint32_t heap_livre;
    uint32_t erros_historicos;
} resposta_comando_saude_t;

typedef struct __attribute__((packed)) {
    uint16_t sequencia;
    uint32_t tempo_mestre_ms;
    uint16_t tensao_adc_bruta;
    int16_t aceleracao_x;
    int16_t aceleracao_y;
    int16_t aceleracao_z;
    int16_t giroscopio_x;
    int16_t giroscopio_y;
    int16_t giroscopio_z;
    uint16_t velocidade_centesimos_kmh;
    uint16_t carga_decimos_percentual;
} resposta_comando_telemetria_t;

typedef struct __attribute__((packed)) {
    uint32_t envios;
    uint32_t recepcoes;
    uint32_t erros;
    uint32_t descartes;
} resposta_comando_uart_t;

typedef struct __attribute__((packed)) {
    uint8_t estado;
    uint8_t alvo;
    uint16_t progresso_decimos;
    uint32_t falhas;
    char versao_atual[32];
    char versao_disponivel[32];
} resposta_comando_ota_t;

// Formato versionado usado para apresentar cada alvo OTA separadamente. A
// carga antiga acima continua válida e pode ser reconhecida pelo seu tamanho.
typedef struct __attribute__((packed)) {
    uint8_t versao_formato;
    uint8_t estado;
    uint8_t alvo_ativo;
    uint8_t estado_equipe;
    uint8_t estado_visitantes;
    uint8_t estado_mestre;
    uint16_t progresso_mestre_decimos;
    uint16_t progresso_equipe_decimos;
    uint16_t progresso_visitantes_decimos;
    uint32_t falhas;
    uint32_t verificacoes;
    char versao_mestre_atual[18];
    char versao_mestre_disponivel[18];
    char versao_equipe_atual[18];
    char versao_equipe_disponivel[18];
    char versao_visitantes_atual[18];
    char versao_visitantes_disponivel[18];
} resposta_comando_ota_detalhada_t;

typedef struct __attribute__((packed)) {
    uint8_t radio_ativo;
    uint8_t conectado;
    int8_t rssi_dbm;
    uint8_t canal;
    char rede[33];
} resposta_comando_wifi_t;

typedef struct __attribute__((packed)) {
    uint8_t acao;
    uint8_t alvo;
    uint16_t reservado;
    uint32_t valor;
    uint32_t valor_2;
    uint32_t valor_3;
    uint32_t valor_4;
    char texto[108];
} solicitacao_acao_mestre_t;

typedef struct __attribute__((packed)) {
    uint8_t relatorios_pausados;
    uint8_t quantidade_redes_wifi;
    uint8_t wifi_automatico;
    uint8_t cartao_disponivel;
    uint32_t intervalos_relatorios_ms[4];
    uint32_t intervalo_ota_minutos;
    uint32_t intervalo_telemetria_ota_ms;
    uint32_t amostras_sd;
    uint32_t arquivos_pendentes;
    uint32_t arquivos_enviados;
    uint8_t tentativas_wifi;
    uint8_t reservado[3];
    uint32_t tempo_tentativa_wifi_ms;
    uint32_t intervalo_tentativas_wifi_ms;
    uint32_t tempo_limite_wifi_ms;
    uint8_t principal_alterada;
    char rede_principal[33];
} resposta_configuracao_mestre_t;

// Estado volátil: ao reiniciar, volta ao padrão definido no firmware.
typedef struct __attribute__((packed)) {
    uint8_t ativo;
    uint8_t padrao_firmware;
    uint16_t dinamica_percentual;
    uint32_t amostras_geradas;
} resposta_simulador_mestre_t;

// Retrato somente de leitura do upload. O contador de início identifica a
// execução mais recente sem alterar a confirmação das ações existentes.
typedef struct __attribute__((packed)) {
    uint8_t versao_formato;
    uint8_t indicadores;
    uint16_t reservado;
    uint32_t sincronizacoes_iniciadas;
    uint32_t sincronizacoes_finalizadas;
    uint32_t arquivos_pendentes;
    uint32_t arquivos_upload_total;
    uint32_t arquivos_upload_concluidos;
    uint32_t arquivo_atual_bytes_enviados;
    uint32_t arquivo_atual_bytes_total;
    uint32_t velocidade_upload_bytes_s;
    uint32_t tempo_restante_upload_s;
    int32_t ultimo_resultado_sincronizacao;
    uint32_t arquivos_ultima_sincronizacao;
    uint32_t bytes_ultima_sincronizacao;
    uint32_t duracao_ultima_sincronizacao_ms;
    uint32_t fim_ultima_sincronizacao_ms;
    char arquivo_em_upload[64];
} resposta_sincronizacao_mestre_t;

typedef struct __attribute__((packed)) {
    uint8_t indice;
} solicitacao_rede_wifi_salva_t;

typedef struct __attribute__((packed)) {
    uint8_t indice;
    char ssid[33];
} resposta_rede_wifi_salva_t;

// Retrato compacto e versionado do monitoramento interno do mestre. O formato
// ocupa exatamente uma carga UART para evitar paginação ou fragmentação.
typedef struct __attribute__((packed)) {
    uint8_t versao_formato;
    uint8_t indicadores;
    uint16_t tarefas_ativas;
    uint16_t cpu_total_decimos_percentual;
    uint16_t cpu_nucleo_0_decimos_percentual;
    uint16_t cpu_nucleo_1_decimos_percentual;
    uint16_t cpu_tarefa_pico_decimos_percentual;
    int16_t temperatura_centesimos_c;
    int32_t temperatura_ultimo_erro;
    uint32_t tempo_ativo_ms;
    uint32_t heap_livre;
    uint32_t menor_heap_livre;
    uint32_t heap_interno_livre;
    uint32_t menor_heap_interno_livre;
    uint32_t maior_bloco_heap_interno;
    uint32_t menor_maior_bloco_heap_interno;
    uint32_t psram_livre;
    uint32_t menor_psram_livre;
    uint32_t maior_bloco_psram;
    uint32_t menor_maior_bloco_psram;
    uint32_t menor_pilha_livre_bytes;
    uint32_t causas_ativas;
    uint32_t motivo_ultimo_reset;
    uint32_t erros_sensores;
    uint32_t erros_i2c;
    uint32_t erros_uart;
    uint32_t descartes_uart;
    uint32_t falhas_ota;
    uint32_t falhas_supervisao;
    char tarefa_cpu_pico[15];
    char tarefa_menor_pilha[15];
} resposta_diagnostico_mestre_t;

// As máscaras usam os índices sensor_mestre_t. O bit ADC_AMOSTRADO indica
// que adc_bruto contém uma amostra, inclusive quando o sinal é inválido.
typedef struct __attribute__((packed)) {
    uint8_t versao_formato;
    uint8_t ativos;
    uint8_t validos;
    uint8_t controle_permitido;
    uint16_t adc_bruto;
    int16_t acelerometro_bruto[3];
    int16_t giroscopio_bruto[3];
    float temperatura_mpu_c;
    int32_t temperatura_esp_centesimos;
    uint64_t contagem_esquerda;
    uint64_t contagem_direita;
    float velocidade_esquerda_kmh;
    float velocidade_direita_kmh;
    float tensao_ina_v;
    float corrente_ina_a;
    float queda_shunt_mv;
    float temperatura_ina_c;
    uint16_t diagnostico_ina;
    uint32_t i2c_operacoes_ok;
    uint32_t i2c_erros;
    uint32_t i2c_sondagens_ok;
    uint32_t i2c_enderecos_ausentes;
    int32_t i2c_ultimo_erro;
    uint8_t pausaveis;
    uint8_t oled_endereco;
    uint32_t oled_erros;
    int32_t oled_ultimo_erro;
} resposta_sensores_mestre_t;

#define RESPOSTA_SENSORES_MESTRE_TAMANHO_LEGADO offsetof(resposta_sensores_mestre_t, pausaveis)

typedef struct __attribute__((packed)) {
    uint8_t versao_formato;
    uint8_t nivel_global;
    uint8_t apenas_avisos_projeto;
    uint8_t cores;
    uint8_t niveis_fontes[COMANDO_FONTES_LOG_TERMINAL];
} resposta_logs_terminal_t;

typedef struct __attribute__((packed)) {
    char nome[24];
    uint32_t pilha_reservada_bytes;
    uint32_t pilha_minima_livre_bytes;
    uint16_t cpu_decimos;
    uint8_t prioridade;
    int8_t nucleo;
    uint8_t estado;
    uint8_t cpu_valida;
} tarefa_diagnostico_mestre_t;

typedef struct __attribute__((packed)) {
    uint8_t versao_formato;
    uint8_t inicio;
    uint8_t total;
    uint8_t quantidade;
    uint8_t valido;
    uint64_t coletado_em_ms;
    tarefa_diagnostico_mestre_t tarefas[COMANDO_TAREFAS_MESTRE_POR_PAGINA];
} resposta_tarefas_mestre_t;

typedef enum {
    CONSULTA_SATELITE_PING = 1,
    CONSULTA_SATELITE_VERSAO = 2,
    CONSULTA_SATELITE_DIAGNOSTICO = 3,
    CONSULTA_SATELITE_CLIENTES_WIFI = 4,
} tipo_consulta_satelite_t;

typedef struct __attribute__((packed)) {
    uint8_t alvo;
    uint8_t tipo;
    uint16_t reservado;
} solicitacao_consulta_satelite_t;

typedef struct __attribute__((packed)) {
    uint8_t alvo;
    uint8_t tipo;
    uint16_t reservado;
    uint32_t rtt_ms;
    uint32_t tempo_ativo_ms;
    uint32_t capacidades;
    char versao[32];
} resposta_consulta_satelite_t;

typedef struct __attribute__((packed)) {
    uint8_t versao_formato;
    uint8_t indicadores; // bit 0: CPU válida; bit 1: temperatura válida; bit 2: lista de tarefas truncada
    uint8_t clientes_wifi;
    uint8_t tarefas_ativas;
    uint16_t cpu_total_decimos_percentual;
    uint16_t cpu_nucleo_0_decimos_percentual;
    uint16_t cpu_nucleo_1_decimos_percentual;
    int16_t temperatura_centesimos_c;
    int32_t temperatura_ultimo_erro;
    uint32_t tempo_ativo_ms;
    uint32_t heap_interno_livre;
    uint32_t heap_interno_minimo;
    uint32_t psram_total;
    uint32_t psram_livre;
    uint32_t menor_pilha_livre_bytes;
    uint8_t motivo_reinicio;
} resposta_diagnostico_satelite_t;

typedef struct __attribute__((packed)) {
    uint8_t alvo;
    uint8_t tipo;
    uint16_t reservado;
    uint32_t rtt_ms;
    resposta_diagnostico_satelite_t diagnostico;
} resposta_consulta_diagnostico_satelite_t;

typedef struct __attribute__((packed)) {
    uint8_t mac[6];
    uint16_t aid;
    uint32_t conectado_ms;
} registro_cliente_wifi_satelite_t;

typedef struct __attribute__((packed)) {
    uint16_t limite_sessao_minutos;
    uint8_t quantidade_total;
    uint8_t inicio;
    uint8_t quantidade_pagina;
    registro_cliente_wifi_satelite_t clientes[5];
} resposta_clientes_wifi_satelite_t;

typedef struct __attribute__((packed)) {
    uint8_t alvo;
    uint8_t tipo;
    uint16_t reservado;
    uint32_t rtt_ms;
    resposta_clientes_wifi_satelite_t situacao;
} resposta_consulta_clientes_wifi_satelite_t;

typedef enum {
    GESTAO_WIFI_SATELITE_LIMITE = 1,
    GESTAO_WIFI_SATELITE_DESCONECTAR = 2,
} gestao_wifi_satelite_t;

typedef struct __attribute__((packed)) {
    uint8_t alvo;
    uint8_t acao;
    uint16_t limite_sessao_minutos;
    uint8_t mac[6];
} solicitacao_gestao_wifi_satelite_t;

typedef struct __attribute__((packed)) {
    uint8_t alvo;
    uint8_t acao;
    uint16_t limite_sessao_minutos;
    uint8_t aceito;
} resposta_gestao_wifi_satelite_t;

typedef struct __attribute__((packed)) {
    uint8_t canal;
    uint8_t largura_mhz;
    uint8_t potencia_quartos_dbm; /* 0 usa o padrão do rádio. */
    uint8_t maximo_clientes;
} perfil_radio_satelite_t;

typedef struct __attribute__((packed)) {
    uint8_t alvo;
    uint8_t alterar;
    perfil_radio_satelite_t perfil;
    char permissao[108];
} solicitacao_radio_satelite_t;

typedef struct __attribute__((packed)) {
    perfil_radio_satelite_t salvo;
    perfil_radio_satelite_t ativo;
    uint8_t canal_minimo;
    uint8_t canal_maximo;
    uint8_t capacidade_clientes;
    uint8_t reinicio_pendente;
} resposta_radio_satelite_t;

// Confirma que uma ação com efeito colateral foi aceita pelo mestre. O efeito
// continua de forma assíncrona e deve ser acompanhado pela consulta de estado.
typedef struct __attribute__((packed)) {
    uint16_t comando;
    uint8_t aceito;
    uint8_t reservado;
    uint32_t tempo_mestre_ms;
} resposta_comando_acao_t;

// Quando solicitada pelo campo reservado da ação de sincronização, a extensão
// preserva os 8 bytes da confirmação comum e acrescenta o ID da execução.
typedef struct __attribute__((packed)) {
    resposta_comando_acao_t confirmacao;
    uint8_t versao_formato;
    uint8_t reservado[3];
    uint32_t sincronizacao_id;
} resposta_comando_acao_sincronizacao_t;

#define COMANDO_TAMANHO_CABECALHO ((size_t)sizeof(cabecalho_quadro_comando_t))
#define COMANDO_TAMANHO_CRC ((size_t)sizeof(uint32_t))
#define COMANDO_TAMANHO_MAXIMO_QUADRO \
    (COMANDO_TAMANHO_CABECALHO + COMANDO_TAMANHO_MAXIMO_CARGA + COMANDO_TAMANHO_CRC)

#define COMANDO_TAMANHO_MAXIMO_QUADRO_ARQUIVO \
    (COMANDO_TAMANHO_CABECALHO + ARQUIVO_SD_CARGA_RAPIDA_MAX + COMANDO_TAMANHO_CRC)

#ifdef __cplusplus
static_assert(sizeof(resposta_catalogo_arquivo_sd_t) <= COMANDO_TAMANHO_MAXIMO_CARGA);
static_assert(sizeof(resposta_trecho_rapido_arquivo_sd_t) == ARQUIVO_SD_CARGA_RAPIDA_MAX);
static_assert(sizeof(cabecalho_quadro_comando_t) == 16,
              "O cabeçalho de comando deve ter 16 bytes");
static_assert(sizeof(resposta_comando_ota_t) <= COMANDO_TAMANHO_MAXIMO_CARGA,
              "As respostas devem caber na carga de comando");
static_assert(sizeof(resposta_comando_ota_detalhada_t) ==
                  COMANDO_TAMANHO_MAXIMO_CARGA,
              "A resposta OTA detalhada deve ocupar 128 bytes");
static_assert(sizeof(resposta_comando_acao_t) == 8,
              "A confirmação de ação deve ter 8 bytes");
static_assert(sizeof(estado_controle_remoto_t) <= COMANDO_TAMANHO_MAXIMO_CARGA,
              "O estado de controle deve caber na carga de comando");
static_assert(sizeof(resposta_comando_acao_sincronizacao_t) == 16,
              "A confirmação de sincronização deve ter 16 bytes");
static_assert(sizeof(solicitacao_acao_mestre_t) ==
                  COMANDO_TAMANHO_MAXIMO_CARGA,
              "A solicitação operacional deve ocupar 128 bytes");
static_assert(sizeof(resposta_configuracao_mestre_t) <=
                  COMANDO_TAMANHO_MAXIMO_CARGA,
              "A configuração deve caber na carga de comando");
static_assert(sizeof(resposta_simulador_mestre_t) == 8,
              "O estado do simulador deve ter 8 bytes");
static_assert(sizeof(resposta_sincronizacao_mestre_t) <=
                  COMANDO_TAMANHO_MAXIMO_CARGA,
              "A sincronização deve caber na carga de comando");
static_assert(sizeof(resposta_diagnostico_mestre_t) ==
                  COMANDO_TAMANHO_MAXIMO_CARGA,
              "O diagnóstico do mestre deve ocupar 128 bytes");
static_assert(sizeof(resposta_sensores_mestre_t) <= COMANDO_TAMANHO_MAXIMO_CARGA,
              "O retrato de sensores deve caber em um quadro");
static_assert(sizeof(resposta_logs_terminal_t) <= COMANDO_TAMANHO_MAXIMO_CARGA,
              "Resposta de logs do terminal deve caber no limite do comando UART");
static_assert(sizeof(resposta_tarefas_mestre_t) <= COMANDO_TAMANHO_MAXIMO_CARGA,
              "Página de tarefas deve caber no limite do comando UART");
static_assert(sizeof(resposta_consulta_clientes_wifi_satelite_t) <= COMANDO_TAMANHO_MAXIMO_CARGA,
              "A lista de clientes deve caber na carga de comando");
#else
_Static_assert(sizeof(cabecalho_quadro_comando_t) == 16,
               "O cabeçalho de comando deve ter 16 bytes");
_Static_assert(sizeof(resposta_comando_ota_t) <= COMANDO_TAMANHO_MAXIMO_CARGA,
               "As respostas devem caber na carga de comando");
_Static_assert(sizeof(resposta_comando_ota_detalhada_t) ==
                   COMANDO_TAMANHO_MAXIMO_CARGA,
               "A resposta OTA detalhada deve ocupar 128 bytes");
_Static_assert(sizeof(resposta_comando_acao_t) == 8,
               "A confirmação de ação deve ter 8 bytes");
_Static_assert(sizeof(estado_controle_remoto_t) <= COMANDO_TAMANHO_MAXIMO_CARGA,
               "O estado de controle deve caber na carga de comando");
_Static_assert(sizeof(resposta_comando_acao_sincronizacao_t) == 16,
               "A confirmação de sincronização deve ter 16 bytes");
_Static_assert(sizeof(solicitacao_acao_mestre_t) ==
                   COMANDO_TAMANHO_MAXIMO_CARGA,
               "A solicitação operacional deve ocupar 128 bytes");
_Static_assert(sizeof(resposta_configuracao_mestre_t) <=
                   COMANDO_TAMANHO_MAXIMO_CARGA,
               "A configuração deve caber na carga de comando");
_Static_assert(sizeof(resposta_simulador_mestre_t) == 8,
               "O estado do simulador deve ter 8 bytes");
_Static_assert(sizeof(resposta_sincronizacao_mestre_t) <=
                   COMANDO_TAMANHO_MAXIMO_CARGA,
               "A sincronização deve caber na carga de comando");
_Static_assert(sizeof(resposta_diagnostico_mestre_t) ==
                   COMANDO_TAMANHO_MAXIMO_CARGA,
               "O diagnóstico do mestre deve ocupar 128 bytes");
_Static_assert(sizeof(resposta_sensores_mestre_t) <= COMANDO_TAMANHO_MAXIMO_CARGA,
               "O retrato de sensores deve caber em um quadro");
_Static_assert(sizeof(resposta_logs_terminal_t) <= COMANDO_TAMANHO_MAXIMO_CARGA,
               "Resposta de logs do terminal deve caber no limite do comando UART");
_Static_assert(sizeof(resposta_tarefas_mestre_t) <= COMANDO_TAMANHO_MAXIMO_CARGA,
               "Página de tarefas deve caber no limite do comando UART");
_Static_assert(sizeof(resposta_consulta_clientes_wifi_satelite_t) <= COMANDO_TAMANHO_MAXIMO_CARGA,
               "A lista de clientes deve caber na carga de comando");
#endif

static inline int protocolo_comandos_no_valido(uint8_t no)
{
    return no >= NO_COMANDO_MESTRE && no <= NO_COMANDO_VISITANTES;
}

static inline size_t protocolo_comandos_tamanho_quadro(uint16_t tamanho_carga)
{
    return COMANDO_TAMANHO_CABECALHO + tamanho_carga + COMANDO_TAMANHO_CRC;
}

static inline size_t protocolo_comandos_limite_carga(
    uint8_t tipo, uint8_t origem, uint8_t destino, uint16_t comando)
{
    return tipo == TIPO_QUADRO_COMANDO_RESPOSTA && origem == NO_COMANDO_MESTRE &&
        destino == NO_COMANDO_EQUIPE && comando == COMANDO_LER_ARQUIVO_SD_RAPIDO
        ? ARQUIVO_SD_CARGA_RAPIDA_MAX : COMANDO_TAMANHO_MAXIMO_CARGA;
}

static inline int protocolo_comandos_validar_quadro(const uint8_t *quadro,
                                                     size_t tamanho)
{
    if (quadro == NULL ||
        tamanho < COMANDO_TAMANHO_CABECALHO + COMANDO_TAMANHO_CRC) return 0;
    cabecalho_quadro_comando_t cabecalho;
    memcpy(&cabecalho, quadro, sizeof(cabecalho));
    if (cabecalho.inicio_1 != COMANDO_INICIO_1 ||
        cabecalho.inicio_2 != COMANDO_INICIO_2 ||
        cabecalho.versao_protocolo != COMANDO_VERSAO_PROTOCOLO ||
        (cabecalho.tipo != TIPO_QUADRO_COMANDO_SOLICITACAO &&
         cabecalho.tipo != TIPO_QUADRO_COMANDO_RESPOSTA) ||
        !protocolo_comandos_no_valido(cabecalho.origem) ||
        !protocolo_comandos_no_valido(cabecalho.destino) ||
        cabecalho.origem == cabecalho.destino ||
        cabecalho.comando == 0 || cabecalho.solicitacao == 0 ||
        cabecalho.reservado != 0 ||
        cabecalho.tamanho_carga > protocolo_comandos_limite_carga(
            cabecalho.tipo, cabecalho.origem, cabecalho.destino, cabecalho.comando) ||
        tamanho != protocolo_comandos_tamanho_quadro(cabecalho.tamanho_carga)) return 0;
    if (cabecalho.tipo == TIPO_QUADRO_COMANDO_SOLICITACAO &&
        cabecalho.resultado != RESPOSTA_COMANDO_OK) return 0;
    if (cabecalho.tipo == TIPO_QUADRO_COMANDO_RESPOSTA &&
        cabecalho.resultado > RESPOSTA_COMANDO_TIMEOUT) return 0;
    uint32_t recebido = 0;
    memcpy(&recebido, quadro + tamanho - COMANDO_TAMANHO_CRC, sizeof(recebido));
    return recebido == protocolo_calcular_crc32(
                           quadro, tamanho - COMANDO_TAMANHO_CRC);
}

static inline size_t protocolo_comandos_montar_quadro(
    uint8_t *destino, size_t capacidade, uint8_t tipo, uint8_t origem,
    uint8_t no_destino, uint16_t comando, uint32_t solicitacao,
    uint8_t resultado, const void *carga, uint16_t tamanho_carga)
{
    if (destino == NULL ||
        (tipo != TIPO_QUADRO_COMANDO_SOLICITACAO &&
         tipo != TIPO_QUADRO_COMANDO_RESPOSTA) ||
        !protocolo_comandos_no_valido(origem) ||
        !protocolo_comandos_no_valido(no_destino) || origem == no_destino ||
        comando == 0 || solicitacao == 0 ||
        tamanho_carga > protocolo_comandos_limite_carga(tipo, origem, no_destino, comando) ||
        (tamanho_carga != 0 && carga == NULL) ||
        (tipo == TIPO_QUADRO_COMANDO_SOLICITACAO &&
         resultado != RESPOSTA_COMANDO_OK)) return 0;
    const size_t tamanho = protocolo_comandos_tamanho_quadro(tamanho_carga);
    if (capacidade < tamanho) return 0;
    const cabecalho_quadro_comando_t cabecalho = {
        COMANDO_INICIO_1, COMANDO_INICIO_2, COMANDO_VERSAO_PROTOCOLO, tipo,
        origem, no_destino, comando, solicitacao, tamanho_carga, resultado, 0};
    memcpy(destino, &cabecalho, sizeof(cabecalho));
    if (tamanho_carga != 0)
        memcpy(destino + sizeof(cabecalho), carga, tamanho_carga);
    const uint32_t crc = protocolo_calcular_crc32(
        destino, tamanho - COMANDO_TAMANHO_CRC);
    memcpy(destino + tamanho - COMANDO_TAMANHO_CRC, &crc, sizeof(crc));
    return tamanho;
}
