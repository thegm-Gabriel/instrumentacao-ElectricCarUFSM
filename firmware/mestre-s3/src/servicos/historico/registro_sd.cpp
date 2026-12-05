// Coordena a fila de amostras, arquivos CSV recuperáveis e upload HTTPS em lote.
#include "nucleo/configuracao/i2c.h"
#include "nucleo/configuracao/tarefas.h"
#include "nucleo/memoria.h"
#include "servicos/historico/registro_sd.h"

#include "servicos/historico/backup_configuracao.h"
#include "servicos/historico/registro_autonomia.h"
#include "servicos/historico/upload_google.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gerenciadores/i2c.h"
#include "gerenciadores/sd.h"
#include "nucleo/configuracao/historico.h"
#include "nucleo/tempo.h"
#include "servicos/comunicacao/relogio_http.h"
#include "servicos/comunicacao/wifi_sessoes.h"
#include "servicos/manutencao/diagnostico.h"
#include "servicos/manutencao/supervisao.h"
#include "servicos/manutencao/ota.h"
#include "servicos/comunicacao/telemetria_uart.h"
#include "servicos/veiculo/controle.h"
#include "gerenciadores/uart.h"
#include "protocolo_comandos.h"
#include "dispositivos/saidas/gpio_veiculo.h"

