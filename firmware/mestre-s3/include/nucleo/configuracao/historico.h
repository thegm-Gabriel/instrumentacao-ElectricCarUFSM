// Centraliza a taxa de registro, a rotação do CSV, o cartão SD e o destino Google.
#pragma once

#include <cstddef>
#include <cstdint>

// Endereço e token locais usados no envio pelo Google.
#if __has_include("nucleo/segredos_ota.h")
#include "nucleo/segredos_ota.h"
#endif

#ifndef TELEMETRIA_GOOGLE_URL
#define TELEMETRIA_GOOGLE_URL ""
#endif

#ifndef TELEMETRIA_GOOGLE_TOKEN
#define TELEMETRIA_GOOGLE_TOKEN ""
#endif

namespace configuracao {

// Amostragem e gravação no cartão
// A ausência do cartão permite que a telemetria ao vivo continue.
constexpr bool HABILITAR_REGISTRO_TELEMETRIA = true;
constexpr uint32_t INTERVALO_REGISTRO_TELEMETRIA_MS = 100;  // CSV no SD a 10 Hz
constexpr uint32_t INTERVALO_SINCRONIZACAO_SD_MS    = 10000;
constexpr uint32_t INTERVALO_NOVA_TENTATIVA_SD_MS   = 30000;
constexpr uint8_t FALHAS_SEGUIDAS_PARA_REMONTAR_SD = 3;

// Rotação do CSV por tempo ou tamanho.
// Uma hora reduz a fragmentação sem criar um CSV ilimitado e difícil de recuperar.
constexpr uint32_t DURACAO_ARQUIVO_TELEMETRIA_MS = 60U * 60U * 1000U;
constexpr std::size_t CAPACIDADE_FILA_REGISTRO = 24;
// A 10 Hz, o limite de tamanho pode ser atingido antes de uma hora.
constexpr std::size_t TAMANHO_MAXIMO_CSV_BYTES = 8U * 1024U * 1024U;
constexpr std::size_t TAMANHO_LINHA_CSV_BYTES = 1024;

// Capacidade do histórico em PSRAM e da alternativa em RAM interna.
constexpr std::size_t AMOSTRAS_HISTORICO_PSRAM   = 120;
constexpr std::size_t AMOSTRAS_HISTORICO_INTERNO = 30;

// Ponto de montagem, limite de arquivos simultâneos e caminhos no cartão.
constexpr uint8_t MAXIMO_ARQUIVOS_ABERTOS_SD = 6;
constexpr char PONTO_MONTAGEM_SD[]            = "/sdcard";
constexpr char DIRETORIO_TELEMETRIA[]         = "/sdcard/telemetria";
constexpr char DIRETORIO_TELEMETRIA_ENVIADA[] = "/sdcard/telemetria/enviados";
constexpr char DIRETORIO_LOG_ESP[]            = "/sdcard/logs";
constexpr char DIRETORIO_AUTONOMIA[]          = "/sdcard/autonomia";

// Cadência dos registros de diagnóstico e duração das janelas de falha.
constexpr uint32_t INTERVALO_LOG_ESP_MS         = 300000;
constexpr uint32_t JANELA_CONTEXTO_EVENTO_MS     = 5000;
constexpr uint32_t JANELA_AGRUPAR_EVENTOS_MS     = 3000;
constexpr uint32_t INTERVALO_REPETIR_LOG_SD_MS   = 30000;
constexpr uint32_t JANELA_LOG_FALHA_MS       = 2U * 60U * 1000U;
constexpr uint32_t JANELA_LOG_FALHA_GRAVE_MS = 5U * 60U * 1000U;

// Espaço máximo para logs.
constexpr std::size_t TAMANHO_SEGMENTO_LOG_ESP  = 8U * 1024U * 1024U;
constexpr std::size_t LIMITE_LOG_ESP_POR_SESSAO = 16U * 1024U * 1024U;

// Arquivo e intervalo do backup de configuração.
constexpr uint32_t INTERVALO_BACKUP_CONFIGURACAO_MS = 60000;
constexpr char ARQUIVO_BACKUP_CONFIGURACAO[] = "/sdcard/configuracao_atual.txt";

// Envio de arquivos ao Google.
constexpr uint32_t INTERVALO_EXPORTACAO_GOOGLE_MS = 1000;
constexpr char ARQUIVO_EXPORTACAO_GOOGLE[] = "/sdcard/telemetria/.google.part";
constexpr char ENDERECO_GOOGLE_TELEMETRIA[] = TELEMETRIA_GOOGLE_URL;
constexpr char TOKEN_GOOGLE_TELEMETRIA[]    = TELEMETRIA_GOOGLE_TOKEN;
constexpr uint32_t TEMPO_LIMITE_UPLOAD_MS = 60000;
// Comporta a URL temporária extensa devolvida pelo ContentService e os cabeçalhos HTTPS.
constexpr std::size_t TAMANHO_BUFFER_TRANSMISSAO_HTTP_BYTES = 4096;
constexpr std::size_t TAMANHO_BLOCO_UPLOAD_BYTES = 8192;
constexpr uint32_t INTERVALO_RELATORIO_UPLOAD_MS = 2000;
constexpr uint8_t MAXIMO_TENTATIVAS_UPLOAD = 4;
constexpr uint32_t ESPERA_INICIAL_NOVA_TENTATIVA_MS = 1000;

static_assert(INTERVALO_REGISTRO_TELEMETRIA_MS > 0);
static_assert(INTERVALO_EXPORTACAO_GOOGLE_MS >= 1000,
              "A exportação ao Google tem resolução de até 1 Hz");
static_assert(DURACAO_ARQUIVO_TELEMETRIA_MS >=
                  INTERVALO_REGISTRO_TELEMETRIA_MS,
              "A duração do CSV deve comportar pelo menos uma amostra");

}  // namespace configuracao