namespace {
constexpr char ETIQUETA[] = "registro_telemetria";
constexpr char CABECALHO_CSV[] =
    "tempo_s,data_hora_brasilia,origem,velocidade_kmh,acelerador_pct,freio_pct,"
    "tensao_v,corrente_a,potencia_w,soc_pct,autonomia_km,distancia_km,odometro_km,"
    "aceleracao_x_ms2,aceleracao_y_ms2,aceleracao_z_ms2,aceleracao_longitudinal_ms2\n";
constexpr char CABECALHO_CSV_LEGADO[] =
    "tempo_sessao_ms,tensao_adc_bruta,aceleracao_x_bruta,aceleracao_y_bruta,"
    "aceleracao_z_bruta,giroscopio_x_bruto,giroscopio_y_bruto,giroscopio_z_bruto,"
    "aceleracao_x_g,aceleracao_y_g,aceleracao_z_g,aceleracao_x_ms2,"
    "aceleracao_y_ms2,aceleracao_z_ms2,giroscopio_x_graus_s,"
    "giroscopio_y_graus_s,giroscopio_z_graus_s,temperatura_mpu_c,mpu_ativo,"
    "mpu_calibrado,eixo_longitudinal_compativel,eixo_longitudinal_mpu,"
    "sentido_aceleracao,marcha,velocidade_kmh,aceleracao_ms2,aceleracao_g,"
    "acelerador_percentual,freio_percentual,tensao_pacote_v,corrente_a,"
    "carga_percentual,celula_1_v,celula_2_v,celula_3_v,celula_4_v,latitude,"
    "longitude,rumo_graus,distancia_1_cm,distancia_2_cm,distancia_3_cm,"
    "distancia_4_cm,distancia_5_cm,distancia_6_cm,distancia_7_cm,"
    "distancia_8_cm,potencia_w,autonomia_km,percurso_km,odometro_km,simulado\n";

enum class TipoComandoRegistro : uint8_t { Amostra, FecharArquivo, Autonomia, LimparCartao };

struct ComandoRegistro {
    uint32_t id_fechamento = 0;
    TipoComandoRegistro tipo = TipoComandoRegistro::Amostra;
    uint8_t operacao_autonomia = 0;
    uint32_t tempo_sessao_ms = 0;
    DadosTelemetriaVeiculo dados{};
};

struct ResultadoSincronizacao {
    uint32_t arquivos_total = 0;
    uint32_t arquivos_enviados = 0;
    uint32_t bytes_enviados = 0;
};

QueueHandle_t fila = nullptr;
SemaphoreHandle_t arquivo_pronto_para_upload = nullptr;
TaskHandle_t tarefa_registro_handle = nullptr;
TaskHandle_t tarefa_upload_handle = nullptr;
TaskHandle_t tarefa_historico_handle = nullptr;
FILE* arquivo_atual = nullptr;
uint32_t fim_csv_atual = 0;
char caminho_temporario[192]{};
char nome_final_atual[96]{};
uint32_t sessao = 0;
uint32_t sequencia_arquivo = 0;
uint32_t inicio_arquivo_ms = 0;
uint32_t linhas_sem_sincronizar = 0;
EstadoRegistroTelemetria estado{};
resposta_limpeza_sd_t limpeza_sd{};
portMUX_TYPE trava_estado = portMUX_INITIALIZER_UNLOCKED;
esp_err_t erro_preparacao_upload = ESP_OK;
uint32_t ultimo_id_fechamento = 0;

// Somente tarefa_registro acessa o arquivo de diagnóstico. Sem hooks de printf,
// alocações por mensagem ou gravações SD em callbacks de rede/interrupção.
char caminho_log[192]{};
uint32_t numero_log = 0;
uint32_t ultimo_log_ms = 0;
uint32_t ultimo_log_tarefas_ms = 0;
uint32_t repetir_log_ms = 0;
size_t bytes_log_sessao = 0;
bool log_limite_avisado = false;
ResumoSaudeSistema ultimo_log_saude{};
EstatisticasSensoresDiagnostico ultimos_log_sensores{};
EstatisticasTelemetria ultimo_log_telemetria{};
EstatisticasLinkTelemetria ultimo_log_equipe{};
EstatisticasLinkTelemetria ultimo_log_visitantes{};
ResumoWifi ultimo_log_wifi{};
SituacaoOta ultimo_log_ota{};
EstadoModuloSupervisionado ultimos_log_modulos[
    static_cast<unsigned>(ModuloSupervisionado::Quantidade)]{};
uint32_t ultimo_log_sincronizacoes = 0;
uint32_t ultimo_log_descartes = 0;
esp_err_t ultimo_log_erro_csv = ESP_OK;
DiagnosticoTarefas* tarefas_log = nullptr;
// Histórico curto em RAM; o escritor SD nunca roda na tarefa de telemetria.
struct AmostraHistorico {
    uint64_t ordem = 0;
    std::time_t horario = 0;
    uint32_t ms = 0;
    int64_t instante_us = 0;
    estado_controle_remoto_t controle{};
    bool rele = false;
    uint32_t causas = 0;
    uint32_t heap_interno = 0;
    uint32_t bloco_interno = 0;
    uint32_t psram = 0;
    uint32_t pilha_minima = 0;
    uint32_t erros_sensores = 0;
    uint32_t erros_i2c = 0;
    uint32_t erros_uart = 0;
    uint32_t falhas_ota = 0;
    uint32_t falhas_supervisao = 0;
    uint32_t falhas_telemetria = 0;
    uint32_t descartes_csv = 0;
    uint32_t wifi_desconexoes = 0;
    uint32_t link_equipe_invalidas = 0;
    uint32_t link_visitantes_invalidas = 0;
    int32_t wifi_erro = 0;
    uint32_t sat_equipe_idade_ms = 0;
    uint32_t sat_visitantes_idade_ms = 0;
    uint16_t sat_equipe_rtt_ms = 0;
    uint16_t sat_visitantes_rtt_ms = 0;
    uint8_t saude = 0;
    uint8_t sat_equipe_responde = 0;
    uint8_t sat_visitantes_responde = 0;
    uint8_t tarefas_atrasadas = 0;
    char tarefa_menor_pilha[24]{};
};

AmostraHistorico* amostras_historico = nullptr;
AmostraHistorico* historico_pendente = nullptr;
size_t capacidade_historico = 0;
size_t inicio_historico = 0;
size_t quantidade_historico = 0;
size_t quantidade_pendente = 0;
uint64_t ordem_amostra = 0;
uint64_t ordem_incidente_pendente = 0;
struct EventoRegistrado {
    int64_t instante_us;
    uint64_t ordem;
    EventoLogMestre tipo;
    int32_t codigo;
    int32_t valor;
    esp_err_t resultado;
};
constexpr size_t CAPACIDADE_EVENTOS = 64;
constexpr size_t EVENTOS_POR_LOTE = 16;
EventoRegistrado fila_eventos[CAPACIDADE_EVENTOS]{};
EventoRegistrado eventos_pendentes[EVENTOS_POR_LOTE]{};
portMUX_TYPE trava_eventos = portMUX_INITIALIZER_UNLOCKED;
uint64_t ordem_evento = 0;
uint64_t ordem_evento_confirmado = 0;
size_t inicio_eventos = 0;
size_t quantidade_eventos = 0;
size_t quantidade_eventos_pendentes = 0;
uint32_t eventos_descartados = 0;
uint32_t amostras_ram_descartadas = 0;
uint64_t ordem_historico_tentativa = 0;
bool historico_parcial_possivel = false;
SemaphoreHandle_t mutex_historico = nullptr;
StaticSemaphore_t memoria_mutex_historico{};
SemaphoreHandle_t mutex_leitura_sd = nullptr;
SemaphoreHandle_t mutex_catalogo_sd = nullptr;
StaticSemaphore_t memoria_mutex_leitura_sd{};
StaticSemaphore_t memoria_mutex_catalogo_sd{};
// A 400 kHz, 4 KiB ocupam cerca de 82 ms no SPI, antes dos comandos e buscas do cartão.
constexpr size_t TAMANHO_CACHE_ARQUIVOS_SD = 4 * 1024;
uint8_t* cache_arquivo_sd = nullptr;
char caminho_cache_sd[128]{};
uint32_t posicao_cache_sd = 0;
uint32_t tamanho_arquivo_cache_sd = 0;
uint32_t tamanho_fisico_cache_sd = 0;
size_t tamanho_cache_sd = 0;
FILE* arquivo_exportacao = nullptr;
int64_t ultimo_acesso_exportacao_ms = 0;
uint32_t proximo_byte_exportacao = 0;
constexpr int64_t VALIDADE_ABERTURA_EXPORTACAO_MS = 3000;

int fechar_leitura_cache() {
    if (!arquivo_exportacao) return 0;
    const int erro = std::fclose(arquivo_exportacao);
    arquivo_exportacao = nullptr;
    if (erro != 0)
        ESP_LOGW(ETIQUETA, "Falha ao fechar exportação %s: errno=%d", caminho_cache_sd, errno);
    return erro;
}
struct EntradaCatalogoSd {
    item_catalogo_arquivo_sd_t item;
    uint32_t ordem_no_cartao;
};
struct CacheCatalogoSd {
    EntradaCatalogoSd* entradas = nullptr;
    size_t quantidade = 0;
    size_t capacidade = 0;
    uint8_t categoria = 0;
    int64_t criado_ms = 0;
    bool valido = false;
    uint32_t geracao = 0;
    char busca[ARQUIVO_SD_NOME_MAX]{};
};
CacheCatalogoSd cache_catalogo;
DIR* diretorio_catalogo_sd = nullptr;
uint32_t geracao_catalogo_sd = 0;
esp_err_t criar_diretorio(const char* caminho);

class AcessoLeituraSd {
public:
    explicit AcessoLeituraSd(TickType_t espera = 0, SemaphoreHandle_t mutex = mutex_leitura_sd)
        : mutex_(mutex), adquirido_(mutex != nullptr && xSemaphoreTake(mutex, espera) == pdTRUE) {}
    ~AcessoLeituraSd() { if (adquirido_) xSemaphoreGive(mutex_); }
    bool adquirido() const { return adquirido_; }
private:
    SemaphoreHandle_t mutex_;
    bool adquirido_;
};

int fechar_diretorio_catalogo() {
    if (diretorio_catalogo_sd == nullptr) return 0;
    const int resultado = closedir(diretorio_catalogo_sd);
    diretorio_catalogo_sd = nullptr;
    return resultado;
}

void invalidar_catalogo() {
    ++geracao_catalogo_sd;
    fechar_diretorio_catalogo();
}

bool erro_de_comunicacao_sd(int erro) {
    return erro == EIO || erro == ENODEV || erro == ENXIO || erro == ETIMEDOUT;
}

dirent* ler_entrada_sd(DIR* diretorio, dirent& entrada) {
    // O cache de stat do readdir comum usa o caminho do último opendir do volume.
    dirent* lida = nullptr;
    errno = readdir_r(diretorio, &entrada, &lida);
    return lida;
}

bool cartao_disponivel_para_exportar() {
    portENTER_CRITICAL(&trava_estado);
    const bool disponivel = estado.cartao_disponivel && limpeza_sd.etapa != LIMPEZA_SD_EM_ANDAMENTO;
    portEXIT_CRITICAL(&trava_estado);
    return disponivel;
}

const char* diretorio_exportacao(uint8_t tipo) {
    switch (tipo) {
        case ARQUIVO_SD_LOGS: return configuracao::DIRETORIO_LOG_ESP;
        case ARQUIVO_SD_TELEMETRIA:
        case ARQUIVO_SD_TELEMETRIA_EM_GRAVACAO: return configuracao::DIRETORIO_TELEMETRIA;
        case ARQUIVO_SD_TELEMETRIA_ENVIADA: return configuracao::DIRETORIO_TELEMETRIA_ENVIADA;
        case ARQUIVO_SD_AUTONOMIA: return configuracao::DIRETORIO_AUTONOMIA;
        default: return nullptr;
    }
}

bool nome_exportavel(uint8_t tipo, const char* nome) {
    const size_t tamanho = std::strlen(nome);
    if (tipo == ARQUIVO_SD_AUTONOMIA) {
        if (tamanho <= 4 || tamanho >= AUTONOMIA_NOME_BYTES + 4 ||
            strcasecmp(nome + tamanho - 4, ".csv") != 0) return false;
        for (size_t i = 0; i < tamanho - 4; ++i)
            if (!autonomia_caractere_nome(nome[i])) return false;
        return true;
    }
    const bool log = tipo == ARQUIVO_SD_LOGS;
    const char* extensao = log ? ".log" : tipo == ARQUIVO_SD_TELEMETRIA_EM_GRAVACAO ? ".tmp" : ".csv";
    const size_t prefixo = log ? 4 : 11;
    if (tamanho <= prefixo + 4 || tamanho >= ARQUIVO_SD_NOME_MAX ||
        strncasecmp(nome, log ? "esp_" : "telemetria_", prefixo) != 0 ||
        strcasecmp(nome + tamanho - 4, extensao) != 0) return false;
    for (size_t i = prefixo; i < tamanho - 4; ++i) {
        const char c = nome[i];
        if (!(c >= '0' && c <= '9') && !(c >= 'a' && c <= 'z') &&
            !(c >= 'A' && c <= 'Z') && c != '_' && c != '-') return false;
    }
    return true;
}

bool corresponde_busca(const char* nome, const char* busca) {
    const size_t tamanho = std::strlen(busca);
    if (tamanho == 0) return true;
    for (; *nome != '\0'; ++nome)
        if (strncasecmp(nome, busca, tamanho) == 0) return true;
    return false;
}

bool guardar_entrada_catalogo(const item_catalogo_arquivo_sd_t& item) {
    if (cache_catalogo.quantidade == cache_catalogo.capacidade) {
        const size_t capacidade = std::max<size_t>(16, cache_catalogo.capacidade * 2);
        const size_t bytes = capacidade * sizeof(EntradaCatalogoSd);
        auto* memoria = heap_caps_realloc(cache_catalogo.entradas, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!memoria && capacidade <= 64)
            memoria = heap_caps_realloc(cache_catalogo.entradas, bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!memoria) return false;
        cache_catalogo.entradas = static_cast<EntradaCatalogoSd*>(memoria);
        cache_catalogo.capacidade = capacidade;
    }
    const size_t indice = cache_catalogo.quantidade++;
    cache_catalogo.entradas[indice] = {item, static_cast<uint32_t>(indice)};
    return true;
}

void copiar_pagina_catalogo(uint32_t indice, resposta_catalogo_arquivo_sd_t& catalogo) {
    for (size_t i = 0; i < ARQUIVO_SD_ITENS_POR_CONSULTA && indice < cache_catalogo.quantidade; ++i, ++indice)
        catalogo.itens[i] = cache_catalogo.entradas[indice].item;
}

bool montar_caminho_exportacao(char* caminho, size_t capacidade,
                               const char* diretorio, const char* nome) {
    const size_t tamanho_diretorio = std::strlen(diretorio);
    const size_t tamanho_nome = std::strlen(nome);
    if (tamanho_diretorio + tamanho_nome + 2 > capacidade) return false;
    std::memcpy(caminho, diretorio, tamanho_diretorio);
    caminho[tamanho_diretorio] = '/';
    std::memcpy(caminho + tamanho_diretorio + 1, nome, tamanho_nome + 1);
    return true;
}

void iniciar_sequencia_logs() {
    DIR* diretorio = opendir(configuracao::DIRETORIO_LOG_ESP);
    if (diretorio == nullptr) return;
    uint32_t maior = 0;
    dirent item{};
    while (dirent* entrada = ler_entrada_sd(diretorio, item)) {
        const char* nome = entrada->d_name;
        if (std::strlen(nome) != 16 || std::strncmp(nome, "esp_", 4) != 0 ||
            std::strcmp(nome + 12, ".log") != 0) continue;
        uint32_t numero = 0;
        bool valido = true;
        for (size_t i = 4; i < 12; ++i) {
            if (nome[i] < '0' || nome[i] > '9') {
                valido = false;
                break;
            }
            numero = numero * 10U + static_cast<uint32_t>(nome[i] - '0');
        }
        if (valido && numero > maior) maior = numero;
    }
    closedir(diretorio);
    numero_log = maior + 1U;
    if (numero_log == 0) numero_log = 1;
}

esp_err_t preparar_historico_no_arquivo(FILE* arquivo, uint32_t sessao_atual,
                                         uint64_t ordem_incidente,
                                         size_t amostras_esperadas,
                                         size_t eventos_esperados,
                                         bool* ja_gravado) {
    if (arquivo == nullptr || ja_gravado == nullptr) return ESP_ERR_INVALID_ARG;
    *ja_gravado = false;
    if (std::fseek(arquivo, 0, SEEK_END) != 0) return ESP_FAIL;
    const long tamanho_arquivo = std::ftell(arquivo);
    if (tamanho_arquivo < 0) return ESP_FAIL;
    // Só a cauda pode conter a tentativa anterior.
    constexpr long CAUDA_BUSCA_BYTES = 128L * 1024L;
    const long inicio_busca = tamanho_arquivo > CAUDA_BUSCA_BYTES
        ? tamanho_arquivo - CAUDA_BUSCA_BYTES : 0;
    char linha[768]{};
    if (inicio_busca != 0) {
        if (std::fseek(arquivo, inicio_busca - 1, SEEK_SET) != 0) return ESP_FAIL;
        const int anterior = std::fgetc(arquivo);
        if (anterior == EOF) return ESP_FAIL;
        if (anterior != '\n' &&
            std::fgets(linha, sizeof(linha), arquivo) == nullptr) return ESP_FAIL;
    } else if (std::fseek(arquivo, 0, SEEK_SET) != 0) {
        return ESP_FAIL;
    }
    long inicio_incompleto = -1;
    size_t amostras_validas = 0;
    size_t eventos_validos = 0;
    while (true) {
        const long posicao = std::ftell(arquivo);
        if (posicao < 0) return ESP_FAIL;
        if (std::fgets(linha, sizeof(linha), arquivo) == nullptr) break;
        unsigned sessao_lida = 0;
        unsigned long long ordem_lida = 0;
        if (std::sscanf(linha,
                "HIST_INICIO sessao=%8x incidente_ordem=%llu",
                &sessao_lida, &ordem_lida) == 2 &&
            sessao_lida == sessao_atual && ordem_lida == ordem_incidente) {
            inicio_incompleto = posicao;
            amostras_validas = 0;
            eventos_validos = 0;
        } else if (inicio_incompleto >= 0 &&
                   std::strncmp(linha, "HIST ordem=", 11) == 0 &&
                   std::strchr(linha, '\n') != nullptr) {
            amostras_validas++;
        } else if (inicio_incompleto >= 0 &&
                   std::strncmp(linha, "EVENTO_LOG ", 11) == 0 &&
                   std::strchr(linha, '\n') != nullptr) {
            eventos_validos++;
        } else if (inicio_incompleto >= 0 &&
                   std::sscanf(linha, "HIST_FIM incidente_ordem=%llu",
                               &ordem_lida) == 1 &&
                    ordem_lida == ordem_incidente && std::strchr(linha, '\n') != nullptr) {
            if (amostras_validas == amostras_esperadas && eventos_validos == eventos_esperados) {
                *ja_gravado = true;
                inicio_incompleto = -1;
            }
        }
    }
    if (std::ferror(arquivo)) return ESP_FAIL;
    if (inicio_incompleto >= 0 &&
        ftruncate(fileno(arquivo), static_cast<off_t>(inicio_incompleto)) != 0) {
        return ESP_FAIL;
    }
    return std::fseek(arquivo, 0, SEEK_END) == 0 ? ESP_OK : ESP_FAIL;
}

void preparar_lote_eventos() {
    if (mutex_historico == nullptr || xSemaphoreTake(mutex_historico, 0) != pdTRUE) return;
    if (quantidade_eventos_pendentes == 0) {
        portENTER_CRITICAL(&trava_eventos);
        size_t total = 0;
        int64_t primeiro_us = 0;
        int64_t ultimo_us = 0;
        if (quantidade_eventos != 0) {
            primeiro_us = fila_eventos[inicio_eventos].instante_us;
            const int64_t limite = primeiro_us + configuracao::JANELA_AGRUPAR_EVENTOS_MS * 1000LL;
            while (total < quantidade_eventos && total < EVENTOS_POR_LOTE) {
                const auto& evento = fila_eventos[(inicio_eventos + total) % CAPACIDADE_EVENTOS];
                if (evento.instante_us > limite) break;
                ultimo_us = evento.instante_us;
                ++total;
            }
            if (esp_timer_get_time() - ultimo_us < configuracao::JANELA_CONTEXTO_EVENTO_MS * 1000LL)
                total = 0;
        }
        for (size_t i = 0; i < total; ++i)
            eventos_pendentes[i] = fila_eventos[(inicio_eventos + i) % CAPACIDADE_EVENTOS];
        inicio_eventos = (inicio_eventos + total) % CAPACIDADE_EVENTOS;
        quantidade_eventos -= total;
        portEXIT_CRITICAL(&trava_eventos);
        if (total != 0) {
            quantidade_pendente = 0;
            const auto janela = configuracao::JANELA_CONTEXTO_EVENTO_MS * 1000LL;
            for (size_t i = 0; i < quantidade_historico; ++i) {
                const auto& amostra = amostras_historico[(inicio_historico + i) % capacidade_historico];
                if (amostra.instante_us >= primeiro_us - janela &&
                    amostra.instante_us <= ultimo_us + janela)
                    historico_pendente[quantidade_pendente++] = amostra;
            }
            ordem_incidente_pendente = eventos_pendentes[0].ordem;
            quantidade_eventos_pendentes = total;
        }
    }
    xSemaphoreGive(mutex_historico);
}

const char* nome_evento(EventoLogMestre tipo) {
    switch (tipo) {
        case EventoLogMestre::Sistema: return "sistema";
        case EventoLogMestre::PedidoParada: return "parada_pedido";
        case EventoLogMestre::ResultadoParada: return "parada_resultado";
        case EventoLogMestre::PedidoRearme: return "rearme_pedido";
        case EventoLogMestre::ResultadoRearme: return "rearme_resultado";
        case EventoLogMestre::ArmamentoAutomatico: return "armamento_automatico";
        case EventoLogMestre::ArmamentoExpirado: return "armamento_expirado";
        case EventoLogMestre::ReleCorte: return "rele_corte";
        case EventoLogMestre::ReleLiberado: return "rele_liberado";
        case EventoLogMestre::DacFalha: return "dac_falha";
        case EventoLogMestre::DacCortePorEspera: return "dac_corte_por_espera";
        case EventoLogMestre::AjusteControle: return "ajuste_controle";
        case EventoLogMestre::AjusteCalibracao: return "ajuste_calibracao";
        case EventoLogMestre::Configuracao: return "configuracao_mestre";
    }
    return "desconhecido";
}

size_t copiar_eventos_criticos(EventoRegistrado* destino, size_t capacidade) {
    size_t total = 0;
    portENTER_CRITICAL(&trava_eventos);
    for (size_t i = 0; i < quantidade_eventos && total < capacidade; ++i) {
        const auto& evento = fila_eventos[(inicio_eventos + i) % CAPACIDADE_EVENTOS];
        if (evento.ordem > ordem_evento_confirmado &&
            evento.tipo >= EventoLogMestre::PedidoParada &&
            evento.tipo <= EventoLogMestre::DacCortePorEspera) destino[total++] = evento;
    }
    portEXIT_CRITICAL(&trava_eventos);
    return total;
}

void escrever_evento(FILE* arquivo, const char* prefixo, const EventoRegistrado& evento) {
    const bool corte = evento.tipo == EventoLogMestre::ReleCorte;
    char brasilia[32] = "indisponivel";
    const auto utc = relogio_utc_obter();
    if (utc > 0 && evento.instante_us > 0) {
        const auto idade_s = (esp_timer_get_time() - evento.instante_us) / 1000000;
        relogio_formatar_brasilia(utc - idade_s, brasilia, sizeof(brasilia));
    }
    std::fprintf(arquivo, "%s ordem=%llu us=%" PRId64
        " brasilia=%s tipo=%s codigo=%" PRId32 " valor=%" PRId32 " resultado=%s%s%s\n",
        prefixo, static_cast<unsigned long long>(evento.ordem), evento.instante_us,
        brasilia, nome_evento(evento.tipo), evento.codigo, evento.valor, esp_err_to_name(evento.resultado),
        corte ? " motivo=" : "",
        corte ? saidas_veiculo_descrever_corte(static_cast<uint8_t>(evento.codigo)) : "");
}

int registrar_diagnostico_esp() {
    const uint32_t instante = tempo_monotonico::agora_ms32();
    if (repetir_log_ms != 0 && static_cast<int32_t>(instante - repetir_log_ms) < 0) return 0;
    if (ultimo_log_ms != 0 && instante - ultimo_log_ms < 1000) return 0;
    if (tarefa_historico_handle == nullptr) preparar_lote_eventos();
    bool ha_historico_pendente = historico_parcial_possivel;
    if (mutex_historico != nullptr &&
        xSemaphoreTake(mutex_historico, pdMS_TO_TICKS(10)) == pdTRUE) {
        ha_historico_pendente |= quantidade_eventos_pendentes != 0;
        xSemaphoreGive(mutex_historico);
    }
    EventoRegistrado eventos_previos[EVENTOS_POR_LOTE];
    const size_t quantidade_previa = ha_historico_pendente ? 0 :
        copiar_eventos_criticos(eventos_previos, EVENTOS_POR_LOTE);
    if (ultimo_log_ms != 0 && !ha_historico_pendente && quantidade_previa == 0 &&
        instante - ultimo_log_ms < configuracao::INTERVALO_LOG_ESP_MS) return 0;
    if (bytes_log_sessao >= configuracao::LIMITE_LOG_ESP_POR_SESSAO &&
        !ha_historico_pendente && quantidade_previa == 0) {
        if (!log_limite_avisado) ESP_LOGW(ETIQUETA, "Limite do log ESP nesta sessão atingido; CSV continua ativo");
        log_limite_avisado = true;
        return 0;
    }
    const auto saude = servico_diagnostico_obter_resumo();
    if (!saude.valido && !ha_historico_pendente && quantidade_previa == 0) return 0;
    const auto registro = servico_registro_telemetria_obter_estado();
    const auto sensores = servico_diagnostico_obter_sensores();
    const auto telemetria = servico_telemetria_obter_estatisticas();
    const auto equipe = servico_telemetria_obter_estatisticas_link(
        SateliteTelemetria::Equipe);
    const auto visitantes = servico_telemetria_obter_estatisticas_link(
        SateliteTelemetria::Visitantes);
    const auto wifi = servico_wifi_obter_resumo();
    const auto ota = servico_ota_obter_situacao();
    EstadoModuloSupervisionado modulos[
        static_cast<unsigned>(ModuloSupervisionado::Quantidade)]{};
    bool falha_supervisao_nova = false;
    bool modulo_grave = false;
    for (unsigned i = 0; i < static_cast<unsigned>(ModuloSupervisionado::Quantidade); ++i) {
        modulos[i] = servico_supervisao_obter_estado(static_cast<ModuloSupervisionado>(i));
        const auto& anterior = ultimos_log_modulos[i];
        falha_supervisao_nova |= modulos[i].falhas_detectadas > anterior.falhas_detectadas ||
            modulos[i].recuperacoes_com_falha > anterior.recuperacoes_com_falha ||
            (modulos[i].ultimo_resultado != ESP_OK &&
             modulos[i].ultimo_resultado != anterior.ultimo_resultado) ||
            (modulos[i].atrasado && !anterior.atrasado);
        modulo_grave |= modulos[i].atrasado || modulos[i].em_recuperacao;
    }
    const bool falha_sensor_nova =
        ((saude.causas_ativas & ~ultimo_log_saude.causas_ativas) & CausaSaudeSensor) != 0 ||
        sensores.persistencia_odometro.total >
            ultimos_log_sensores.persistencia_odometro.total;
    const bool falha_link_nova =
        telemetria.pacotes_com_falha > ultimo_log_telemetria.pacotes_com_falha ||
        equipe.confirmacoes_invalidas > ultimo_log_equipe.confirmacoes_invalidas ||
        visitantes.confirmacoes_invalidas > ultimo_log_visitantes.confirmacoes_invalidas ||
        (ultimo_log_equipe.respondeu && !equipe.respondeu) ||
        (ultimo_log_visitantes.respondeu && !visitantes.respondeu);
    const bool falha_wifi_nova =
        wifi.desconexoes_inesperadas > ultimo_log_wifi.desconexoes_inesperadas ||
        (wifi.ultimo_erro != ESP_OK && wifi.ultimo_erro != ultimo_log_wifi.ultimo_erro) ||
        (ultimo_log_wifi.conectado && !wifi.conectado && wifi.sessao_em_andamento);
    const bool falha_ota_nova =
        ota.falhas > ultimo_log_ota.falhas ||
        (ota.ultimo_erro != ESP_OK && ota.ultimo_erro != ultimo_log_ota.ultimo_erro) ||
        (ota.estado == EstadoServicoOta::Falha &&
         ultimo_log_ota.estado != EstadoServicoOta::Falha) ||
        (ota.equipe.estado == EstadoOtaSatelite::Falha &&
         ultimo_log_ota.equipe.estado != EstadoOtaSatelite::Falha) ||
        (ota.equipe.ultimo_erro != ESP_OK &&
         ota.equipe.ultimo_erro != ultimo_log_ota.equipe.ultimo_erro) ||
        (ota.visitantes.estado == EstadoOtaSatelite::Falha &&
         ultimo_log_ota.visitantes.estado != EstadoOtaSatelite::Falha) ||
        (ota.visitantes.ultimo_erro != ESP_OK &&
         ota.visitantes.ultimo_erro != ultimo_log_ota.visitantes.ultimo_erro);
    const bool falha_registro_nova =
        registro.amostras_descartadas > ultimo_log_descartes ||
        (registro.ultimo_erro != ESP_OK && registro.ultimo_erro != ultimo_log_erro_csv) ||
        (registro.sincronizacoes_finalizadas > ultimo_log_sincronizacoes &&
         registro.ultimo_resultado_sincronizacao != ESP_OK);
    const bool falha_saude_nova =
        (saude.causas_ativas & ~ultimo_log_saude.causas_ativas) != 0 ||
        saude.erros_uart > ultimo_log_saude.erros_uart ||
        saude.descartes_uart > ultimo_log_saude.descartes_uart ||
        saude.falhas_ota > ultimo_log_saude.falhas_ota ||
        saude.falhas_supervisao > ultimo_log_saude.falhas_supervisao;
    const bool falha_nova = falha_saude_nova || falha_sensor_nova ||
        falha_link_nova || falha_wifi_nova || falha_ota_nova ||
        falha_supervisao_nova || falha_registro_nova;
    const uint32_t causas_graves = CausaSaudeHeapCritico |
        CausaSaudePilhaCritica | CausaSaudeSupervisao;
    const bool grave = saude.estado == EstadoSaudeSistema::Falha ||
        (saude.causas_ativas & causas_graves) != 0 || modulo_grave;
    FILE* arquivo = nullptr;
    bool novo = caminho_log[0] == '\0';
    int erro_gravacao = 0;
    errno = 0;
    if (!novo) {
        struct stat info{};
        if (stat(caminho_log, &info) != 0) goto falhou;
        novo = !historico_parcial_possivel &&
            static_cast<size_t>(info.st_size) >= configuracao::TAMANHO_SEGMENTO_LOG_ESP;
    }
    if (novo) {
        if (criar_diretorio(configuracao::DIRETORIO_LOG_ESP) != ESP_OK) goto falhou;
        // Exclusivo: um identificador de sessão repetido nunca sobrescreve logs.
        for (unsigned tentativa = 0; tentativa < 32 && arquivo == nullptr; ++tentativa) {
            std::snprintf(caminho_log, sizeof(caminho_log), "%s/esp_%08" PRIu32 ".log",
                          configuracao::DIRETORIO_LOG_ESP, numero_log++);
            arquivo = std::fopen(caminho_log, "wx");
            if (arquivo == nullptr && errno != EEXIST) break;
        }
    } else {
        arquivo = std::fopen(caminho_log, "a+");
    }
    if (arquivo == nullptr) goto falhou;
    // Em modo append, a posição inicial do stream pode ser zero. Posiciona
    // explicitamente no fim para contabilizar só os bytes deste registro.
    if (std::fseek(arquivo, 0, SEEK_END) != 0) goto falhou;
    {
        size_t lote_historico = 0;
        size_t lote_eventos = 0;
        uint64_t ordem_incidente = 0;
        portENTER_CRITICAL(&trava_eventos);
        const uint32_t incidentes_perdidos = eventos_descartados;
        portEXIT_CRITICAL(&trava_eventos);
        if (mutex_historico != nullptr &&
            xSemaphoreTake(mutex_historico, pdMS_TO_TICKS(10)) == pdTRUE) {
            lote_historico = quantidade_pendente;
            lote_eventos = quantidade_eventos_pendentes;
            ordem_incidente = ordem_incidente_pendente;
            xSemaphoreGive(mutex_historico);
        }
        bool historico_ja_gravado = false;
        if (lote_eventos > 0 && !novo && historico_parcial_possivel &&
            ordem_historico_tentativa == ordem_incidente &&
            preparar_historico_no_arquivo(arquivo, sessao,
                                          ordem_incidente, lote_historico, lote_eventos,
                                          &historico_ja_gravado) != ESP_OK) {
            goto falhou;
        }
        const long inicio = std::ftell(arquivo);
        if (novo) {
            esp_chip_info_t chip{};
            esp_chip_info(&chip);
            uint32_t flash = 0;
            (void)esp_flash_get_size(nullptr, &flash);
            const auto* app = esp_app_get_description();
            std::fprintf(arquivo, "BOOT sessao=%08" PRIx32 " reset=%d firmware=%s idf=%s cores=%u revisao=%u flash_bytes=%" PRIu32 "\n",
                         sessao, static_cast<int>(esp_reset_reason()), app->version,
                         esp_get_idf_version(), chip.cores, chip.revision, flash);
            std::fprintf(arquivo, "Tempos em ms desde boot (eventos em us); EVENTO_PREVIO registra a ocorrência antes do contexto; EVENTO_LOG repete sua ordem no lote. brasilia=indisponivel ate resposta HTTPS Date. Log estruturado, sem credenciais.\n");
        }
        for (size_t j = 0; j < quantidade_previa; ++j)
            escrever_evento(arquivo, "EVENTO_PREVIO", eventos_previos[j]);
        if (lote_eventos > 0 && !historico_ja_gravado) {
            ordem_historico_tentativa = ordem_incidente;
            historico_parcial_possivel = true;
            const int64_t primeiro_us = eventos_pendentes[0].instante_us;
            std::fprintf(arquivo, "HIST_INICIO sessao=%08" PRIx32
                         " incidente_ordem=%llu amostras=%u eventos=%u\n", sessao,
                         static_cast<unsigned long long>(ordem_incidente),
                         static_cast<unsigned>(lote_historico), static_cast<unsigned>(lote_eventos));
            size_t i = 0, j = 0;
            while (i < lote_historico || j < lote_eventos) {
                if (j < lote_eventos && (i == lote_historico ||
                    eventos_pendentes[j].instante_us < historico_pendente[i].instante_us)) {
                    escrever_evento(arquivo, "EVENTO_LOG", eventos_pendentes[j++]);
                    continue;
                }
                const auto& h = historico_pendente[i++];
                char brasilia[32] = "indisponivel";
                relogio_formatar_brasilia(h.horario, brasilia, sizeof(brasilia));
                std::fprintf(arquivo,
                    "HIST ordem=%llu delta_ms=%" PRId64 " ms=%" PRIu32
                    " brasilia=%s saude=%u causas=0x%" PRIx32
                    " heap=%" PRIu32 " bloco=%" PRIu32 " psram=%" PRIu32
                    " pilha=%" PRIu32 " tarefa_pilha=%s sensores=%" PRIu32
                    " i2c=%" PRIu32 " uart=%" PRIu32 " ota=%" PRIu32
                    " supervisao=%" PRIu32 " telemetria=%" PRIu32
                    " csv_descartes=%" PRIu32 " wifi_desconexoes=%" PRIu32
                    " wifi_erro=%" PRId32 " equipe=%u/%" PRIu32 "/%u/%" PRIu32
                    " visitantes=%u/%" PRIu32 "/%u/%" PRIu32
                    " tarefas_atrasadas=%u controle=%u bloqueios=0x%02x pedal_mv=%u dac_mv=%u"
                    " rele=%d marcha=%u vel_centesimos=%" PRIu32 "\n",
                    static_cast<unsigned long long>(h.ordem),
                    (h.instante_us - primeiro_us) / 1000, h.ms,
                    brasilia, static_cast<unsigned>(h.saude),
                    h.causas, h.heap_interno, h.bloco_interno, h.psram,
                    h.pilha_minima, h.tarefa_menor_pilha, h.erros_sensores,
                    h.erros_i2c, h.erros_uart, h.falhas_ota,
                    h.falhas_supervisao, h.falhas_telemetria,
                    h.descartes_csv, h.wifi_desconexoes, h.wifi_erro,
                    static_cast<unsigned>(h.sat_equipe_responde),
                    h.sat_equipe_idade_ms,
                    static_cast<unsigned>(h.sat_equipe_rtt_ms),
                    h.link_equipe_invalidas,
                    static_cast<unsigned>(h.sat_visitantes_responde),
                    h.sat_visitantes_idade_ms,
                    static_cast<unsigned>(h.sat_visitantes_rtt_ms),
                    h.link_visitantes_invalidas,
                    static_cast<unsigned>(h.tarefas_atrasadas),
                    h.controle.estado_operacao, h.controle.bloqueios, h.controle.tensao_pedal_mv,
                    h.controle.tensao_dac_mv, h.rele, h.controle.faixa_marcha_fisica,
                    h.controle.velocidade_medida_centesimos_kmh);
            }
            std::fprintf(arquivo, "HIST_FIM incidente_ordem=%llu\n",
                         static_cast<unsigned long long>(ordem_incidente));
        }
        const uint32_t descartadas_ram = __atomic_load_n(
            &amostras_ram_descartadas, __ATOMIC_RELAXED);
        if (incidentes_perdidos != 0 || descartadas_ram != 0) {
            std::fprintf(arquivo, "HIST_LIMITES incidentes_sem_lote=%" PRIu32
                         " amostras_ram_descartadas=%" PRIu32 "\n",
                         incidentes_perdidos, descartadas_ram);
        }
        if (novo || lote_eventos != 0 || quantidade_previa == 0) {
            char brasilia[32] = "indisponivel";
            relogio_formatar_brasilia(relogio_utc_obter(), brasilia, sizeof(brasilia));
            std::fprintf(arquivo, "TEMPO brasilia=%s ms=%" PRIu32 " arquivo_ordem=%" PRIu32 "\n",
                         brasilia, instante, numero_log - 1U);
            if (falha_nova) {
                std::fprintf(arquivo,
                    "EVENTO falha=1 grave=%d saude=%d sensor=%d link=%d wifi=%d ota=%d supervisao=%d registro=%d janela_ms=%" PRIu32 "\n",
                    grave, falha_saude_nova, falha_sensor_nova, falha_link_nova,
                    falha_wifi_nova, falha_ota_nova, falha_supervisao_nova,
                    falha_registro_nova, grave
                        ? configuracao::JANELA_LOG_FALHA_GRAVE_MS
                        : configuracao::JANELA_LOG_FALHA_MS);
            }
            std::fprintf(arquivo, "ESTADO ms=%" PRIu32 " saude=%s causas=0x%" PRIx32 " interno=%" PRIu32 " bloco=%" PRIu32 " interno_min=%" PRIu32 " bloco_min=%" PRIu32 " psram=%" PRIu32 " psram_bloco=%" PRIu32 " psram_min=%" PRIu32 " psram_bloco_min=%" PRIu32 " heap_min=%" PRIu32 " pilha_min=%" PRIu32 " tarefa_pilha=%s dma=%u dma_bloco=%u\n",
                         instante, servico_diagnostico_nome_estado(saude.estado), saude.causas_ativas,
                         saude.heap_interno_livre, saude.maior_bloco_heap_interno,
                         saude.menor_heap_interno_livre,
                         saude.menor_maior_bloco_heap_interno, saude.psram_livre,
                         saude.maior_bloco_psram, saude.menor_psram_livre,
                         saude.menor_maior_bloco_psram,
                         saude.menor_heap_livre, saude.bytes_pilha_livres,
                         saude.tarefa_menor_pilha,
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)),
                         static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA)));
            std::fprintf(arquivo, "ERROS sensores=%" PRIu32 " i2c=%" PRIu32 " uart=%" PRIu32 " descartes_uart=%" PRIu32 " ota=%" PRIu32 " supervisao=%" PRIu32 " csv=%s descartes_csv=%" PRIu32 "\n",
                         saude.erros_sensores, saude.erros_i2c, saude.erros_uart, saude.descartes_uart,
                         saude.falhas_ota, saude.falhas_supervisao, esp_err_to_name(registro.ultimo_erro), registro.amostras_descartadas);
            const auto controle = servico_controle_remoto_obter_estatisticas_ciclo();
            std::fprintf(arquivo, "CONTROLE maior_ciclo_us=%" PRId64 " maior_intervalo_us=%" PRId64
                         " ciclos_acima_periodo=%" PRIu32 "\n", controle.maior_duracao_us,
                         controle.maior_intervalo_us, controle.ciclos_acima_do_periodo);
            std::fprintf(arquivo, "UART_TELEMETRIA substituidas_equipe=%" PRIu32
                         " substituidas_visitantes=%" PRIu32 "\n",
                         gerenciador_uart_obter_estatisticas(DestinoUart::Equipe).telemetrias_substituidas,
                         gerenciador_uart_obter_estatisticas(DestinoUart::Visitantes).telemetrias_substituidas);
            std::fprintf(arquivo, "UPLOAD ativo=%d confirmando=%d concluidos=%" PRIu32 "/%" PRIu32
                         " pendentes=%" PRIu32 " bytes=%" PRIu32 "/%" PRIu32
                         " taxa_b_s=%" PRIu32 " eta_s=%" PRIu32 " ultimo=%s wifi=%d rssi=%d\n",
                         registro.sincronizacao_em_andamento, registro.aguardando_confirmacao_upload,
                         registro.arquivos_upload_concluidos, registro.arquivos_upload_total,
                         registro.arquivos_pendentes, registro.arquivo_atual_bytes_enviados,
                         registro.arquivo_atual_bytes_total, registro.velocidade_upload_bytes_s,
                         registro.tempo_restante_upload_s,
                         esp_err_to_name(registro.ultimo_resultado_sincronizacao),
                         saude.wifi_conectado, saude.wifi_rssi_dbm);
            std::fprintf(arquivo,
                "SAT equipe_responde=%d visitante_responde=%d equipe_latencia_ms=%" PRIu32
                " visitante_latencia_ms=%" PRIu32 " equipe_seq=%u visitante_seq=%u"
                " equipe_ack=%" PRIu32 " visitante_ack=%" PRIu32
                " equipe_invalidas=%" PRIu32 " visitante_invalidas=%" PRIu32 "\n",
                saude.equipe_respondendo, saude.visitantes_respondendo,
                saude.latencia_equipe_ms, saude.latencia_visitantes_ms,
                static_cast<unsigned>(equipe.ultima_sequencia_confirmada),
                static_cast<unsigned>(visitantes.ultima_sequencia_confirmada),
                equipe.confirmacoes_recebidas, visitantes.confirmacoes_recebidas,
                equipe.confirmacoes_invalidas, visitantes.confirmacoes_invalidas);
            std::fprintf(arquivo,
                "OTA mestre=%s ultimo=%s falhas=%" PRIu32 " equipe=%s equipe_erro=%s"
                " visitantes=%s visitantes_erro=%s\n",
                servico_ota_nome_estado(ota.estado), esp_err_to_name(ota.ultimo_erro),
                ota.falhas, servico_ota_nome_estado_satelite(ota.equipe.estado),
                esp_err_to_name(ota.equipe.ultimo_erro),
                servico_ota_nome_estado_satelite(ota.visitantes.estado),
                esp_err_to_name(ota.visitantes.ultimo_erro));
            const bool detalhes = novo || ha_historico_pendente || ultimo_log_ms == 0 ||
                instante - ultimo_log_tarefas_ms >= configuracao::INTERVALO_LOG_ESP_MS;
            if (detalhes) {
                const auto retrato = servico_diagnostico_obter_retrato();
                std::fprintf(arquivo,
                    "SENSORES adc=%s/%" PRIu32 "/%" PRIu32 " mpu=%s/%" PRIu32 "/%" PRIu32
                    " encoder=%s/%" PRIu32 "/%" PRIu32 " ina228=%s/%" PRIu32 "/%" PRIu32
                    " odometro_nvs=%s/%" PRIu32 "/%" PRIu32 "\n",
                    esp_err_to_name(sensores.adc.ultimo_erro), sensores.adc.total,
                    sensores.adc.consecutivos,
                    esp_err_to_name(sensores.mpu6050.ultimo_erro), sensores.mpu6050.total,
                    sensores.mpu6050.consecutivos,
                    esp_err_to_name(sensores.encoder.ultimo_erro), sensores.encoder.total,
                    sensores.encoder.consecutivos,
                    esp_err_to_name(sensores.ina228.ultimo_erro), sensores.ina228.total,
                    sensores.ina228.consecutivos,
                    esp_err_to_name(sensores.persistencia_odometro.ultimo_erro),
                    sensores.persistencia_odometro.total,
                    sensores.persistencia_odometro.consecutivos);
                std::fprintf(arquivo,
                    "WIFI ativo=%d conectado=%d sessao=%d ultimo=%s motivo_desconexao=%" PRId32
                    " tentativas=%" PRIu32 " desconexoes_inesperadas=%" PRIu32 "\n",
                    wifi.radio_ativo, wifi.conectado, wifi.sessao_em_andamento,
                    esp_err_to_name(wifi.ultimo_erro), wifi.ultimo_motivo_desconexao,
                    wifi.tentativas_conexao, wifi.desconexoes_inesperadas);
                const auto i2c = gerenciador_i2c_obter_estatisticas();
                std::fprintf(arquivo,
                    "FALHA_CONTEXTO i2c_ultimo=%s i2c_erros=%" PRIu32
                    " i2c_enderecos_ausentes=%" PRIu32 " i2c_esperas_expiradas=%" PRIu32
                    " i2c_timeouts_transferencia=%" PRIu32 " telemetria_falhas=%" PRIu32
                    " encoder_esq_erros=%" PRIu32 " encoder_dir_erros=%" PRIu32
                    " odometro_validacao=%" PRIu32 " odometro_divergencias=%" PRIu32
                    " i2c_hz=%" PRIu32 " i2c_dac_adiamentos=%" PRIu32 "\n",
                    esp_err_to_name(i2c.ultimo_erro), i2c.erros, i2c.enderecos_ausentes,
                    i2c.esperas_expiradas, i2c.timeouts_transferencia,
                    retrato.telemetria.pacotes_com_falha,
                    retrato.encoder_esquerdo.erros_leitura,
                    retrato.encoder_direito.erros_leitura,
                    retrato.odometro.erros_validacao,
                    retrato.odometro.divergencias_detectadas, configuracao::FREQUENCIA_I2C_HZ,
                    i2c.adiamentos_dac);
                const auto& dac = i2c.ultima_falha_dac;
                if (dac.instante_us != 0) {
                    std::fprintf(arquivo,
                        "DAC_I2C_ULTIMA_FALHA ms=%" PRId64 " fase=transferencia erro=%s espera_us=%" PRId64 "\n",
                        dac.instante_us / 1000, esp_err_to_name(dac.erro), dac.espera_us);
                }
                const auto& adiado = i2c.ultimo_adiamento_dac;
                if (adiado.instante_us != 0) {
                    std::fprintf(arquivo,
                        "DAC_I2C_ULTIMO_ADIAMENTO ms=%" PRId64 " ocupante=0x%02x ocupacao_us=%" PRId64 "\n",
                        adiado.instante_us / 1000, static_cast<unsigned>(adiado.endereco_ocupante),
                        adiado.ocupacao_us);
                }
                std::fprintf(arquivo,
                    "SAT_DETALHE equipe_idade_ms=%" PRIu32 " equipe_latencia_max_ms=%" PRIu32
                    " visitantes_idade_ms=%" PRIu32 " visitantes_latencia_max_ms=%" PRIu32
                    " pacotes_gerados=%" PRIu32
                    " pacotes_falhos=%" PRIu32 "\n",
                    equipe.idade_ultima_confirmacao_ms, equipe.maior_latencia_ms,
                    visitantes.idade_ultima_confirmacao_ms,
                    visitantes.maior_latencia_ms,
                    telemetria.pacotes_gerados, telemetria.pacotes_com_falha);
            }
            for (unsigned i = 0; i < static_cast<unsigned>(ModuloSupervisionado::Quantidade); ++i) {
                const auto& modulo = modulos[i];
                if (!modulo.registrado) continue;
                if (!detalhes && !modulo.atrasado && !modulo.em_recuperacao &&
                    modulo.ultimo_resultado == ESP_OK) continue;
                std::fprintf(arquivo, "SUP %s fase=%s idade_ms=%" PRIu32 " limite_ms=%" PRIu32 " atrasado=%d recuperando=%d falhas=%" PRIu32 " ultimo=%s\n",
                             modulo.nome, modulo.fase, modulo.idade_ultimo_pulso_ms,
                             modulo.tempo_limite_ms, modulo.atrasado, modulo.em_recuperacao,
                             modulo.falhas_detectadas, esp_err_to_name(modulo.ultimo_resultado));
            }
            bool tarefas_coletadas = false;
            if (falha_nova && tarefas_log != nullptr) {
                servico_diagnostico_obter_tarefas(tarefas_log);
                tarefas_coletadas = true;
                for (size_t i = 0; i < tarefas_log->quantidade; ++i) {
                    const auto& t = tarefas_log->tarefas[i];
                    if ((t.pilha_reservada_bytes == 0 ||
                         t.pilha_minima_livre_bytes >= 512) && t.estado < 4) continue;
                    std::fprintf(arquivo,
                        "T_ALERTA %s id=%" PRIu32 " estado=%u pilha_livre_min=%" PRIu32
                        " cpu_decimos=%u\n", t.nome, t.identificador, t.estado,
                        t.pilha_minima_livre_bytes, t.cpu_decimos);
                }
            }
            if (novo || ultimo_log_tarefas_ms == 0 ||
                instante - ultimo_log_tarefas_ms >= configuracao::INTERVALO_LOG_ESP_MS ||
                (falha_nova && instante - ultimo_log_tarefas_ms >= 15000)) {
                if (tarefas_log != nullptr) {
                    if (!tarefas_coletadas) servico_diagnostico_obter_tarefas(tarefas_log);
                    std::fprintf(arquivo, "TAREFAS valido=%d coleta_ms=%llu quantidade=%u\n", tarefas_log->valido,
                                 static_cast<unsigned long long>(tarefas_log->coletado_em_ms), static_cast<unsigned>(tarefas_log->quantidade));
                    for (size_t i = 0; i < tarefas_log->quantidade; ++i) {
                        const auto& t = tarefas_log->tarefas[i];
                        std::fprintf(arquivo, "T %s id=%" PRIu32 " nucleo=%d prioridade=%" PRIu32 " estado=%u pilha=%" PRIu32 " livre_min=%" PRIu32 " cpu_decimos=%u cpu_valida=%d\n",
                                     t.nome, t.identificador, t.nucleo, t.prioridade, t.estado,
                                     t.pilha_reservada_bytes, t.pilha_minima_livre_bytes, t.cpu_decimos, t.cpu_valida);
                    }
                } else {
                    std::fprintf(arquivo, "TAREFAS indisponivel: sem PSRAM para retrato\n");
                }
                ultimo_log_tarefas_ms = instante;
            }
        }
        const long fim = std::ftell(arquivo);
        if (inicio < 0 || fim < inicio || std::ferror(arquivo) ||
            std::fflush(arquivo) != 0 || fsync(fileno(arquivo)) != 0) {
            erro_gravacao = errno != 0 ? errno : EIO;
        }
        if (std::fclose(arquivo) != 0 && erro_gravacao == 0) erro_gravacao = errno != 0 ? errno : EIO;
        arquivo = nullptr;
        if (erro_gravacao != 0) goto falhou;
        bytes_log_sessao += static_cast<size_t>(fim - inicio);
        if (quantidade_previa != 0)
            ordem_evento_confirmado = eventos_previos[quantidade_previa - 1].ordem;
        if (lote_eventos != 0)
            ordem_evento_confirmado = std::max(ordem_evento_confirmado, eventos_pendentes[lote_eventos - 1].ordem);
        if (lote_eventos > 0) {
            if (mutex_historico != nullptr &&
                xSemaphoreTake(mutex_historico, pdMS_TO_TICKS(100)) == pdTRUE) {
                if (ordem_incidente_pendente == ordem_incidente) {
                    quantidade_pendente = 0;
                    quantidade_eventos_pendentes = 0;
                    ordem_incidente_pendente = 0;
                    historico_parcial_possivel = false;
                }
                xSemaphoreGive(mutex_historico);
            }
        }
        portENTER_CRITICAL(&trava_eventos);
        eventos_descartados -= incidentes_perdidos;
        portEXIT_CRITICAL(&trava_eventos);
        if (descartadas_ram != 0) {
            (void)__atomic_fetch_sub(&amostras_ram_descartadas,
                                     descartadas_ram, __ATOMIC_RELAXED);
        }
    }
    ultimo_log_ms = instante;
    ultimo_log_saude = saude;
    ultimos_log_sensores = sensores;
    ultimo_log_telemetria = telemetria;
    ultimo_log_equipe = equipe;
    ultimo_log_visitantes = visitantes;
    ultimo_log_wifi = wifi;
    ultimo_log_ota = ota;
    for (unsigned i = 0; i < static_cast<unsigned>(ModuloSupervisionado::Quantidade); ++i) {
        ultimos_log_modulos[i] = modulos[i];
    }
    ultimo_log_sincronizacoes = registro.sincronizacoes_finalizadas;
    ultimo_log_descartes = registro.amostras_descartadas;
    ultimo_log_erro_csv = registro.ultimo_erro;
    repetir_log_ms = 0;
    portENTER_CRITICAL(&trava_estado);
    estado.ultimo_erro_log = 0;
    portEXIT_CRITICAL(&trava_estado);
    return 0;
falhou:
    if (erro_gravacao == 0) erro_gravacao = errno != 0 ? errno : EIO;
    if (arquivo != nullptr) std::fclose(arquivo);
    {
        struct stat info{};
        if (stat(caminho_log, &info) != 0) caminho_log[0] = '\0';
    }
    repetir_log_ms = instante + configuracao::INTERVALO_REPETIR_LOG_SD_MS;
    portENTER_CRITICAL(&trava_estado);
    estado.ultimo_erro_log = erro_gravacao;
    portEXIT_CRITICAL(&trava_estado);
    ESP_LOGW(ETIQUETA, "Falha ao persistir diagnóstico ESP no SD; tentativa em 30 s (errno=%d)", erro_gravacao);
    return erro_gravacao;
}

void tarefa_historico(void*) {
    AmostraHistorico anterior{};
    bool tem_anterior = false;
    uint32_t proxima_captura_ms = 0;
    bool ultima_captura_grave = false;
    while (true) {
        const auto saude = servico_diagnostico_obter_resumo();
        if (saude.valido) {
            const auto equipe = servico_telemetria_obter_estatisticas_link(
                SateliteTelemetria::Equipe);
            const auto visitantes = servico_telemetria_obter_estatisticas_link(
                SateliteTelemetria::Visitantes);
            const auto wifi = servico_wifi_obter_resumo();
            const auto registro = servico_registro_telemetria_obter_estado();
            const auto telemetria = servico_telemetria_obter_estatisticas();
            AmostraHistorico amostra{};
            amostra.instante_us = esp_timer_get_time();
            amostra.ms = static_cast<uint32_t>(amostra.instante_us / 1000);
            amostra.controle = servico_controle_remoto_obter_estado();
            amostra.rele = saidas_veiculo_rele_ligado();
            amostra.horario = relogio_utc_obter();
            amostra.causas = saude.causas_ativas;
            amostra.heap_interno = saude.heap_interno_livre;
            amostra.bloco_interno = saude.maior_bloco_heap_interno;
            amostra.psram = saude.psram_livre;
            amostra.pilha_minima = saude.bytes_pilha_livres;
            amostra.erros_sensores = saude.erros_sensores;
            amostra.erros_i2c = saude.erros_i2c;
            amostra.erros_uart = saude.erros_uart;
            amostra.falhas_ota = saude.falhas_ota;
            amostra.falhas_supervisao = saude.falhas_supervisao;
            amostra.falhas_telemetria = telemetria.pacotes_com_falha;
            amostra.descartes_csv = registro.amostras_descartadas;
            amostra.wifi_desconexoes = wifi.desconexoes_inesperadas;
            amostra.wifi_erro = static_cast<int32_t>(wifi.ultimo_erro);
            amostra.link_equipe_invalidas = equipe.confirmacoes_invalidas;
            amostra.link_visitantes_invalidas = visitantes.confirmacoes_invalidas;
            amostra.sat_equipe_idade_ms = equipe.idade_ultima_confirmacao_ms;
            amostra.sat_visitantes_idade_ms = visitantes.idade_ultima_confirmacao_ms;
            amostra.sat_equipe_rtt_ms = static_cast<uint16_t>(
                std::min<uint32_t>(equipe.latencia_atual_ms, UINT16_MAX));
            amostra.sat_visitantes_rtt_ms = static_cast<uint16_t>(
                std::min<uint32_t>(visitantes.latencia_atual_ms, UINT16_MAX));
            amostra.saude = static_cast<uint8_t>(saude.estado);
            amostra.sat_equipe_responde = saude.equipe_respondendo;
            amostra.sat_visitantes_responde = saude.visitantes_respondendo;
            std::strncpy(amostra.tarefa_menor_pilha, saude.tarefa_menor_pilha,
                         sizeof(amostra.tarefa_menor_pilha) - 1);
            for (unsigned i = 0; i < static_cast<unsigned>(ModuloSupervisionado::Quantidade); ++i) {
                const auto modulo = servico_supervisao_obter_estado(
                    static_cast<ModuloSupervisionado>(i));
                if ((modulo.atrasado || modulo.em_recuperacao) &&
                    amostra.tarefas_atrasadas < UINT8_MAX) {
                    amostra.tarefas_atrasadas++;
                }
            }
            const bool falha =
                (!tem_anterior && (amostra.causas != 0 ||
                    amostra.saude == static_cast<uint8_t>(EstadoSaudeSistema::Falha))) ||
                (tem_anterior && (
                    (amostra.causas & ~anterior.causas) != 0 ||
                    amostra.erros_sensores > anterior.erros_sensores ||
                    amostra.erros_i2c > anterior.erros_i2c ||
                    amostra.erros_uart > anterior.erros_uart ||
                    amostra.falhas_ota > anterior.falhas_ota ||
                    amostra.falhas_supervisao > anterior.falhas_supervisao ||
                    amostra.falhas_telemetria > anterior.falhas_telemetria ||
                    amostra.descartes_csv > anterior.descartes_csv ||
                    amostra.wifi_desconexoes > anterior.wifi_desconexoes ||
                    (amostra.wifi_erro != ESP_OK &&
                     amostra.wifi_erro != anterior.wifi_erro) ||
                    amostra.link_equipe_invalidas > anterior.link_equipe_invalidas ||
                    amostra.link_visitantes_invalidas > anterior.link_visitantes_invalidas ||
                    (anterior.sat_equipe_responde && !amostra.sat_equipe_responde) ||
                    (anterior.sat_visitantes_responde && !amostra.sat_visitantes_responde) ||
                    amostra.tarefas_atrasadas > anterior.tarefas_atrasadas ||
                    (amostra.saude == static_cast<uint8_t>(EstadoSaudeSistema::Falha) &&
                     anterior.saude != amostra.saude)));
            const bool grave =
                amostra.saude == static_cast<uint8_t>(EstadoSaudeSistema::Falha) ||
                (amostra.causas & (CausaSaudeHeapCritico |
                                   CausaSaudePilhaCritica |
                                   CausaSaudeSupervisao)) != 0 ||
                amostra.tarefas_atrasadas != 0;
            const bool capturar_incidente = falha &&
                (proxima_captura_ms == 0 ||
                 static_cast<int32_t>(amostra.ms - proxima_captura_ms) >= 0 ||
                 (grave && !ultima_captura_grave));
            if (capturar_incidente) {
                servico_registro_sd_evento(EventoLogMestre::Sistema,
                    amostra.saude, amostra.causas);
                proxima_captura_ms = amostra.ms + (grave
                    ? configuracao::JANELA_LOG_FALHA_GRAVE_MS
                    : configuracao::JANELA_LOG_FALHA_MS);
                ultima_captura_grave = grave;
            }
            bool registrada = false;
            if (xSemaphoreTake(mutex_historico, pdMS_TO_TICKS(100)) == pdTRUE) {
                amostra.ordem = ++ordem_amostra;
                if (quantidade_historico == capacidade_historico) {
                    amostras_historico[inicio_historico] = amostra;
                    inicio_historico = (inicio_historico + 1) % capacidade_historico;
                } else {
                    amostras_historico[(inicio_historico + quantidade_historico) %
                                       capacidade_historico] = amostra;
                    quantidade_historico++;
                }
                registrada = true;
                xSemaphoreGive(mutex_historico);
            } else {
                (void)__atomic_fetch_add(&amostras_ram_descartadas, 1U,
                                         __ATOMIC_RELAXED);
            }
            if (registrada) {
                anterior = amostra;
                tem_anterior = true;
            }
        }
        preparar_lote_eventos();
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void iniciar_historico_ram() {
    if (tarefa_historico_handle != nullptr) return;
    if (mutex_historico == nullptr) mutex_historico = xSemaphoreCreateMutexStatic(&memoria_mutex_historico);
    if (mutex_historico == nullptr) return;
    if (amostras_historico == nullptr) {
        capacidade_historico = configuracao::AMOSTRAS_HISTORICO_PSRAM;
        amostras_historico = static_cast<AmostraHistorico*>(heap_caps_calloc(
            2 * capacidade_historico, sizeof(AmostraHistorico),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (amostras_historico == nullptr) {
            capacidade_historico = configuracao::AMOSTRAS_HISTORICO_INTERNO;
            amostras_historico = static_cast<AmostraHistorico*>(heap_caps_calloc(
                2 * capacidade_historico, sizeof(AmostraHistorico),
                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        }
        if (amostras_historico == nullptr) {
            capacidade_historico = 0;
            ESP_LOGW(ETIQUETA, "Sem memória para histórico pré-falha; diagnóstico SD continua ativo");
            return;
        }
        historico_pendente = amostras_historico + capacidade_historico;
    }
    if (configuracao::criar_tarefa(tarefa_historico, "historico_sd", nullptr,
                                   &tarefa_historico_handle) != pdPASS) {
        tarefa_historico_handle = nullptr;
        heap_caps_free(amostras_historico);
        amostras_historico = nullptr;
        historico_pendente = nullptr;
        capacidade_historico = 0;
        ESP_LOGW(ETIQUETA, "Falha ao iniciar amostragem pré-falha");
    }
}

void definir_ultimo_erro(esp_err_t erro) {
    portENTER_CRITICAL(&trava_estado);
    estado.ultimo_erro = erro;
    portEXIT_CRITICAL(&trava_estado);
}

void incrementar_descartadas(esp_err_t motivo = ESP_ERR_NO_MEM, uint32_t quantidade = 1) {
    portENTER_CRITICAL(&trava_estado);
    estado.amostras_descartadas += quantidade;
    if (motivo != ESP_OK) estado.ultimo_erro = motivo;
    portEXIT_CRITICAL(&trava_estado);
}

void descartar_linhas_nao_sincronizadas() {
    if (linhas_sem_sincronizar == 0) return;
    incrementar_descartadas(ESP_FAIL, linhas_sem_sincronizar);
    linhas_sem_sincronizar = 0;
}

esp_err_t criar_diretorio(const char* caminho) {
    if (mkdir(caminho, 0775) == 0) return ESP_OK;
    if (errno == EEXIST) {
        struct stat informacao{};
        if (stat(caminho, &informacao) == 0) {
            if (S_ISDIR(informacao.st_mode)) return ESP_OK;
            ESP_LOGE(ETIQUETA, "O caminho %s precisa ser um diretório", caminho);
            return ESP_ERR_INVALID_STATE;
        }
    }
    ESP_LOGE(ETIQUETA, "Falha ao criar diretório %s: errno=%d", caminho,
             errno);
    return ESP_FAIL;
}

esp_err_t contar_arquivos_pendentes(uint32_t& quantidade) {
    quantidade = 0;
    DIR* diretorio = opendir(configuracao::DIRETORIO_TELEMETRIA);
    if (diretorio == nullptr) return ESP_FAIL;
    dirent item{};
    while (dirent* entrada = ler_entrada_sd(diretorio, item)) {
        if (entrada->d_type == DT_REG && nome_exportavel(ARQUIVO_SD_TELEMETRIA, entrada->d_name)) {
            quantidade++;
        }
    }
    const int erro_leitura = errno;
    const int fechamento = closedir(diretorio);
    return erro_leitura == 0 && fechamento == 0 ? ESP_OK : ESP_FAIL;
}

void atualizar_pendentes() {
    uint32_t quantidade = 0;
    if (contar_arquivos_pendentes(quantidade) != ESP_OK) return;
    portENTER_CRITICAL(&trava_estado);
    estado.arquivos_pendentes = quantidade;
    portEXIT_CRITICAL(&trava_estado);
}

esp_err_t preservar_csv_incompleto(const char* origem) {
    const char* extensao = std::strrchr(origem, '.');
    if (!extensao) return ESP_ERR_INVALID_ARG;
    const int prefixo = static_cast<int>(extensao - origem);
    for (unsigned tentativa = 0; tentativa < 32; ++tentativa) {
        char destino[192];
        const int tamanho = tentativa == 0
            ? std::snprintf(destino, sizeof(destino), "%.*s.incompleto", prefixo, origem)
            : std::snprintf(destino, sizeof(destino), "%.*s_%u.incompleto", prefixo, origem, tentativa);
        if (tamanho < 0 || tamanho >= static_cast<int>(sizeof(destino))) return ESP_ERR_INVALID_SIZE;
        if (rename(origem, destino) == 0) {
            ESP_LOGW(ETIQUETA, "CSV preservado sem upload: %s", destino);
            return ESP_OK;
        }
        if (errno != EEXIST) break;
    }
    return ESP_FAIL;
}

esp_err_t recuperar_csv(const char* origem) {
    FILE* arquivo = std::fopen(origem, "r+b");
    if (arquivo == nullptr) return ESP_FAIL;
    char dados[configuracao::TAMANHO_LINHA_CSV_BYTES];
    static_assert(sizeof(CABECALHO_CSV_LEGADO) <= sizeof(dados));
    const auto* cabecalho = std::fgets(dados, sizeof(dados), arquivo);
    const long tamanho_cabecalho = cabecalho ? static_cast<long>(std::strlen(cabecalho)) : 0;
    esp_err_t resultado = ESP_OK;
    if (std::ferror(arquivo)) {
        resultado = ESP_FAIL;
    } else if (!cabecalho || (std::strcmp(cabecalho, CABECALHO_CSV) != 0 &&
                              std::strcmp(cabecalho, CABECALHO_CSV_LEGADO) != 0)) {
        resultado = ESP_ERR_INVALID_RESPONSE;
    } else if (std::fseek(arquivo, 0, SEEK_END) != 0) {
        resultado = ESP_FAIL;
    } else {
        const long fim = std::ftell(arquivo);
        if (fim < 0) {
            resultado = ESP_FAIL;
        } else {
            const long inicio = std::max(tamanho_cabecalho, fim - static_cast<long>(sizeof(dados)));
            const size_t janela = static_cast<size_t>(fim - inicio);
            if (std::fseek(arquivo, inicio, SEEK_SET) != 0 ||
                std::fread(dados, 1, janela, arquivo) != janela) {
                resultado = ESP_FAIL;
            } else {
                size_t fim_linha = janela;
                while (fim_linha > 0 && dados[fim_linha - 1] != '\n') --fim_linha;
                if (fim_linha == 0) {
                    resultado = ESP_ERR_INVALID_RESPONSE;
                } else if (fim_linha != janela &&
                           (ftruncate(fileno(arquivo), inicio + static_cast<long>(fim_linha)) != 0 ||
                            fsync(fileno(arquivo)) != 0)) {
                    resultado = ESP_FAIL;
                }
            }
        }
    }
    if (std::fclose(arquivo) != 0) return ESP_FAIL;
    return resultado;
}

esp_err_t recuperar_arquivos_interrompidos() {
    DIR* diretorio = opendir(configuracao::DIRETORIO_TELEMETRIA);
    if (!diretorio) return ESP_FAIL;
    esp_err_t resultado = ESP_OK;
    dirent item{};
    while (true) {
        const dirent* entrada = ler_entrada_sd(diretorio, item);
        if (!entrada) {
            if (errno != 0) resultado = ESP_FAIL;
            break;
        }
        if (entrada->d_type != DT_REG || !nome_exportavel(ARQUIVO_SD_TELEMETRIA_EM_GRAVACAO, entrada->d_name))
            continue;
        char origem[192];
        if (!montar_caminho_exportacao(origem, sizeof(origem), configuracao::DIRETORIO_TELEMETRIA,
                                      entrada->d_name)) {
            resultado = ESP_FAIL;
            continue;
        }
        esp_err_t erro = recuperar_csv(origem);
        if (erro == ESP_ERR_INVALID_RESPONSE) {
            erro = preservar_csv_incompleto(origem);
        } else if (erro == ESP_OK) {
            char destino[sizeof(origem)];
            std::strcpy(destino, origem);
            std::strcpy(std::strrchr(destino, '.'), ".csv");
            if (rename(origem, destino) == 0) {
                ESP_LOGI(ETIQUETA, "CSV interrompido recuperado: %s", destino);
            } else {
                erro = ESP_FAIL;
            }
        }
        if (erro != ESP_OK) {
            resultado = erro;
            ESP_LOGW(ETIQUETA, "Recuperação adiada para %s: %s", origem, esp_err_to_name(erro));
        }
    }
    if (closedir(diretorio) != 0) resultado = ESP_FAIL;
    return resultado;
}

esp_err_t abrir_novo_arquivo(uint32_t instante_ms) {
    if (arquivo_atual != nullptr) return ESP_ERR_INVALID_STATE;
    const unsigned long id_sessao = static_cast<unsigned long>(sessao);
    const unsigned long id_arquivo =
        static_cast<unsigned long>(sequencia_arquivo++);
    char nome_temporario[96]{};
    const int escritos_nome = std::snprintf(
        nome_temporario, sizeof(nome_temporario),
        "telemetria_%08lx_%04lu.tmp", id_sessao, id_arquivo);
    const int escritos_final = std::snprintf(
        nome_final_atual, sizeof(nome_final_atual),
        "telemetria_%08lx_%04lu.csv", id_sessao, id_arquivo);
    const int escritos_caminho = std::snprintf(
        caminho_temporario, sizeof(caminho_temporario), "%s/%s",
        configuracao::DIRETORIO_TELEMETRIA, nome_temporario);
    if (escritos_nome <= 0 ||
        escritos_nome >= static_cast<int>(sizeof(nome_temporario)) ||
        escritos_final <= 0 ||
        escritos_final >= static_cast<int>(sizeof(nome_final_atual)) ||
        escritos_caminho <= 0 ||
        escritos_caminho >= static_cast<int>(sizeof(caminho_temporario))) {
        return ESP_ERR_INVALID_SIZE;
    }

    // A criação exclusiva protege um arquivo interrompido de uma sessão com o mesmo identificador.
    arquivo_atual = std::fopen(caminho_temporario, "w+bx");
    if (arquivo_atual == nullptr) return ESP_FAIL;
    if (std::fwrite(CABECALHO_CSV, 1, sizeof(CABECALHO_CSV) - 1,
                    arquivo_atual) != sizeof(CABECALHO_CSV) - 1) {
        std::fclose(arquivo_atual);
        arquivo_atual = nullptr;
        return ESP_FAIL;
    }
    inicio_arquivo_ms = instante_ms;
    fim_csv_atual = sizeof(CABECALHO_CSV) - 1;
    linhas_sem_sincronizar = 0;
    ESP_LOGI(ETIQUETA, "Registro iniciado em %s", nome_temporario);
    return ESP_OK;
}

esp_err_t sincronizar_arquivo_aberto() {
    if (arquivo_atual == nullptr) return ESP_OK;
    if (std::ferror(arquivo_atual) || std::fflush(arquivo_atual) != 0 ||
        fsync(fileno(arquivo_atual)) != 0) {
        return ESP_FAIL;
    }
    portENTER_CRITICAL(&trava_estado);
    estado.amostras_gravadas += linhas_sem_sincronizar;
    portEXIT_CRITICAL(&trava_estado);
    linhas_sem_sincronizar = 0;
    return ESP_OK;
}

esp_err_t fechar_arquivo_atual() {
    if (arquivo_atual == nullptr) return ESP_OK;
    esp_err_t resultado = sincronizar_arquivo_aberto();
    if (resultado != ESP_OK) descartar_linhas_nao_sincronizadas();
    if (std::fclose(arquivo_atual) != 0 && resultado == ESP_OK) {
        resultado = ESP_FAIL;
    }
    arquivo_atual = nullptr;
    fim_csv_atual = 0;

    if (resultado == ESP_OK) {
        char caminho_final[192]{};
        const int escritos = std::snprintf(
            caminho_final, sizeof(caminho_final), "%s/%s",
            configuracao::DIRETORIO_TELEMETRIA, nome_final_atual);
        if (escritos <= 0 ||
            escritos >= static_cast<int>(sizeof(caminho_final)) ||
            rename(caminho_temporario, caminho_final) != 0) {
            ESP_LOGE(ETIQUETA, "Falha ao concluir CSV %s", caminho_temporario);
            resultado = ESP_FAIL;
        } else {
            ESP_LOGI(ETIQUETA, "CSV pronto para upload: %s", nome_final_atual);
            portENTER_CRITICAL(&trava_estado);
            ++estado.arquivos_pendentes;
            portEXIT_CRITICAL(&trava_estado);
        }
    } else {
        ESP_LOGE(ETIQUETA,
                 "CSV não foi publicado porque a sincronização com o SD falhou: %s",
                 caminho_temporario);
    }
    caminho_temporario[0] = '\0';
    nome_final_atual[0] = '\0';
    return resultado;
}

esp_err_t formatar_linha_csv(const ComandoRegistro& comando, char* linha,
                             size_t capacidade, size_t* tamanho) {
    const auto& d = comando.dados;
    const auto campo = [](char (&texto)[32], bool valido, double valor, int casas) {
        if (valido && std::isfinite(valor))
            std::snprintf(texto, sizeof(texto), "%.*f", casas, valor);
        else texto[0] = '\0';
        return texto;
    };
    const bool eletrica = d.simulado || d.eletrica_valida;
    const bool movimento = d.simulado || d.velocidade_valida;
    const bool mpu = d.simulado || d.mpu_ativo;
    char horario[32]{};
    const auto utc = relogio_utc_obter();
    if (utc > 0) {
        const auto atraso_us = esp_timer_get_time() - d.instante_amostra_us;
        relogio_formatar_brasilia(utc - std::max<int64_t>(0, atraso_us) / 1000000, horario, sizeof(horario));
    }
    char campos[13][32];
    const int escritos = std::snprintf(linha, capacidade,
        "%" PRIu32 ".%03" PRIu32 ",%s,%s,%s,%.2f,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n",
        comando.tempo_sessao_ms / 1000U, comando.tempo_sessao_ms % 1000U,
        horario, d.simulado ? "simulado" : "real",
        campo(campos[0], movimento, d.velocidade_kmh, 3), d.acelerador_percentual,
        campo(campos[1], d.simulado, d.freio_percentual, 2),
        campo(campos[2], eletrica, d.tensao_pacote_v, 3), campo(campos[3], eletrica, d.corrente_a, 3),
        campo(campos[4], eletrica, d.potencia_w, 3), campo(campos[5], d.simulado || d.soc_estimado, d.carga_percentual, 2),
        campo(campos[6], d.autonomia_valida, d.autonomia_km, 3),
        campo(campos[7], movimento, d.percurso_km, 6), campo(campos[8], movimento, d.odometro_km, 6),
        campo(campos[9], mpu, d.aceleracao_x_ms2, 4), campo(campos[10], mpu, d.aceleracao_y_ms2, 4),
        campo(campos[11], mpu, d.aceleracao_z_ms2, 4), campo(campos[12], d.simulado || (mpu && d.mpu_calibrado), d.aceleracao_ms2, 4));
    if (escritos <= 0 || escritos >= static_cast<int>(capacidade)) {
        return ESP_ERR_INVALID_SIZE;
    }
    *tamanho = static_cast<size_t>(escritos);
    return ESP_OK;
}

void preservar_arquivo_interrompido() {
    if (arquivo_atual != nullptr) (void)std::fclose(arquivo_atual);
    arquivo_atual = nullptr;
    fim_csv_atual = 0;
    caminho_temporario[0] = '\0';
    nome_final_atual[0] = '\0';
    descartar_linhas_nao_sincronizadas();
}

esp_err_t gravar_amostra(const ComandoRegistro& comando) {
    char linha[configuracao::TAMANHO_LINHA_CSV_BYTES]{};
    size_t tamanho = 0;
    esp_err_t erro = formatar_linha_csv(comando, linha, sizeof(linha), &tamanho);
    if (erro != ESP_OK) {
        incrementar_descartadas(erro);
        return erro;
    }
    if (arquivo_atual == nullptr) {
        erro = abrir_novo_arquivo(comando.tempo_sessao_ms);
        if (erro != ESP_OK) {
            incrementar_descartadas(erro);
            return erro;
        }
    }

    if (std::fwrite(linha, 1, tamanho, arquivo_atual) != tamanho || std::ferror(arquivo_atual)) {
        ESP_LOGE(ETIQUETA,
                 "Falha ao gravar no SD; o arquivo temporário será preservado");
        preservar_arquivo_interrompido();
        incrementar_descartadas(ESP_FAIL);
        return ESP_FAIL;
    }

    fim_csv_atual += tamanho;
    linhas_sem_sincronizar++;
    if (linhas_sem_sincronizar *
            configuracao::INTERVALO_REGISTRO_TELEMETRIA_MS >=
        configuracao::INTERVALO_SINCRONIZACAO_SD_MS) {
        erro = sincronizar_arquivo_aberto();
        if (erro != ESP_OK) {
            preservar_arquivo_interrompido();
            return erro;
        }
    }
    if (comando.tempo_sessao_ms - inicio_arquivo_ms >=
            configuracao::DURACAO_ARQUIVO_TELEMETRIA_MS ||
        fim_csv_atual >= configuracao::TAMANHO_MAXIMO_CSV_BYTES) {
        return fechar_arquivo_atual();
    }
    return ESP_OK;
}

void iniciar_progresso_arquivo(const char* nome, size_t tamanho) {
    portENTER_CRITICAL(&trava_estado);
    std::strncpy(estado.arquivo_em_upload, nome,
                 sizeof(estado.arquivo_em_upload) - 1);
    estado.arquivo_em_upload[sizeof(estado.arquivo_em_upload) - 1] = '\0';
    estado.arquivo_atual_bytes_enviados = 0;
    estado.arquivo_atual_bytes_total = static_cast<uint32_t>(tamanho);
    estado.velocidade_upload_bytes_s = 0;
    estado.tempo_restante_upload_s = 0;
    estado.aguardando_confirmacao_upload = false;
    portEXIT_CRITICAL(&trava_estado);
}

void atualizar_progresso_arquivo(uint32_t enviados, uint32_t velocidade,
                                 uint32_t tempo_restante) {
    portENTER_CRITICAL(&trava_estado);
    estado.arquivo_atual_bytes_enviados = enviados;
    estado.velocidade_upload_bytes_s = velocidade;
    estado.tempo_restante_upload_s = tempo_restante;
    portEXIT_CRITICAL(&trava_estado);
}

void definir_aguardando_confirmacao_upload(bool aguardando) {
    portENTER_CRITICAL(&trava_estado);
    estado.aguardando_confirmacao_upload = aguardando;
    portEXIT_CRITICAL(&trava_estado);
}

esp_err_t mover_para_enviados(const char* origem, const char* nome) {
    char destino[192]{};
    if (std::snprintf(destino, sizeof(destino), "%s/%s",
                      configuracao::DIRETORIO_TELEMETRIA_ENVIADA, nome) >=
            static_cast<int>(sizeof(destino))) {
        return ESP_ERR_INVALID_SIZE;
    }
    const AcessoLeituraSd acesso(portMAX_DELAY);
    return rename(origem, destino) == 0 ? ESP_OK : ESP_FAIL;
}

void reiniciar_progresso_sincronizacao(EstadoRegistroTelemetria& registro,
                                      uint32_t arquivos_total) {
    registro.arquivos_upload_total = arquivos_total;
    registro.arquivos_upload_concluidos = 0;
    registro.arquivo_atual_bytes_enviados = 0;
    registro.arquivo_atual_bytes_total = 0;
    registro.velocidade_upload_bytes_s = 0;
    registro.tempo_restante_upload_s = 0;
    registro.aguardando_confirmacao_upload = false;
    registro.arquivo_em_upload[0] = '\0';
}

esp_err_t sincronizar_com_google(ResultadoSincronizacao* resultado) {
    if (resultado == nullptr) return ESP_ERR_INVALID_ARG;
    *resultado = {};
    const esp_err_t contagem = contar_arquivos_pendentes(resultado->arquivos_total);
    if (contagem != ESP_OK) {
        ESP_LOGE(ETIQUETA, "Não foi possível listar os CSVs do cartão SD");
        return contagem;
    }
    portENTER_CRITICAL(&trava_estado);
    reiniciar_progresso_sincronizacao(estado, resultado->arquivos_total);
    portEXIT_CRITICAL(&trava_estado);
    ESP_LOGI(ETIQUETA, "Sincronização iniciada: %lu arquivo(s) pendente(s)",
             static_cast<unsigned long>(resultado->arquivos_total));
    if (resultado->arquivos_total == 0) {
        ESP_LOGI(ETIQUETA, "Google já está sincronizado: nenhum CSV pendente");
        return ESP_OK;
    }

    esp_err_t erro = ESP_OK;
    if (configuracao::ENDERECO_GOOGLE_TELEMETRIA[0] == '\0' ||
        configuracao::TOKEN_GOOGLE_TELEMETRIA[0] == '\0') {
        ESP_LOGW(
            ETIQUETA,
            "Upload não configurado; defina TELEMETRIA_GOOGLE_URL e TELEMETRIA_GOOGLE_TOKEN");
        return ESP_ERR_INVALID_STATE;
    }

    erro = servico_wifi_abrir_sessao(
        FinalidadeSessaoWifi::SincronizacaoGoogle);
    if (erro != ESP_OK) {
        const ResumoWifi wifi = servico_wifi_obter_resumo();
        ESP_LOGE(ETIQUETA,
                 "Sincronização Google sem rede: erro=%s tentativas=%" PRIu32
                 " desconexao=%" PRId32 " ultimo_wifi=%s",
                 esp_err_to_name(erro), wifi.tentativas_ultima_sessao,
                 wifi.ultimo_motivo_desconexao, esp_err_to_name(wifi.ultimo_erro));
        return erro;
    }

    bool houve_csv_invalido = false;
    while (erro == ESP_OK) {
        char nome[96]{};
        DIR* diretorio = opendir(configuracao::DIRETORIO_TELEMETRIA);
        if (diretorio == nullptr) {
            erro = ESP_FAIL;
            break;
        }
        dirent item{};
        while (dirent* entrada = ler_entrada_sd(diretorio, item)) {
            if (entrada->d_type == DT_REG && nome_exportavel(ARQUIVO_SD_TELEMETRIA, entrada->d_name)) {
                std::strncpy(nome, entrada->d_name, sizeof(nome) - 1);
                break;
            }
        }
        const int erro_leitura = errno;
        if (closedir(diretorio) != 0 || erro_leitura != 0) {
            erro = ESP_FAIL;
            break;
        }
        if (nome[0] == '\0') break;
        char caminho[192]{};
        if (std::snprintf(caminho, sizeof(caminho), "%s/%s",
                          configuracao::DIRETORIO_TELEMETRIA, nome) >=
            static_cast<int>(sizeof(caminho))) {
            erro = ESP_ERR_INVALID_SIZE;
            break;
        }
        constexpr ObservadorUploadGoogle observador{
            iniciar_progresso_arquivo,
            atualizar_progresso_arquivo,
            definir_aguardando_confirmacao_upload,
        };
        uint32_t tamanho_enviado = 0;
        bool csv_invalido = false;
        erro = upload_google_enviar(
            caminho, nome, resultado->arquivos_enviados + 1,
            resultado->arquivos_total, &tamanho_enviado, csv_invalido, observador);
        if (csv_invalido) {
            const AcessoLeituraSd acesso(portMAX_DELAY);
            erro = preservar_csv_incompleto(caminho);
            if (erro == ESP_OK) {
                portENTER_CRITICAL(&trava_estado);
                if (estado.arquivos_pendentes != 0) --estado.arquivos_pendentes;
                portEXIT_CRITICAL(&trava_estado);
            }
            houve_csv_invalido = true;
            continue;
        }
        if (erro == ESP_OK) {
            erro = mover_para_enviados(caminho, nome);
            if (erro != ESP_OK) {
                ESP_LOGE(ETIQUETA,
                         "Google confirmou %s, mas mover CSV no SD falhou: errno=%d",
                         nome, errno);
                break;
            }
            resultado->arquivos_enviados++;
            resultado->bytes_enviados += tamanho_enviado;
            portENTER_CRITICAL(&trava_estado);
            if (estado.arquivos_pendentes != 0) --estado.arquivos_pendentes;
            estado.arquivos_enviados++;
            estado.arquivos_upload_concluidos =
                resultado->arquivos_enviados;
            portEXIT_CRITICAL(&trava_estado);
            ESP_LOGI(
                ETIQUETA,
                "Upload confirmado: %s; %lu concluído(s), %lu restante(s)",
                nome,
                static_cast<unsigned long>(resultado->arquivos_enviados),
                     static_cast<unsigned long>(resultado->arquivos_total > resultado->arquivos_enviados
                         ? resultado->arquivos_total - resultado->arquivos_enviados : 0));
        }
    }

    const esp_err_t erro_wifi = servico_wifi_encerrar_sessao(
        FinalidadeSessaoWifi::SincronizacaoGoogle);
    if (erro == ESP_OK) erro = erro_wifi;
    if (erro == ESP_OK && houve_csv_invalido) erro = ESP_ERR_INVALID_RESPONSE;
    return erro;
}

esp_err_t preparar_cartao(bool restaurar_backup) {
    esp_err_t erro = gerenciador_cartao_sd_iniciar();
    if (erro != ESP_OK) return erro;
    erro = criar_diretorio(configuracao::DIRETORIO_TELEMETRIA);
    if (erro == ESP_OK) {
        erro = criar_diretorio(configuracao::DIRETORIO_TELEMETRIA_ENVIADA);
    }
    if (erro != ESP_OK) {
        if (erro == ESP_FAIL) gerenciador_cartao_sd_reduzir_frequencia();
        (void)gerenciador_cartao_sd_encerrar();
        return erro;
    }

    (void)recuperar_arquivos_interrompidos();
    if (criar_diretorio(configuracao::DIRETORIO_LOG_ESP) == ESP_OK) {
        caminho_log[0] = '\0';
        iniciar_sequencia_logs();
    }
    if (restaurar_backup) backup_configuracao::recuperar();
    atualizar_pendentes();
    return ESP_OK;
}

esp_err_t excluir_conteudo_cartao() {
    char caminho[1024];
    std::strcpy(caminho, configuracao::PONTO_MONTAGEM_SD);
    const size_t raiz = std::strlen(caminho);
    size_t pasta = raiz;
    for (;;) {
        servico_supervisao_informar_atividade(ModuloSupervisionado::RegistroSd,
            "registro_csv", "limpeza SD", 30000);
        DIR* diretorio = opendir(caminho);
        if (!diretorio) break;
        bool descer = false;
        int erro = 0;
        dirent item{};
        for (;;) {
            const dirent* entrada = ler_entrada_sd(diretorio, item);
            if (!entrada) {
                erro = errno;
                break;
            }
            const char* nome = entrada->d_name;
            if (std::strcmp(nome, ".") == 0 || std::strcmp(nome, "..") == 0) continue;
            const size_t tamanho = std::strlen(nome);
            if (tamanho == 0 || std::strpbrk(nome, "/\\:") || pasta + tamanho + 2 > sizeof(caminho)) {
                erro = EINVAL;
                break;
            }
            caminho[pasta] = '/';
            std::memcpy(caminho + pasta + 1, nome, tamanho + 1);
            // Fecha o diretório pai antes de entrar no filho, preservando os descritores do FAT.
            if (entrada->d_type == DT_DIR) {
                descer = true;
                pasta += tamanho + 1;
                break;
            }
            if (unlink(caminho) != 0) {
                erro = errno;
                break;
            }
            portENTER_CRITICAL(&trava_estado);
            const uint32_t excluidos = ++limpeza_sd.excluidos;
            portEXIT_CRITICAL(&trava_estado);
            if (excluidos % 32 == 0) {
                servico_supervisao_informar_atividade(ModuloSupervisionado::RegistroSd,
                    "registro_csv", "limpeza SD", 30000);
                vTaskDelay(1);
            }
            caminho[pasta] = '\0';
        }
        if (closedir(diretorio) != 0 && erro == 0) erro = errno;
        if (erro != 0) {
            errno = erro;
            break;
        }
        if (descer) continue;
        if (pasta == raiz) return ESP_OK;
        if (rmdir(caminho) != 0) break;
        char* pai = std::strrchr(caminho, '/');
        *pai = '\0';
        pasta = pai - caminho;
    }
    ESP_LOGE(ETIQUETA, "Erro ao limpar %s: errno=%d", caminho, errno);
    return ESP_FAIL;
}

void executar_limpeza_sd(bool disponivel) {
    fechar_leitura_cache();
    tamanho_cache_sd = 0;
    invalidar_catalogo();
    esp_err_t erro = disponivel ? fechar_arquivo_atual() : ESP_ERR_INVALID_STATE;
    if (erro == ESP_OK) {
        erro = excluir_conteudo_cartao();
        registro_autonomia::limpar_estado();
        caminho_log[0] = '\0';
        bytes_log_sessao = 0;
        log_limite_avisado = false;
        const esp_err_t pasta = criar_diretorio(configuracao::DIRETORIO_TELEMETRIA);
        const esp_err_t enviados = pasta == ESP_OK
            ? criar_diretorio(configuracao::DIRETORIO_TELEMETRIA_ENVIADA) : pasta;
        if (criar_diretorio(configuracao::DIRETORIO_LOG_ESP) == ESP_OK) iniciar_sequencia_logs();
        if (erro == ESP_OK) erro = enviados;
        atualizar_pendentes();
    }
    definir_ultimo_erro(erro);
    portENTER_CRITICAL(&trava_estado);
    limpeza_sd.etapa = erro == ESP_OK ? LIMPEZA_SD_CONCLUIDA : LIMPEZA_SD_FALHOU;
    const uint32_t removidos = limpeza_sd.excluidos;
    portEXIT_CRITICAL(&trava_estado);
    ESP_LOGI(ETIQUETA, "Limpeza SD: %lu arquivos removidos, resultado=%s",
             static_cast<unsigned long>(removidos), esp_err_to_name(erro));
}

void tarefa_registro(void*) {
    // Só toca o SD depois que todas as tarefas da inicialização foram criadas.
    // Assim o rollback por falta de memória não interrompe uma gravação de log.
    while (!servico_registro_telemetria_obter_estado().iniciado) {
        vTaskDelay(1);
    }
    ComandoRegistro comando{};
    uint8_t falhas_seguidas = 0;
    const auto inicio = servico_registro_telemetria_obter_estado();
    bool restauracao_pendente = !inicio.cartao_disponivel;
    uint32_t proxima_montagem_ms = tempo_monotonico::agora_ms32() + (inicio.ultimo_erro == ESP_OK ? 0u :
        configuracao::INTERVALO_NOVA_TENTATIVA_SD_MS);
    const auto agendar_remontagem = [&] {
        gerenciador_cartao_sd_reduzir_frequencia();
        fechar_leitura_cache();
        registro_autonomia::interromper();
        preservar_arquivo_interrompido();
        tamanho_cache_sd = 0;
        invalidar_catalogo();
        portENTER_CRITICAL(&trava_estado);
        estado.cartao_disponivel = false;
        estado.ultimo_erro = ESP_FAIL;
        portEXIT_CRITICAL(&trava_estado);
        proxima_montagem_ms = tempo_monotonico::agora_ms32() +
            configuracao::INTERVALO_NOVA_TENTATIVA_SD_MS;
    };
    while (true) {
        if (registro_autonomia::consumir_falha_sd() &&
            servico_registro_telemetria_obter_estado().cartao_disponivel) {
            const AcessoLeituraSd acesso(portMAX_DELAY);
            agendar_remontagem();
            ESP_LOGW(ETIQUETA, "Falha de E/S no CSV de autonomia; remontagem programada");
        }
        const auto registro = servico_registro_telemetria_obter_estado();
        bool disponivel = registro.cartao_disponivel;
        const uint32_t instante_ms = tempo_monotonico::agora_ms32();
        servico_supervisao_informar_atividade(ModuloSupervisionado::RegistroSd,
            "registro_csv", disponivel ? "gravacao/diagnostico SD" : "recuperacao SD", 30000);
        if (!disponivel && !registro.sincronizacao_em_andamento &&
            static_cast<int32_t>(instante_ms - proxima_montagem_ms) >= 0) {
            const AcessoLeituraSd acesso;
            if (!acesso.adquirido()) {
                vTaskDelay(1);
                continue;
            }
            tamanho_cache_sd = 0;
            invalidar_catalogo();
            // O estado indisponível impede novos uploads. Só desmonta quando
            // o upload anterior encerrou e a própria gravação fechou o CSV.
            const esp_err_t limpeza = gerenciador_cartao_sd_encerrar();
            const esp_err_t erro = limpeza == ESP_OK
                ? preparar_cartao(restauracao_pendente) : limpeza;
            disponivel = erro == ESP_OK;
            portENTER_CRITICAL(&trava_estado);
            estado.cartao_disponivel = disponivel;
            estado.ultimo_erro = erro;
            portEXIT_CRITICAL(&trava_estado);
            if (disponivel) {
                restauracao_pendente = false;
                falhas_seguidas = 0;
                ESP_LOGI(ETIQUETA, "Cartão SD disponível; registro ativo");
            } else {
                proxima_montagem_ms =
                    tempo_monotonico::agora_ms32() +
                    configuracao::INTERVALO_NOVA_TENTATIVA_SD_MS;
                ESP_LOGW(ETIQUETA, "SD indisponível; nova tentativa em %lu s: %s",
                         static_cast<unsigned long>(
                             configuracao::INTERVALO_NOVA_TENTATIVA_SD_MS / 1000U),
                         esp_err_to_name(erro));
            }
        }
        if (disponivel) {
            backup_configuracao::atualizar(instante_ms);
            const AcessoLeituraSd acesso;
            if (acesso.adquirido()) {
                if (arquivo_exportacao && tempo_monotonico::agora_ms() - ultimo_acesso_exportacao_ms >=
                        VALIDADE_ABERTURA_EXPORTACAO_MS) fechar_leitura_cache();
                if (erro_de_comunicacao_sd(registrar_diagnostico_esp())) {
                    agendar_remontagem();
                    disponivel = false;
                    ESP_LOGW(ETIQUETA, "Falha de E/S no log; remontagem programada");
                }
            }
        }
        const TickType_t espera = registro_autonomia::consolidando() ? 1 : pdMS_TO_TICKS(100);
        const bool recebeu = xQueueReceive(fila, &comando, espera) == pdTRUE;
        const AcessoLeituraSd acesso(portMAX_DELAY);
        if (disponivel && registro_autonomia::avancar_consolidacao()) {
            invalidar_catalogo();
            tamanho_cache_sd = 0;
        }
        if (!recebeu) {
            if (disponivel) registro_autonomia::verificar_prazo();
            continue;
        }
        if (comando.tipo == TipoComandoRegistro::Autonomia) {
            fechar_leitura_cache();
            invalidar_catalogo();
            tamanho_cache_sd = 0;
            registro_autonomia::executar_inicio(comando.operacao_autonomia, comando.id_fechamento, disponivel);
            continue;
        }
        if (comando.tipo == TipoComandoRegistro::LimparCartao) {
            executar_limpeza_sd(disponivel);
            continue;
        }
        esp_err_t erro;
        if (comando.tipo == TipoComandoRegistro::Amostra) {
            if (!disponivel) {
                incrementar_descartadas(ESP_OK);
                continue;
            }
            registro_autonomia::gravar(comando.dados);
            erro = gravar_amostra(comando);
        } else {
            fechar_leitura_cache();
            tamanho_cache_sd = 0;
            erro = disponivel ? fechar_arquivo_atual() : ESP_ERR_INVALID_STATE;
            portENTER_CRITICAL(&trava_estado);
            erro_preparacao_upload = erro;
            ultimo_id_fechamento = comando.id_fechamento;
            portEXIT_CRITICAL(&trava_estado);
            xSemaphoreGive(arquivo_pronto_para_upload);
        }
        if (!disponivel) continue;
        definir_ultimo_erro(erro);
        if (erro != ESP_OK) {
            ESP_LOGE(ETIQUETA, "Operação de registro falhou: %s",
                     esp_err_to_name(erro));
        }
        if (erro == ESP_FAIL) {
            if (++falhas_seguidas >= configuracao::FALHAS_SEGUIDAS_PARA_REMONTAR_SD) {
                agendar_remontagem();
                ESP_LOGW(ETIQUETA, "Falhas consecutivas no SD; remontagem programada");
            }
        } else {
            falhas_seguidas = 0;
        }
    }
}

void tarefa_upload(void*) {
    uint32_t proximo_id_fechamento = 0;
    while (true) {
        servico_supervisao_informar_atividade(ModuloSupervisionado::UploadGoogle,
            "upload_csv", "aguardando solicitacao", 0);
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        servico_supervisao_informar_atividade(ModuloSupervisionado::UploadGoogle,
            "upload_csv", "preparacao/rede", 180000);
        const uint32_t inicio_sincronizacao_ms = tempo_monotonico::agora_ms32();
        ResultadoSincronizacao resultado{};
        ComandoRegistro comando{};
        comando.tipo = TipoComandoRegistro::FecharArquivo;
        comando.id_fechamento = ++proximo_id_fechamento;
        esp_err_t erro = xQueueSend(fila, &comando, pdMS_TO_TICKS(1000)) == pdTRUE
                             ? ESP_OK
                             : ESP_ERR_TIMEOUT;
        if (erro == ESP_OK) {
            // Uma confirmação tardia só vale para a solicitação que a originou.
            const TickType_t inicio_espera = xTaskGetTickCount();
            const TickType_t limite = pdMS_TO_TICKS(10000);
            erro = ESP_ERR_TIMEOUT;
            while (true) {
                const TickType_t decorrido = xTaskGetTickCount() - inicio_espera;
                if (decorrido >= limite ||
                    xSemaphoreTake(arquivo_pronto_para_upload, limite - decorrido) != pdTRUE) {
                    break;
                }
                portENTER_CRITICAL(&trava_estado);
                const bool corresponde = ultimo_id_fechamento == comando.id_fechamento;
                if (corresponde) erro = erro_preparacao_upload;
                portEXIT_CRITICAL(&trava_estado);
                if (corresponde) break;
            }
        }
        if (erro == ESP_OK) erro = sincronizar_com_google(&resultado);
        definir_ultimo_erro(erro);
        const uint32_t duracao_ms =
            tempo_monotonico::agora_ms32() - inicio_sincronizacao_ms;
        const uint32_t velocidade_media = duracao_ms == 0
            ? 0
            : static_cast<uint32_t>(
                  (static_cast<uint64_t>(resultado.bytes_enviados) * 1000U) /
                  duracao_ms);
        portENTER_CRITICAL(&trava_estado);
        estado.sincronizacao_em_andamento = false;
        estado.aguardando_confirmacao_upload = false;
        estado.sincronizacoes_finalizadas++;
        estado.arquivos_ultima_sincronizacao = resultado.arquivos_enviados;
        estado.bytes_ultima_sincronizacao = resultado.bytes_enviados;
        estado.duracao_ultima_sincronizacao_ms = duracao_ms;
        estado.fim_ultima_sincronizacao_ms = tempo_monotonico::agora_ms32();
        estado.ultimo_resultado_sincronizacao = erro;
        portEXIT_CRITICAL(&trava_estado);
        ESP_LOGI(
            ETIQUETA,
            "Resumo da sincronização: %lu/%lu arquivo(s), %lu KiB em %lu.%lu s, média %lu.%lu KiB/s, resultado=%s",
            static_cast<unsigned long>(resultado.arquivos_enviados),
            static_cast<unsigned long>(resultado.arquivos_total),
            static_cast<unsigned long>(resultado.bytes_enviados / 1024U),
            static_cast<unsigned long>(duracao_ms / 1000U),
            static_cast<unsigned long>((duracao_ms % 1000U) / 100U),
            static_cast<unsigned long>(velocidade_media / 1024U),
            static_cast<unsigned long>(
                ((velocidade_media % 1024U) * 10U) / 1024U),
            esp_err_to_name(erro));
        if (erro != ESP_OK) {
            ESP_LOGE(ETIQUETA, "Sincronização com o Google falhou: %s",
                     esp_err_to_name(erro));
        }
    }
}
esp_err_t iniciar_registro(bool montar_na_partida) {
    if (!configuracao::HABILITAR_REGISTRO_TELEMETRIA) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (estado.iniciado) return ESP_OK;
    // A amostragem RAM continua mesmo se o SD falhar e o início for repetido.
    iniciar_historico_ram();

    sessao = esp_random();
    fila = memoria::criar_fila_dados(configuracao::CAPACIDADE_FILA_REGISTRO,
                        sizeof(ComandoRegistro));
    arquivo_pronto_para_upload = xSemaphoreCreateBinary();
    if (fila == nullptr || arquivo_pronto_para_upload == nullptr) {
        if (fila != nullptr) memoria::excluir_fila_dados(fila);
        if (arquivo_pronto_para_upload != nullptr)
            vSemaphoreDelete(arquivo_pronto_para_upload);
        fila = nullptr;
        arquivo_pronto_para_upload = nullptr;
        return ESP_ERR_NO_MEM;
    }
    tarefas_log = static_cast<DiagnosticoTarefas*>(heap_caps_calloc(
        1, sizeof(DiagnosticoTarefas), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (configuracao::criar_tarefa(tarefa_registro, "registro_csv", nullptr, &tarefa_registro_handle) != pdPASS ||
        configuracao::criar_tarefa(tarefa_upload, "upload_csv", nullptr, &tarefa_upload_handle) != pdPASS) {
        if (tarefa_registro_handle != nullptr) {
            vTaskDelete(tarefa_registro_handle);
            tarefa_registro_handle = nullptr;
        }
        if (tarefa_upload_handle != nullptr) {
            vTaskDelete(tarefa_upload_handle);
            tarefa_upload_handle = nullptr;
        }
        heap_caps_free(tarefas_log);
        tarefas_log = nullptr;
        memoria::excluir_fila_dados(fila);
        vSemaphoreDelete(arquivo_pronto_para_upload);
        fila = nullptr;
        arquivo_pronto_para_upload = nullptr;
        return ESP_ERR_NO_MEM;
    }

    // A partida normal restaura o backup antes dos serviços que usam a NVS.
    // As novas tentativas criam apenas as tarefas; o registrador monta o cartão.
    const esp_err_t erro_cartao = montar_na_partida ? preparar_cartao(true) : ESP_OK;
    portENTER_CRITICAL(&trava_estado);
    estado.iniciado = true;
    estado.cartao_disponivel = montar_na_partida && erro_cartao == ESP_OK;
    estado.ultimo_erro = erro_cartao;
    portEXIT_CRITICAL(&trava_estado);
    return erro_cartao;
}

esp_err_t enfileirar_amostra(
    const DadosTelemetriaVeiculo& dados) {
    const uint32_t instante = static_cast<uint32_t>(dados.instante_amostra_us / 1000);
    portENTER_CRITICAL(&trava_estado);
    if (limpeza_sd.etapa == LIMPEZA_SD_EM_ANDAMENTO) {
        portEXIT_CRITICAL(&trava_estado);
        return ESP_ERR_INVALID_STATE;
    }
    if (!estado.iniciado || !estado.cartao_disponivel) {
        if (estado.iniciado) ++estado.amostras_descartadas;
        portEXIT_CRITICAL(&trava_estado);
        return ESP_ERR_INVALID_STATE;
    }
    portEXIT_CRITICAL(&trava_estado);

    ComandoRegistro comando{};
    comando.tipo = TipoComandoRegistro::Amostra;
    comando.tempo_sessao_ms = instante;
    comando.dados = dados;
    if (xQueueSend(fila, &comando, 0) != pdTRUE) {
        incrementar_descartadas();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t recuperar_inicializacao_registro() {
    const esp_err_t erro = iniciar_registro(false);
    if (erro == ESP_OK) {
        (void)servico_supervisao_desregistrar(ModuloSupervisionado::InicializacaoRegistroSd);
    }
    return erro;
}

int64_t ultimo_log_erro_amostra_ms = -5000;
}  // namespace

void servico_registro_sd_evento(EventoLogMestre tipo, int32_t codigo,
                               int32_t valor, esp_err_t resultado) {
    if (!configuracao::HABILITAR_REGISTRO_TELEMETRIA) return;
    portENTER_CRITICAL(&trava_eventos);
    if (quantidade_eventos < CAPACIDADE_EVENTOS) {
        const size_t posicao = (inicio_eventos + quantidade_eventos++) % CAPACIDADE_EVENTOS;
        fila_eventos[posicao] = {esp_timer_get_time(), ++ordem_evento, tipo, codigo, valor, resultado};
    } else if (eventos_descartados < UINT32_MAX) {
        ++eventos_descartados;
    }
    portEXIT_CRITICAL(&trava_eventos);
}

esp_err_t servico_registro_telemetria_iniciar() {
    if (mutex_leitura_sd == nullptr)
        mutex_leitura_sd = xSemaphoreCreateMutexStatic(&memoria_mutex_leitura_sd);
    if (mutex_catalogo_sd == nullptr)
        mutex_catalogo_sd = xSemaphoreCreateMutexStatic(&memoria_mutex_catalogo_sd);
    if (mutex_leitura_sd == nullptr || mutex_catalogo_sd == nullptr) return ESP_ERR_NO_MEM;
    const esp_err_t erro = iniciar_registro(true);
    if (erro == ESP_ERR_NO_MEM && !servico_registro_telemetria_obter_estado().iniciado) {
        const esp_err_t erro_supervisao = servico_supervisao_registrar(
            ModuloSupervisionado::InicializacaoRegistroSd, "inicialização do registro SD",
            configuracao::INTERVALO_NOVA_TENTATIVA_SD_MS, recuperar_inicializacao_registro);
        if (erro_supervisao != ESP_OK)
            ESP_LOGE(ETIQUETA, "Não foi possível supervisionar a partida do registro: %s",
                     esp_err_to_name(erro_supervisao));
    }
    return erro;
}

void servico_registro_telemetria_processar_amostra(
    const DadosTelemetriaVeiculo& dados) {
    constexpr char ETIQUETA_CICLO[] = "mestre";
    const int64_t instante_ms = tempo_monotonico::agora_ms();
    const esp_err_t erro = enfileirar_amostra(dados);
    if (erro != ESP_OK && erro != ESP_ERR_INVALID_STATE &&
        instante_ms - ultimo_log_erro_amostra_ms >= 5000) {
        ESP_LOGW(ETIQUETA_CICLO, "Amostra histórica não enfileirada: %s",
                 esp_err_to_name(erro));
        ultimo_log_erro_amostra_ms = instante_ms;
    }
}

esp_err_t servico_registro_sd_controlar_autonomia(const solicitacao_registro_autonomia_t& pedido) {
    if (pedido.operacao != AUTONOMIA_INICIAR && pedido.operacao != AUTONOMIA_ADICIONAR_CICLO &&
        pedido.operacao != AUTONOMIA_PARAR && pedido.operacao != AUTONOMIA_GRAVAR_SESSAO &&
        pedido.operacao != AUTONOMIA_FECHAR_ENSAIO)
        return ESP_ERR_INVALID_ARG;
    if (pedido.operacao == AUTONOMIA_PARAR) return registro_autonomia::solicitar_parada();
    if (pedido.operacao == AUTONOMIA_FECHAR_ENSAIO ? !autonomia_nome_valido(pedido.nome) :
        !autonomia_configuracao_valida(&pedido)) return ESP_ERR_INVALID_ARG;
    ComandoRegistro comando{};
    comando.tipo = TipoComandoRegistro::Autonomia;
    comando.operacao_autonomia = pedido.operacao;
    portENTER_CRITICAL(&trava_estado);
    const esp_err_t erro = estado.iniciado && estado.cartao_disponivel &&
        limpeza_sd.etapa != LIMPEZA_SD_EM_ANDAMENTO
        ? registro_autonomia::reservar_inicio(pedido, comando.id_fechamento) : ESP_ERR_INVALID_STATE;
    portEXIT_CRITICAL(&trava_estado);
    if (erro != ESP_OK || comando.id_fechamento == 0) return erro;
    if (xQueueSend(fila, &comando, 0) == pdTRUE) return ESP_OK;
    registro_autonomia::cancelar_inicio(comando.id_fechamento);
    return ESP_ERR_INVALID_STATE;
}

esp_err_t servico_registro_sd_limpar(bool iniciar, resposta_limpeza_sd_t& resposta) {
    portENTER_CRITICAL(&trava_estado);
    if (!iniciar) {
        resposta = limpeza_sd;
        portEXIT_CRITICAL(&trava_estado);
        return ESP_OK;
    }
    if (!estado.iniciado || !estado.cartao_disponivel || estado.sincronizacao_em_andamento ||
        registro_autonomia::em_andamento() || limpeza_sd.etapa == LIMPEZA_SD_EM_ANDAMENTO) {
        portEXIT_CRITICAL(&trava_estado);
        return ESP_ERR_INVALID_STATE;
    }
    const auto anterior = limpeza_sd;
    limpeza_sd = {0, LIMPEZA_SD_EM_ANDAMENTO};
    resposta = limpeza_sd;
    portEXIT_CRITICAL(&trava_estado);
    ComandoRegistro comando{};
    comando.tipo = TipoComandoRegistro::LimparCartao;
    if (xQueueSend(fila, &comando, 0) == pdTRUE) return ESP_OK;
    portENTER_CRITICAL(&trava_estado);
    limpeza_sd = anterior;
    portEXIT_CRITICAL(&trava_estado);
    return ESP_ERR_INVALID_STATE;
}

esp_err_t servico_registro_telemetria_solicitar_sincronizacao() {
    const ResumoWifi wifi = servico_wifi_obter_resumo();
    if (wifi.sessao_em_andamento) {
        ESP_LOGW(
            ETIQUETA,
            "Sincronização recusada: Wi-Fi ocupado pela %s",
            servico_wifi_nome_finalidade_sessao(wifi.finalidade_sessao));
        return ESP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&trava_estado);
    if (!estado.iniciado || !estado.cartao_disponivel ||
        estado.sincronizacao_em_andamento || limpeza_sd.etapa == LIMPEZA_SD_EM_ANDAMENTO) {
        portEXIT_CRITICAL(&trava_estado);
        return ESP_ERR_INVALID_STATE;
    }
    estado.sincronizacao_em_andamento = true;
    estado.sincronizacoes_iniciadas++;
    reiniciar_progresso_sincronizacao(estado, 0);
    portEXIT_CRITICAL(&trava_estado);
    xTaskNotifyGive(tarefa_upload_handle);
    return ESP_OK;
}

esp_err_t servico_registro_sd_listar_arquivos(uint8_t tipo, uint32_t indice,
                                             const char* busca, resposta_catalogo_arquivo_sd_t& catalogo,
                                             uint8_t ordem) {
    const char* caminho = diretorio_exportacao(tipo);
    if (!caminho || !busca || std::strlen(busca) >= ARQUIVO_SD_NOME_MAX) return ESP_ERR_INVALID_ARG;
    catalogo = {};
    const AcessoLeituraSd acesso_catalogo(0, mutex_catalogo_sd);
    if (!acesso_catalogo.adquirido()) return ESP_ERR_INVALID_STATE;
    const bool ordenar = ordem == ARQUIVOS_SD_MAIS_RECENTES;
    uint32_t geracao;
    {
        const AcessoLeituraSd acesso(pdMS_TO_TICKS(30));
        if (!acesso.adquirido() || !cartao_disponivel_para_exportar())
            return ESP_ERR_INVALID_STATE;
        geracao = geracao_catalogo_sd;
        if (ordenar && indice != 0 && cache_catalogo.valido && cache_catalogo.geracao == geracao &&
            tipo == cache_catalogo.categoria && strcasecmp(busca, cache_catalogo.busca) == 0 &&
            tempo_monotonico::agora_ms() - cache_catalogo.criado_ms < 60000) {
            copiar_pagina_catalogo(indice, catalogo);
            return ESP_OK;
        }
        diretorio_catalogo_sd = opendir(caminho);
        if (!diretorio_catalogo_sd)
            return tipo == ARQUIVO_SD_AUTONOMIA && errno == ENOENT ? ESP_OK : ESP_FAIL;
    }
    if (ordenar) {
        cache_catalogo.valido = false;
        cache_catalogo.quantidade = 0;
    }
    size_t encontrados = 0;
    unsigned entradas_lidas = 0;
    esp_err_t resultado = ESP_OK;
    while (ordenar || encontrados < ARQUIVO_SD_ITENS_POR_CONSULTA) {
        if (++entradas_lidas % 16 == 0) vTaskDelay(1);
        item_catalogo_arquivo_sd_t item{};
        {
            // Cada entrada libera o gravador. Uma remontagem ou limpeza pode cancelar
            // a consulta fechando o diretório entre duas entradas.
            const AcessoLeituraSd acesso(pdMS_TO_TICKS(30));
            if (!acesso.adquirido() || geracao != geracao_catalogo_sd ||
                !cartao_disponivel_para_exportar()) {
                resultado = ESP_ERR_INVALID_STATE;
                break;
            }
            dirent entrada_lida{};
            const dirent* entrada = ler_entrada_sd(diretorio_catalogo_sd, entrada_lida);
            if (!entrada) {
                if (errno != 0) resultado = ESP_FAIL;
                break;
            }
            if (entrada->d_type != DT_REG || !nome_exportavel(tipo, entrada->d_name) ||
                !corresponde_busca(entrada->d_name, busca)) continue;
            if (tipo == ARQUIVO_SD_AUTONOMIA && registro_autonomia::arquivo_aberto(entrada->d_name)) continue;
            char arquivo[sizeof(caminho_cache_sd)];
            if (!montar_caminho_exportacao(arquivo, sizeof(arquivo), caminho, entrada->d_name))
                continue;
            struct stat info{};
            if (stat(arquivo, &info) != 0) {
                if (errno == ENOENT) continue;
                resultado = ESP_FAIL;
                break;
            }
            if (!S_ISREG(info.st_mode) || info.st_size < 0 ||
                static_cast<uint64_t>(info.st_size) > UINT32_MAX) continue;
            if (tipo == ARQUIVO_SD_AUTONOMIA &&
                static_cast<uint64_t>(info.st_size) <= registro_autonomia::tamanho_cabecalho()) continue;
            if (!ordenar && indice != 0) {
                --indice;
                continue;
            }
            std::strcpy(item.arquivo.nome, entrada->d_name);
            item.arquivo.tamanho = static_cast<uint32_t>(info.st_size);
            // Sem hora sincronizada o FAT pode fornecer uma data de fábrica.
            if (info.st_mtime >= 1577836800 && static_cast<uint64_t>(info.st_mtime) <= UINT32_MAX)
                item.modificado_em_s = static_cast<uint32_t>(info.st_mtime);
        }
        if (!ordenar) catalogo.itens[encontrados++] = item;
        else if (!guardar_entrada_catalogo(item)) {
            resultado = ESP_ERR_NO_MEM;
            break;
        }
    }
    {
        const AcessoLeituraSd acesso(portMAX_DELAY);
        if (geracao != geracao_catalogo_sd) return ESP_ERR_INVALID_STATE;
        if (fechar_diretorio_catalogo() != 0) resultado = ESP_FAIL;
    }
    if (resultado == ESP_OK && ordenar) {
        cache_catalogo.geracao = geracao;
        if (cache_catalogo.quantidade > 1) {
            std::sort(cache_catalogo.entradas, cache_catalogo.entradas + cache_catalogo.quantidade,
                [](const EntradaCatalogoSd& a, const EntradaCatalogoSd& b) {
                    if (a.item.modificado_em_s != b.item.modificado_em_s)
                        return a.item.modificado_em_s > b.item.modificado_em_s;
                    return a.ordem_no_cartao > b.ordem_no_cartao;
                });
        }
        cache_catalogo.categoria = tipo;
        std::strcpy(cache_catalogo.busca, busca);
        cache_catalogo.criado_ms = tempo_monotonico::agora_ms();
        cache_catalogo.valido = true;
        copiar_pagina_catalogo(indice, catalogo);
    }
    return resultado;
}

esp_err_t servico_registro_sd_ler_arquivo(uint8_t tipo, const char* nome, uint32_t posicao,
                                       uint8_t* dados, size_t capacidade, size_t& lidos,
                                       uint32_t& tamanho) {
    const char* diretorio = diretorio_exportacao(tipo);
    if (!diretorio || !nome || !dados || capacidade == 0 || posicao > static_cast<uint32_t>(LONG_MAX) ||
        !nome_exportavel(tipo, nome)) return ESP_ERR_INVALID_ARG;
    const AcessoLeituraSd acesso(pdMS_TO_TICKS(30));
    if (!acesso.adquirido() || !cartao_disponivel_para_exportar())
        return ESP_ERR_INVALID_STATE;
    if (tipo == ARQUIVO_SD_AUTONOMIA && registro_autonomia::arquivo_aberto(nome))
        return ESP_ERR_INVALID_STATE;
    char caminho[sizeof(caminho_cache_sd)];
    if (!montar_caminho_exportacao(caminho, sizeof(caminho), diretorio, nome))
        return ESP_ERR_INVALID_SIZE;
    const bool continuacao = posicao != 0 && tamanho_cache_sd != 0 &&
        std::strcmp(caminho, caminho_cache_sd) == 0;
    if (continuacao && posicao >= posicao_cache_sd && posicao - posicao_cache_sd < tamanho_cache_sd) {
        ultimo_acesso_exportacao_ms = tempo_monotonico::agora_ms();
        const size_t dentro = posicao - posicao_cache_sd;
        tamanho = tamanho_arquivo_cache_sd;
        lidos = std::min(capacidade, tamanho_cache_sd - dentro);
        std::memcpy(dados, cache_arquivo_sd + dentro, lidos);
        return ESP_OK;
    }
    tamanho_cache_sd = 0;
    // FatFs impede abrir novamente um arquivo que já está aberto para escrita.
    const bool gravando = tipo == ARQUIVO_SD_TELEMETRIA_EM_GRAVACAO &&
        arquivo_atual != nullptr && std::strcmp(caminho, caminho_temporario) == 0;
    // Um único descritor conserva a posição na cadeia FAT entre lotes de um arquivo fechado.
    const bool reter = !servico_registro_telemetria_obter_estado().sincronizacao_em_andamento &&
        (tipo == ARQUIVO_SD_AUTONOMIA || tipo == ARQUIVO_SD_TELEMETRIA_ENVIADA ||
         tipo == ARQUIVO_SD_TELEMETRIA || (tipo == ARQUIVO_SD_LOGS && std::strcmp(caminho, caminho_log) != 0));
    const bool retido = reter && continuacao && arquivo_exportacao != nullptr;
    if (!retido) (void)fechar_leitura_cache();
    FILE* arquivo = gravando ? arquivo_atual : retido ? arquivo_exportacao : std::fopen(caminho, "rb");
    if (!arquivo) {
        const int erro = errno;
        ESP_LOGW(ETIQUETA, "Abertura para download falhou em %s: errno=%d", caminho, erro);
        return erro == ENOENT ? ESP_ERR_NOT_FOUND : ESP_FAIL;
    }
    const auto concluir = [&] {
        if (arquivo == arquivo_exportacao) return fechar_leitura_cache();
        if (!gravando) return std::fclose(arquivo);
        std::clearerr(arquivo);
        const int erro = std::fseek(arquivo, static_cast<long>(fim_csv_atual), SEEK_SET);
        if (erro != 0) preservar_arquivo_interrompido();
        return erro;
    };
    // fstat obtém o tamanho do descritor sem percorrer a cadeia FAT até o fim.
    // Para um arquivo aberto pelo gravador, use o último limite publicado.
    struct stat info{};
    if (!gravando && (fstat(fileno(arquivo), &info) != 0 || info.st_size < 0 || info.st_size > LONG_MAX)) {
        ESP_LOGW(ETIQUETA, "Tamanho para download indisponível em %s: errno=%d", caminho, errno);
        concluir();
        return ESP_FAIL;
    }
    const uint32_t tamanho_fisico = gravando ? fim_csv_atual : static_cast<uint32_t>(info.st_size);
    tamanho = tamanho_fisico;
    const bool csv_recuperavel = tipo == ARQUIVO_SD_AUTONOMIA ||
        (tipo == ARQUIVO_SD_TELEMETRIA_EM_GRAVACAO && !gravando);
    if (csv_recuperavel && continuacao && tamanho_fisico == tamanho_fisico_cache_sd) {
        tamanho = tamanho_arquivo_cache_sd;
    } else if (csv_recuperavel && tamanho != 0) {
        // Um CSV interrompido pode conter uma linha parcial no fim.
        char cauda[configuracao::TAMANHO_LINHA_CSV_BYTES];
        const size_t janela = std::min<size_t>(tamanho, sizeof(cauda));
        const uint32_t base = tamanho - janela;
        if (std::fseek(arquivo, static_cast<long>(base), SEEK_SET) != 0 ||
            std::fread(cauda, 1, janela, arquivo) != janela) {
            ESP_LOGW(ETIQUETA, "Leitura do fim de %s falhou: errno=%d", caminho, errno);
            concluir();
            return ESP_FAIL;
        }
        size_t fim = janela;
        while (fim > 0 && cauda[fim - 1] != '\n') --fim;
        tamanho = fim == 0 ? 0 : base + fim;
    }
    if (tipo == ARQUIVO_SD_AUTONOMIA && tamanho <= registro_autonomia::tamanho_cabecalho()) {
        concluir();
        return ESP_ERR_NOT_FOUND;
    }
    if (posicao > tamanho) {
        concluir();
        return ESP_ERR_INVALID_ARG;
    }
    lidos = 0;
    if (posicao == tamanho) return concluir() == 0 ? ESP_OK : ESP_FAIL;
    if (cache_arquivo_sd == nullptr)
        cache_arquivo_sd = static_cast<uint8_t*>(heap_caps_malloc(
            TAMANHO_CACHE_ARQUIVOS_SD, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    const size_t janela_cache = TAMANHO_CACHE_ARQUIVOS_SD / capacidade * capacidade;
    const bool usar_cache = cache_arquivo_sd != nullptr && janela_cache != 0;
    uint8_t* destino = usar_cache ? cache_arquivo_sd : dados;
    const size_t quantidade = std::min<size_t>(tamanho - posicao,
        usar_cache ? janela_cache : capacidade);
    size_t bytes = 0;
    if ((retido && proximo_byte_exportacao == posicao) ||
        std::fseek(arquivo, static_cast<long>(posicao), SEEK_SET) == 0)
        bytes = std::fread(destino, 1, quantidade, arquivo);
    if (bytes != quantidade)
        ESP_LOGW(ETIQUETA, "Leitura de %s na posição %lu: %zu/%zu bytes, errno=%d",
                 caminho, static_cast<unsigned long>(posicao), bytes, quantidade, errno);
    int fechamento = 0;
    if (bytes == quantidade && reter && usar_cache && posicao + bytes < tamanho) {
        arquivo_exportacao = arquivo;
        proximo_byte_exportacao = posicao + bytes;
        ultimo_acesso_exportacao_ms = tempo_monotonico::agora_ms();
    } else {
        fechamento = concluir();
    }
    if (fechamento != 0)
        ESP_LOGW(ETIQUETA, "Falha ao finalizar leitura de %s: errno=%d", caminho, errno);
    if (bytes != quantidade || fechamento != 0) return ESP_FAIL;
    lidos = std::min(capacidade, bytes);
    if (usar_cache) {
        std::strcpy(caminho_cache_sd, caminho);
        posicao_cache_sd = posicao;
        tamanho_arquivo_cache_sd = tamanho;
        tamanho_fisico_cache_sd = tamanho_fisico;
        tamanho_cache_sd = bytes;
        std::memcpy(dados, cache_arquivo_sd, lidos);
    }
    return ESP_OK;
}

EstadoRegistroTelemetria servico_registro_telemetria_obter_estado() {
    portENTER_CRITICAL(&trava_estado);
    const EstadoRegistroTelemetria copia = estado;
    portEXIT_CRITICAL(&trava_estado);
    return copia;
}
