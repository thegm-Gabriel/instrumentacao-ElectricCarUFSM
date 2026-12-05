#include "servicos/historico/registro_autonomia.h"
#include "nucleo/calculos_veiculo.h"

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "nucleo/configuracao/historico.h"
#include "servicos/comunicacao/relogio_http.h"

static_assert(sizeof(solicitacao_registro_autonomia_t) <= COMANDO_TAMANHO_MAXIMO_CARGA);
static_assert(sizeof(resposta_registro_autonomia_t) <= COMANDO_TAMANHO_MAXIMO_CARGA);

namespace registro_autonomia {
namespace {
constexpr char ETIQUETA[] = "registro_autonomia";
constexpr char FORMATO_ENSAIOS[] = "ensaios_veiculo,2\n";
constexpr char COLUNAS_AMOSTRA[] =
    "sessao,tempo_s,distancia_km,velocidade_kmh,tensao_v,corrente_a,potencia_w,"
    "aceleracao_x_ms2,aceleracao_y_ms2,aceleracao_z_ms2,aceleracao_longitudinal_ms2,soc_pct\n";
constexpr char COLUNAS_RESUMO[] =
    "resultado,sessao,motorista,duracao_s,distancia_km,velocidade_maxima_kmh,tensao_media_v,"
    "corrente_media_a,energia_liquida_wh,carga_liquida_ah,consumo_medio_wh_km,soc_consumido_pp,"
    "tempo_eletrico_valido_s,amostras,motivo_encerramento\n";
constexpr char MARCA_TOTAIS[] = "resultado_ensaio,";
constexpr char LINHA_TOTAL[] = "total_ensaio,";
constexpr char COLUNAS_TOTAIS[] =
    "sessoes_concluidas,duracao_s,distancia_km,velocidade_media_kmh,velocidade_maxima_kmh,"
    "soc_consumido_pp,sessoes_com_soc,carga_liquida_ah,energia_liquida_wh,consumo_medio_wh_km,"
    "corrente_media_a,tensao_media_v,tempo_eletrico_valido_s,distancia_com_energia_km,tempo_com_distancia_s\n";
constexpr char CABECALHO[] =
    "registro,ciclo,tempo_ms,condutor,tipo_teste,piso,observacao,duracao_alvo_s,distancia_alvo_m,"
    "distancia_km,velocidade_kmh,velocidade_maxima_kmh,tensao_v,corrente_a,potencia_w,"
    "tensao_media_v,corrente_media_a,energia_liquida_wh,carga_liquida_ah,"
    "consumo_medio_wh_km,soc_estimado_pct,soc_consumido_pp,tempo_eletrico_valido_s,"
    "intervalos_sem_amostra,simulado,aceleracao_x_ms2,aceleracao_y_ms2,aceleracao_z_ms2,"
    "aceleracao_longitudinal_ms2,motivo_encerramento,data_hora_brasilia\n";
constexpr const char* PISOS[] = {"asfalto", "grama", "terra", "misto", "outro"};
constexpr int64_t INTERVALO_AMOSTRAS_US = configuracao::INTERVALO_REGISTRO_TELEMETRIA_MS * 1000LL;
constexpr int64_t MAIOR_INTERVALO_INTEGRAVEL_US = 2 * INTERVALO_AMOSTRAS_US;
constexpr uint32_t INTERVALO_SYNC_MS = 2000;
constexpr size_t TAMANHO_CABECALHO = sizeof(CABECALHO) - 1;
constexpr size_t TAMANHO_PREFIXO_CABECALHO = sizeof(CABECALHO) - sizeof(",data_hora_brasilia\n");
constexpr size_t TAMANHO_CABECALHO_ANTERIOR = TAMANHO_PREFIXO_CABECALHO + 1;
static_assert(TAMANHO_CABECALHO < configuracao::TAMANHO_LINHA_CSV_BYTES);

struct Medicoes {
    double odometro_inicial = NAN;
    double distancia = NAN;
    double velocidade_maxima = NAN;
    double soc_inicial = NAN;
    double soc_ultimo = NAN;
    double segundos_eletricos = 0;
    double volts_segundo = 0;
    double amperes_segundo = 0;
    double watts_segundo = 0;
    int64_t instante_eletrico_us = 0;
    double tensao_anterior = 0;
    double corrente_anterior = 0;
    double potencia_anterior = 0;
    uint32_t amostras = 0;
    uint32_t primeira_amostra_ms = 0;
    uint32_t ultimo_sync_ms = 0;
    uint32_t tempo_ms = 0;
    uint32_t ultima_amostra_ms = 0;
};

portMUX_TYPE trava = portMUX_INITIALIZER_UNLOCKED;
resposta_registro_autonomia_t estado{};
solicitacao_registro_autonomia_t configuracao_pendente{};
uint32_t sessao = 0;
int64_t fim_solicitado_us = 0;
int64_t inicio_publicado_us = 0;
bool fechar_apos_sessao = false;

int arquivo = -1;
off_t bytes_csv = 0;
bool falha_sd = false;
bool arquivo_com_hora = true;
bool formato_ensaios = true;
char nome_aberto[ARQUIVO_SD_NOME_MAX]{};
char caminho_aberto[sizeof(configuracao::DIRETORIO_AUTONOMIA) + ARQUIVO_SD_NOME_MAX]{};
char observacao_csv[2 * AUTONOMIA_OBSERVACAO_BYTES + 4]{};
char condutor_csv[2 * AUTONOMIA_CONDUTOR_BYTES + 4]{};
char linha_csv[configuracao::TAMANHO_LINHA_CSV_BYTES]{};
size_t tamanho_linha = 0;
uint32_t ciclo_atual = 0;
solicitacao_registro_autonomia_t configuracao_atual{};
int64_t inicio_us = 0;
Medicoes medicoes{};

struct Consolidacao {
    bool ativa = false;
    bool legado = false;
    bool linha_excedida = false;
    bool ja_fechado = false;
    off_t posicao = 0;
    off_t inicio_linha = 0;
    off_t inicio_totais = -1;
    size_t tamanho = 0;
    uint32_t sessoes = 0;
    uint32_t sessoes_com_soc = 0;
    double duracao = 0;
    double distancia = NAN;
    double velocidade_maxima = NAN;
    double tempo_com_distancia = 0;
    double volts_segundo = 0;
    double amperes_segundo = 0;
    double segundos_eletricos = 0;
    double energia = NAN;
    double carga = NAN;
    double soc = NAN;
    double distancia_com_energia = NAN;
    double energia_com_distancia = NAN;
};

Consolidacao totais{};
constexpr size_t TAMANHO_BLOCO_CONSOLIDACAO = 8192;
alignas(4) char setor_consolidacao[512];
char* bloco_consolidacao_psram = nullptr;
void abrir_consolidacao(const char* nome);

void publicar_estado(uint8_t etapa, uint8_t motivo = AUTONOMIA_SEM_MOTIVO) {
    portENTER_CRITICAL(&trava);
    estado.estado = etapa;
    estado.motivo = motivo;
    if (etapa == AUTONOMIA_FALHOU) fechar_apos_sessao = false;
    portEXIT_CRITICAL(&trava);
}

void erro_io(const char* etapa, int erro) {
    ESP_LOGE(ETIQUETA, "CSV %s, etapa=%s, errno=%d (%s)",
             caminho_aberto, etapa, erro, std::strerror(erro));
    if (erro == EIO || erro == ENODEV || erro == ENXIO || erro == ETIMEDOUT) falha_sd = true;
}

uint8_t sincronizar() {
    if (fsync(arquivo) == 0) return AUTONOMIA_SEM_MOTIVO;
    erro_io("fsync", errno);
    return AUTONOMIA_SD_SINCRONIZAR;
}

bool fechar_descritor(int fd, const char* etapa) {
    if (close(fd) == 0) return true;
    erro_io(etapa, errno);
    // Se f_close falhar, FatFs pode deixar o arquivo bloqueado até remontar.
    falha_sd = true;
    return false;
}

bool conferir_conteudo(int fd, off_t posicao, const char* esperado, size_t tamanho,
                        const char* etapa, bool ultimo_trecho) {
    char dados[configuracao::TAMANHO_LINHA_CSV_BYTES];
    if (lseek(fd, posicao, SEEK_SET) != posicao) {
        erro_io(etapa, errno);
        return false;
    }
    errno = 0;
    const ssize_t lidos = read(fd, dados, tamanho);
    if (lidos < 0) {
        erro_io(etapa, errno);
        return false;
    }
    if (static_cast<size_t>(lidos) != tamanho || std::memcmp(dados, esperado, tamanho) != 0) {
        if (errno != 0) erro_io(etapa, errno);
        else falha_sd = true;
        ESP_LOGE(ETIQUETA, "CSV %s, etapa=%s, conteúdo divergente em %ld (%zd/%zu bytes)",
                 caminho_aberto, etapa, static_cast<long>(posicao), lidos, tamanho);
        return false;
    }
    if (!ultimo_trecho) return true;
    const ssize_t restante = read(fd, dados, 1);
    if (restante == 0) return true;
    if (restante < 0) erro_io("ler fim do CSV", errno);
    else ESP_LOGE(ETIQUETA, "CSV %s tem conteúdo após o byte %ld", caminho_aberto, static_cast<long>(bytes_csv));
    return false;
}

uint8_t confirmar_fechamento() {
    const int leitura = open(caminho_aberto, O_RDONLY);
    if (leitura < 0) {
        const int erro = errno;
        erro_io("reabrir após fechar", erro);
        return erro == ENOENT ? AUTONOMIA_ARQUIVO_INEXISTENTE : AUTONOMIA_SD_VERIFICAR;
    }
    const auto inicio_resumo = bytes_csv - static_cast<off_t>(tamanho_linha);
    const bool confirmado = conferir_conteudo(leitura, inicio_resumo, linha_csv, tamanho_linha,
                                               "reler resumo", true);
    if (!fechar_descritor(leitura, "fechar leitura de verificação")) return AUTONOMIA_SD_FECHAR;
    return confirmado ? AUTONOMIA_SEM_MOTIVO : AUTONOMIA_SD_VERIFICAR;
}

uint8_t gravar_bytes(const char* dados, size_t tamanho, const char* etapa) {
    if (tamanho > static_cast<size_t>(LONG_MAX - bytes_csv)) return AUTONOMIA_SD_SEM_ESPACO;
    errno = 0;
    const ssize_t escritos = write(arquivo, dados, tamanho);
    if (escritos < 0 || static_cast<size_t>(escritos) != tamanho) {
        const int erro = errno;
        ESP_LOGE(ETIQUETA, "CSV %s, etapa=%s, escrita em %ld: %zd/%zu bytes",
                 caminho_aberto, etapa, static_cast<long>(bytes_csv), escritos, tamanho);
        if (erro != 0) erro_io(etapa, erro);
        // FatFs pode retornar uma escrita parcial sem errno quando o cartão está cheio.
        return erro == ENOSPC || (escritos >= 0 && erro == 0) ? AUTONOMIA_SD_SEM_ESPACO : AUTONOMIA_SD_ESCREVER;
    }
    bytes_csv += static_cast<off_t>(tamanho);
    return AUTONOMIA_SEM_MOTIVO;
}

uint8_t gravar_linha(const DadosTelemetriaVeiculo& dados, uint32_t tempo_ms,
                     bool velocidade_valida, bool eletrica_valida, double soc, uint8_t motivo);

void publicar_medicoes() {
    const double tempo = medicoes.segundos_eletricos;
    const double wh = tempo > 0 ? medicoes.watts_segundo / calculos_veiculo::SEGUNDOS_POR_HORA : NAN;
    portENTER_CRITICAL(&trava);
    estado.ciclo = ciclo_atual;
    estado.amostras = medicoes.amostras;
    estado.tempo_ms = medicoes.tempo_ms;
    estado.distancia_km = medicoes.distancia;
    estado.velocidade_maxima_kmh = medicoes.velocidade_maxima;
    estado.tempo_eletrico_valido_s = tempo;
    estado.tensao_media_v = tempo > 0 ? medicoes.volts_segundo / tempo : NAN;
    estado.corrente_media_a = tempo > 0 ? medicoes.amperes_segundo / tempo : NAN;
    estado.carga_liquida_ah = tempo > 0 ? medicoes.amperes_segundo / calculos_veiculo::SEGUNDOS_POR_HORA : NAN;
    estado.energia_liquida_wh = wh;
    estado.consumo_medio_wh_km = calculos_veiculo::consumo_wh_km(wh, medicoes.distancia);
    estado.soc_consumido_pp = medicoes.soc_inicial - medicoes.soc_ultimo;
    portEXIT_CRITICAL(&trava);
}

void fechar(uint8_t motivo, int64_t fim_us, uint8_t erro = AUTONOMIA_SEM_MOTIVO) {
    if (arquivo < 0) return;
    publicar_estado(AUTONOMIA_FECHANDO);
    if (erro == AUTONOMIA_SEM_MOTIVO) {
        const auto ate_ms = static_cast<uint32_t>(std::max<int64_t>(0, fim_us - inicio_us) / 1000);
        medicoes.tempo_ms = std::max(medicoes.tempo_ms, ate_ms);
        erro = gravar_linha({}, medicoes.tempo_ms, false, false, medicoes.soc_ultimo, motivo);
    }
    publicar_medicoes();
    const uint8_t erro_sync = sincronizar();
    const bool fechado = fechar_descritor(arquivo, "fechar gravação");
    arquivo = -1;
    nome_aberto[0] = '\0';
    if (erro == AUTONOMIA_SEM_MOTIVO) erro = erro_sync;
    if (!fechado && erro == AUTONOMIA_SEM_MOTIVO) erro = AUTONOMIA_SD_FECHAR;
    if (erro == AUTONOMIA_SEM_MOTIVO) erro = confirmar_fechamento();
    if (erro != AUTONOMIA_SEM_MOTIVO) {
        publicar_estado(AUTONOMIA_FALHOU, erro);
    } else {
        ESP_LOGI(ETIQUETA, "CSV salvo: %s, ciclo=%lu, amostras=%lu, bytes=%ld", caminho_aberto,
                 static_cast<unsigned long>(ciclo_atual), static_cast<unsigned long>(medicoes.amostras),
                 static_cast<long>(bytes_csv));
        char nome[ARQUIVO_SD_NOME_MAX]{};
        portENTER_CRITICAL(&trava);
        const bool consolidar = fechar_apos_sessao;
        fechar_apos_sessao = false;
        estado.estado = consolidar ? AUTONOMIA_CONSOLIDANDO : AUTONOMIA_CONCLUIDO;
        estado.motivo = consolidar ? static_cast<uint8_t>(AUTONOMIA_SEM_MOTIVO) : motivo;
        if (consolidar) std::strcpy(nome, estado.arquivo);
        portEXIT_CRITICAL(&trava);
        if (consolidar) abrir_consolidacao(nome);
    }
}

void verificar_encerramento(int64_t instante_us) {
    if (arquivo < 0 || totais.ativa) return;
    portENTER_CRITICAL(&trava);
    const int64_t parada_us = fim_solicitado_us;
    portEXIT_CRITICAL(&trava);
    const int64_t prazo_us = configuracao_atual.duracao_s
        ? inicio_us + configuracao_atual.duracao_s * 1000000LL : 0;
    if (parada_us && instante_us >= parada_us && (!prazo_us || parada_us <= prazo_us))
        fechar(AUTONOMIA_MANUAL, parada_us);
    else if (prazo_us && instante_us >= prazo_us)
        fechar(AUTONOMIA_TEMPO, prazo_us);
}

void preparar_texto_csv(char* saida, const char* observacao) {
    *saida++ = '"';
    // Planilhas podem interpretar texto iniciado por esses caracteres como fórmula.
    const char* primeiro = observacao + std::strspn(observacao, " ");
    if (*primeiro && std::strchr("=+-@", *primeiro)) *saida++ = '\'';
    for (const char* p = observacao; *p; ++p) {
        if (*p == '"') *saida++ = '"';
        *saida++ = *p;
    }
    *saida++ = '"';
    *saida = '\0';
}

uint8_t gravar_cabecalho(const char* cabecalho, size_t tamanho) {
    arquivo_com_hora = true;
    bytes_csv = 0;
    uint8_t erro = gravar_bytes(cabecalho, tamanho, "escrever cabeçalho");
    if (erro != AUTONOMIA_SEM_MOTIVO) return erro;
    erro = sincronizar();
    if (erro != AUTONOMIA_SEM_MOTIVO) return erro;
    const bool fechado = fechar_descritor(arquivo, "fechar após sincronizar cabeçalho");
    arquivo = -1;
    if (!fechado) return AUTONOMIA_SD_FECHAR;
    const bool falha_anterior = falha_sd;
    for (int tentativa = 0; tentativa < 2; ++tentativa) {
        arquivo = open(caminho_aberto, O_RDWR);
        if (arquivo < 0) {
            erro_io("reabrir para conferir cabeçalho", errno);
            continue;
        }
        if (conferir_conteudo(arquivo, 0, cabecalho, tamanho, "reler cabeçalho", false)) {
            falha_sd = falha_anterior;
            return AUTONOMIA_SEM_MOTIVO;
        }
        const bool fechado = fechar_descritor(arquivo, "fechar após falha na leitura do cabeçalho");
        arquivo = -1;
        if (!fechado) return AUTONOMIA_SD_FECHAR;
    }
    return AUTONOMIA_SD_VERIFICAR_CABECALHO;
}

uint8_t preparar_apendice() {
    char formato[TAMANHO_CABECALHO];
    errno = 0;
    const auto lidos = read(arquivo, formato, sizeof(formato));
    if (lidos < 0 || errno != 0) {
        erro_io("ler cabeçalho para continuação", errno);
        return AUTONOMIA_SD_VERIFICAR_CABECALHO;
    }
    const size_t bytes_lidos = static_cast<size_t>(lidos);
    const size_t marca = sizeof(FORMATO_ENSAIOS) - 1;
    formato_ensaios = std::memcmp(formato, FORMATO_ENSAIOS, std::min(marca, bytes_lidos)) == 0;
    if (formato_ensaios && bytes_lidos < marca) {
        if (lseek(arquivo, 0, SEEK_SET) != 0) return AUTONOMIA_SD_VERIFICAR_CABECALHO;
        return gravar_cabecalho(FORMATO_ENSAIOS, marca);
    }
    // Arquivos antigos continuam com a mesma quantidade de colunas ao receber outro ciclo.
    arquivo_com_hora = bytes_lidos < TAMANHO_CABECALHO_ANTERIOR ||
        formato[TAMANHO_PREFIXO_CABECALHO] != '\n';
    const size_t tamanho_cabecalho_atual = arquivo_com_hora ? TAMANHO_CABECALHO : TAMANHO_CABECALHO_ANTERIOR;
    const size_t comparar = arquivo_com_hora ? bytes_lidos : TAMANHO_PREFIXO_CABECALHO;
    if (!formato_ensaios && std::memcmp(formato, CABECALHO, comparar) != 0) return AUTONOMIA_CSV_INCOMPATIVEL;
    if (!formato_ensaios && bytes_lidos < tamanho_cabecalho_atual) {
        // Um novo arquivo interrompido antes da primeira amostra pode ter só o início do cabeçalho.
        if (lseek(arquivo, 0, SEEK_SET) != 0) {
            erro_io("voltar ao cabeçalho incompleto", errno);
            return AUTONOMIA_SD_VERIFICAR_CABECALHO;
        }
        ciclo_atual = 1;
        return gravar_cabecalho(CABECALHO, TAMANHO_CABECALHO);
    }
    const off_t tamanho = lseek(arquivo, 0, SEEK_END);
    if (tamanho < 0) {
        erro_io("localizar o fim para continuação", errno);
        return AUTONOMIA_SD_VERIFICAR;
    }
    const auto inicio_dados = static_cast<off_t>(formato_ensaios ? marca : tamanho_cabecalho_atual);
    if (tamanho < inicio_dados || tamanho > LONG_MAX)
        return AUTONOMIA_CSV_INCOMPATIVEL;
    char cauda[2 * configuracao::TAMANHO_LINHA_CSV_BYTES + 1]{};
    const off_t janela = std::min(tamanho, static_cast<off_t>(sizeof(cauda) - 1));
    const off_t base = tamanho - janela;
    errno = 0;
    if (lseek(arquivo, base, SEEK_SET) != base || read(arquivo, cauda, janela) != janela) {
        erro_io("ler últimas linhas para continuação", errno);
        return AUTONOMIA_SD_VERIFICAR;
    }
    const char* cabecalho_totais = std::strstr(cauda, "\nresultado_ensaio,");
    if (cabecalho_totais) {
        const char* total = std::strstr(cabecalho_totais, "\ntotal_ensaio,");
        if (total && std::strchr(total + 1, '\n')) return AUTONOMIA_CSV_FECHADO;
        // Uma gravação de totais interrompida pode ser refeita ou receber novas sessões.
        const off_t antes_dos_totais = base + (cabecalho_totais - cauda) + 1;
        cauda[antes_dos_totais - base] = '\0';
    }
    char* fim = std::strrchr(cauda, '\n');
    if (!fim) return AUTONOMIA_CSV_INCOMPATIVEL;
    const off_t limite = base + (fim - cauda) + 1;
    uint32_t anterior = 0;
    if (limite > inicio_dados) {
        // Cabeçalhos e separadores podem ser as últimas linhas após um corte de energia.
        while (fim > cauda) {
            *fim = '\0';
            const char* inicio = std::strrchr(cauda, '\n');
            const char* linha = inicio ? inicio + 1 : cauda;
            const char* campo = linha;
            if (std::strncmp(linha, "resumo,", 7) == 0) campo += 7;
            else if (formato_ensaios && std::strncmp(linha, "inicio_sessao,", 14) == 0) campo += 14;
            else if (!formato_ensaios && std::strncmp(linha, "amostra,", 8) == 0) campo += 8;
            else if (!formato_ensaios) return AUTONOMIA_CSV_INCOMPATIVEL;
            if (*campo >= '1' && *campo <= '9' && (inicio || base == 0)) {
                char* resto = nullptr;
                errno = 0;
                const auto valor = std::strtoul(campo, &resto, 10);
                if (errno || *resto != ',' || valor >= UINT32_MAX) return AUTONOMIA_CSV_INCOMPATIVEL;
                anterior = static_cast<uint32_t>(valor);
                break;
            }
            if (!formato_ensaios || !inicio) break;
            fim = const_cast<char*>(inicio);
        }
        if (!anterior && (!formato_ensaios || base != 0)) return AUTONOMIA_CSV_INCOMPATIVEL;
    }
    if (limite != tamanho && ftruncate(arquivo, limite) != 0) {
        erro_io("remover última linha incompleta", errno);
        return AUTONOMIA_SD_ESCREVER;
    }
    if (lseek(arquivo, limite, SEEK_SET) != limite) {
        erro_io("posicionar para continuação", errno);
        return AUTONOMIA_SD_VERIFICAR;
    }
    bytes_csv = limite;
    ciclo_atual = anterior + 1;
    return AUTONOMIA_SEM_MOTIVO;
}

void abrir(const char* nome, uint8_t operacao) {
    std::snprintf(caminho_aberto, sizeof(caminho_aberto), "%s/%s", configuracao::DIRETORIO_AUTONOMIA, nome);
    if (mkdir(configuracao::DIRETORIO_AUTONOMIA, 0777) != 0) {
        struct stat pasta{};
        if (errno != EEXIST || stat(configuracao::DIRETORIO_AUTONOMIA, &pasta) != 0 || !S_ISDIR(pasta.st_mode)) {
            erro_io("preparar diretório de autonomia", errno);
            publicar_estado(AUTONOMIA_FALHOU, AUTONOMIA_SD_ABRIR);
            return;
        }
    }
    bool adicionar = operacao == AUTONOMIA_ADICIONAR_CICLO;
    arquivo = open(caminho_aberto, adicionar ? O_RDWR : O_RDWR | O_CREAT | O_EXCL, 0666);
    if (arquivo < 0 && errno == EEXIST && operacao == AUTONOMIA_GRAVAR_SESSAO) {
        adicionar = true;
        arquivo = open(caminho_aberto, O_RDWR);
    }
    if (arquivo < 0) {
        const int erro = errno;
        erro_io(adicionar ? "abrir para continuação" : "criar novo CSV", erro);
        publicar_estado(AUTONOMIA_FALHOU, erro == EEXIST ? AUTONOMIA_NOME_EXISTENTE :
            erro == ENOENT && adicionar ? AUTONOMIA_ARQUIVO_INEXISTENTE :
            erro == ENOSPC ? AUTONOMIA_SD_SEM_ESPACO : AUTONOMIA_SD_ABRIR);
        return;
    }
    ciclo_atual = 1;
    formato_ensaios = true;
    uint8_t erro = adicionar ? preparar_apendice() :
        gravar_cabecalho(FORMATO_ENSAIOS, sizeof(FORMATO_ENSAIOS) - 1);
    preparar_texto_csv(observacao_csv, configuracao_atual.observacao);
    preparar_texto_csv(condutor_csv, configuracao_atual.condutor);
    if (erro == AUTONOMIA_SEM_MOTIVO && formato_ensaios) {
        char horario[32]{};
        relogio_formatar_brasilia(relogio_utc_obter(), horario, sizeof(horario));
        const int n = std::snprintf(linha_csv, sizeof(linha_csv),
            "%sinicio_sessao,%lu,motorista,%s,modalidade,%s,piso,%s,observacao,%s,"
            "duracao_alvo_s,%lu,distancia_alvo_m,%lu,inicio_brasilia,%s\n%s",
            bytes_csv > static_cast<off_t>(sizeof(FORMATO_ENSAIOS) - 1) ? "\n" : "",
            static_cast<unsigned long>(ciclo_atual), condutor_csv,
            configuracao_atual.tipo == AUTONOMIA_TESTE_CONSUMO ? "consumo" : "velocidade",
            PISOS[configuracao_atual.piso], observacao_csv,
            static_cast<unsigned long>(configuracao_atual.duracao_s),
            static_cast<unsigned long>(configuracao_atual.distancia_m), horario, COLUNAS_AMOSTRA);
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(linha_csv)) erro = AUTONOMIA_SD_ESCREVER;
        else erro = gravar_bytes(linha_csv, n, "escrever abertura da sessão");
        if (erro == AUTONOMIA_SEM_MOTIVO) erro = sincronizar();
    }
    if (erro != AUTONOMIA_SEM_MOTIVO) {
        ESP_LOGE(ETIQUETA, "Abertura de %s interrompida, motivo=%u", caminho_aberto, static_cast<unsigned>(erro));
        if (arquivo >= 0) fechar_descritor(arquivo, "fechar após falha na preparação");
        arquivo = -1;
        publicar_estado(AUTONOMIA_FALHOU, erro);
        return;
    }
    std::strcpy(nome_aberto, nome);
    medicoes = {};
    inicio_us = esp_timer_get_time();
    ESP_LOGI(ETIQUETA, "CSV pronto: %s, ciclo=%lu, posição=%ld", caminho_aberto,
             static_cast<unsigned long>(ciclo_atual), static_cast<long>(bytes_csv));
    publicar_medicoes();
    portENTER_CRITICAL(&trava);
    inicio_publicado_us = inicio_us;
    if (estado.estado == AUTONOMIA_ABRINDO) estado.estado = AUTONOMIA_GRAVANDO;
    portEXIT_CRITICAL(&trava);
    verificar_encerramento(inicio_us);
}

void integrar_eletrica(const DadosTelemetriaVeiculo& dados, bool valida) {
    if (!valida) {
        medicoes.instante_eletrico_us = 0;
        return;
    }
    const int64_t instante = dados.instante_eletrica_us;
    if (instante == medicoes.instante_eletrico_us) return;
    const int64_t delta_us = instante - medicoes.instante_eletrico_us;
    if (medicoes.instante_eletrico_us >= inicio_us && delta_us > 0 && delta_us <= MAIOR_INTERVALO_INTEGRAVEL_US) {
        const double segundos = delta_us / 1000000.0;
        medicoes.segundos_eletricos += segundos;
        medicoes.volts_segundo += calculos_veiculo::integrar_trapezio(medicoes.tensao_anterior, dados.tensao_pacote_v, segundos);
        medicoes.amperes_segundo += calculos_veiculo::integrar_trapezio(medicoes.corrente_anterior, dados.corrente_a, segundos);
        medicoes.watts_segundo += calculos_veiculo::integrar_trapezio(medicoes.potencia_anterior, dados.potencia_w, segundos);
    }
    medicoes.instante_eletrico_us = instante;
    medicoes.tensao_anterior = dados.tensao_pacote_v;
    medicoes.corrente_anterior = dados.corrente_a;
    medicoes.potencia_anterior = dados.potencia_w;
}

const char* numero(char (&campo)[32], double valor, int casas = 3) {
    campo[0] = '\0';
    if (std::isfinite(valor)) std::snprintf(campo, sizeof(campo), "%.*f", casas, valor);
    return campo;
}

double ler_numero(const char* texto) {
    if (!texto || !*texto) return NAN;
    char* fim = nullptr;
    const double valor = std::strtod(texto, &fim);
    return *fim == '\0' && std::isfinite(valor) ? valor : NAN;
}

void acumular(double& total, double valor) {
    if (std::isfinite(valor)) total = std::isfinite(total) ? total + valor : valor;
}

void acumular_resumo(char* linha) {
    const char* campos[31]{};
    size_t quantidade = 1;
    campos[0] = linha;
    bool entre_aspas = false;
    for (char* p = linha; *p; ++p) {
        if (*p == '"') entre_aspas = !entre_aspas;
        if (*p == ',' && !entre_aspas && quantidade < 31) {
            *p = '\0';
            campos[quantidade++] = p + 1;
        }
    }
    const size_t indice_motivo = totais.legado ? 29 : 14;
    if (entre_aspas || quantidade <= indice_motivo) return;
    const char* motivo = campos[indice_motivo];
    if (std::strcmp(motivo, "manual") && std::strcmp(motivo, "tempo") &&
        std::strcmp(motivo, "distancia")) return;

    const auto ler = [&](size_t recente, size_t legado) {
        return ler_numero(campos[totais.legado ? legado : recente]);
    };
    const double duracao = ler(3, 2) / (totais.legado ? 1000.0 : 1.0);
    if (!std::isfinite(duracao) || duracao < 0) return;
    const double distancia = ler(4, 9);
    const double energia = ler(8, 17);
    const double soc = ler(11, 21);
    const double segundos = ler(12, 22);
    const double tensao = ler(6, 15);
    const double corrente = ler(7, 16);
    ++totais.sessoes;
    totais.duracao += duracao;
    if (std::isfinite(distancia) && distancia >= 0) {
        acumular(totais.distancia, distancia);
        totais.tempo_com_distancia += duracao;
        if (std::isfinite(energia)) {
            acumular(totais.distancia_com_energia, distancia);
            acumular(totais.energia_com_distancia, energia);
        }
    }
    totais.velocidade_maxima = std::fmax(totais.velocidade_maxima, ler(5, 11));
    acumular(totais.energia, energia);
    acumular(totais.carga, ler(9, 18));
    if (std::isfinite(soc)) {
        acumular(totais.soc, soc);
        ++totais.sessoes_com_soc;
    }
    if (segundos > 0 && std::isfinite(tensao) && std::isfinite(corrente)) {
        totais.segundos_eletricos += segundos;
        totais.volts_segundo += tensao * segundos;
        totais.amperes_segundo += corrente * segundos;
    }
}

uint8_t processar_linha_consolidacao() {
    if (totais.inicio_linha == 0) {
        totais.legado = std::strncmp(linha_csv, "registro,ciclo,tempo_ms,", sizeof("registro,ciclo,tempo_ms,") - 1) == 0;
        if (!totais.legado && std::strcmp(linha_csv, "ensaios_veiculo,2") != 0)
            return AUTONOMIA_CSV_INCOMPATIVEL;
    } else if (std::strncmp(linha_csv, MARCA_TOTAIS, sizeof(MARCA_TOTAIS) - 1) == 0) {
        if (totais.inicio_totais < 0) totais.inicio_totais = totais.inicio_linha;
    } else if (totais.inicio_totais >= 0) {
        if (std::strncmp(linha_csv, LINHA_TOTAL, sizeof(LINHA_TOTAL) - 1) == 0)
            totais.ja_fechado = true;
    } else if (std::strncmp(linha_csv, "resumo,", 7) == 0) {
        acumular_resumo(linha_csv);
    }
    return AUTONOMIA_SEM_MOTIVO;
}

void abrir_consolidacao(const char* nome) {
    std::snprintf(caminho_aberto, sizeof(caminho_aberto), "%s/%s", configuracao::DIRETORIO_AUTONOMIA, nome);
    arquivo = open(caminho_aberto, O_RDWR);
    if (arquivo < 0) {
        const int erro = errno;
        erro_io("abrir para consolidar", erro);
        publicar_estado(AUTONOMIA_FALHOU, erro == ENOENT ? AUTONOMIA_ARQUIVO_INEXISTENTE : AUTONOMIA_SD_ABRIR);
        return;
    }
    std::strcpy(nome_aberto, nome);
    // Leituras grandes só usam PSRAM. Sem ela, um setor atende à mesma varredura.
    bloco_consolidacao_psram = static_cast<char*>(heap_caps_malloc(
        TAMANHO_BLOCO_CONSOLIDACAO, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    totais = {};
    totais.ativa = true;
}

double velocidade_media_consolidada() {
    return totais.tempo_com_distancia > 0
        ? totais.distancia * calculos_veiculo::SEGUNDOS_POR_HORA / totais.tempo_com_distancia : NAN;
}

double consumo_consolidado() {
    return calculos_veiculo::consumo_wh_km(totais.energia_com_distancia, totais.distancia_com_energia);
}

void publicar_consolidacao() {
    const double segundos = totais.segundos_eletricos;
    portENTER_CRITICAL(&trava);
    estado.estado = AUTONOMIA_ENSAIO_FECHADO;
    estado.motivo = AUTONOMIA_SEM_MOTIVO;
    estado.ciclo = totais.sessoes;
    estado.tempo_ms = static_cast<uint32_t>(std::min<double>(UINT32_MAX, totais.duracao * 1000.0));
    estado.duracao_s = 0;
    estado.velocidade_media_consolidada_kmh = velocidade_media_consolidada();
    estado.distancia_km = totais.distancia;
    estado.consumo_medio_wh_km = consumo_consolidado();
    estado.soc_consumido_pp = totais.soc;
    estado.corrente_media_a = segundos > 0 ? totais.amperes_segundo / segundos : NAN;
    estado.tensao_media_v = segundos > 0 ? totais.volts_segundo / segundos : NAN;
    estado.carga_liquida_ah = totais.carga;
    estado.energia_liquida_wh = totais.energia;
    estado.velocidade_maxima_kmh = totais.velocidade_maxima;
    estado.tempo_eletrico_valido_s = segundos;
    portEXIT_CRITICAL(&trava);
}

uint8_t gravar_totais() {
    const off_t fim = totais.inicio_totais >= 0 ? totais.inicio_totais : totais.inicio_linha;
    if (lseek(arquivo, fim, SEEK_SET) != fim ||
        (fim != totais.posicao && ftruncate(arquivo, fim) != 0)) {
        erro_io("preparar escrita dos totais", errno);
        return AUTONOMIA_SD_ESCREVER;
    }
    bytes_csv = fim;
    const double segundos = totais.segundos_eletricos;
    char valores[10][32];
    const int n = std::snprintf(linha_csv, sizeof(linha_csv),
        "\n%s%s%s%lu,%.3f,%s,%s,%s,%s,%lu,%s,%s,%s,%s,%s,%.3f,%s,%.3f\n",
        MARCA_TOTAIS, COLUNAS_TOTAIS, LINHA_TOTAL, static_cast<unsigned long>(totais.sessoes),
        totais.duracao, numero(valores[0], totais.distancia, 6),
        numero(valores[1], velocidade_media_consolidada()), numero(valores[2], totais.velocidade_maxima),
        numero(valores[3], totais.soc), static_cast<unsigned long>(totais.sessoes_com_soc),
        numero(valores[4], totais.carga, 6), numero(valores[5], totais.energia, 6),
        numero(valores[6], consumo_consolidado()),
        numero(valores[7], segundos > 0 ? totais.amperes_segundo / segundos : NAN),
        numero(valores[8], segundos > 0 ? totais.volts_segundo / segundos : NAN),
        segundos, numero(valores[9], totais.distancia_com_energia, 6), totais.tempo_com_distancia);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof(linha_csv)) return AUTONOMIA_SD_ESCREVER;
    tamanho_linha = static_cast<size_t>(n);
    const uint8_t erro = gravar_bytes(linha_csv, tamanho_linha, "gravar resultados do ensaio");
    return erro == AUTONOMIA_SEM_MOTIVO ? sincronizar() : erro;
}

void terminar_consolidacao(uint8_t erro) {
    if (erro == AUTONOMIA_SEM_MOTIVO && !totais.sessoes) erro = AUTONOMIA_SEM_SESSOES;
    const bool escrever = erro == AUTONOMIA_SEM_MOTIVO && !totais.ja_fechado;
    if (escrever) erro = gravar_totais();
    if (!fechar_descritor(arquivo, "fechar consolidação") && erro == AUTONOMIA_SEM_MOTIVO)
        erro = AUTONOMIA_SD_FECHAR;
    arquivo = -1;
    nome_aberto[0] = '\0';
    totais.ativa = false;
    heap_caps_free(bloco_consolidacao_psram);
    bloco_consolidacao_psram = nullptr;
    if (escrever && erro == AUTONOMIA_SEM_MOTIVO) erro = confirmar_fechamento();
    if (erro == AUTONOMIA_SEM_MOTIVO) publicar_consolidacao();
    else publicar_estado(AUTONOMIA_FALHOU, erro);
}

int formatar_ensaio(const DadosTelemetriaVeiculo& dados, uint32_t tempo_ms,
                     bool velocidade, bool eletrica, double soc, uint8_t motivo) {
    char valores[10][32];
    const auto sessao_csv = static_cast<unsigned long>(ciclo_atual);
    if (motivo == AUTONOMIA_SEM_MOTIVO) {
        const bool mpu = dados.mpu_ativo && !dados.simulado;
        return std::snprintf(linha_csv, sizeof(linha_csv),
            "%lu,%.3f,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s\n", sessao_csv, tempo_ms / 1000.0,
            numero(valores[0], medicoes.distancia, 6), numero(valores[1], velocidade ? dados.velocidade_kmh : NAN),
            numero(valores[2], eletrica ? dados.tensao_pacote_v : NAN),
            numero(valores[3], eletrica ? dados.corrente_a : NAN),
            numero(valores[4], eletrica ? dados.potencia_w : NAN),
            numero(valores[5], mpu ? dados.aceleracao_x_ms2 : NAN),
            numero(valores[6], mpu ? dados.aceleracao_y_ms2 : NAN),
            numero(valores[7], mpu ? dados.aceleracao_z_ms2 : NAN),
            numero(valores[8], mpu && dados.mpu_calibrado ? dados.aceleracao_ms2 : NAN),
            numero(valores[9], soc));
    }
    const double segundos = medicoes.segundos_eletricos;
    const double wh = segundos > 0 ? medicoes.watts_segundo / calculos_veiculo::SEGUNDOS_POR_HORA : NAN;
    const char* encerramento = motivo == AUTONOMIA_MANUAL ? "manual" : motivo == AUTONOMIA_TEMPO ? "tempo" : "distancia";
    return std::snprintf(linha_csv, sizeof(linha_csv),
        "\n%sresumo,%lu,%s,%.3f,%s,%s,%s,%s,%s,%s,%s,%s,%.3f,%lu,%s\n",
        COLUNAS_RESUMO, sessao_csv, condutor_csv, tempo_ms / 1000.0,
        numero(valores[0], medicoes.distancia, 6), numero(valores[1], medicoes.velocidade_maxima),
        numero(valores[2], segundos > 0 ? medicoes.volts_segundo / segundos : NAN),
        numero(valores[3], segundos > 0 ? medicoes.amperes_segundo / segundos : NAN),
        numero(valores[4], wh, 6),
        numero(valores[5], segundos > 0 ? medicoes.amperes_segundo / calculos_veiculo::SEGUNDOS_POR_HORA : NAN, 6),
        numero(valores[6], calculos_veiculo::consumo_wh_km(wh, medicoes.distancia)),
        numero(valores[7], medicoes.soc_inicial - soc), segundos,
        static_cast<unsigned long>(medicoes.amostras), encerramento);
}

uint8_t gravar_linha(const DadosTelemetriaVeiculo& dados, uint32_t tempo_ms,
                     bool velocidade, bool eletrica, double soc, uint8_t motivo) {
    const bool amostra = motivo == AUTONOMIA_SEM_MOTIVO;
    if (formato_ensaios) {
        const int n = formatar_ensaio(dados, tempo_ms, velocidade, eletrica, soc, motivo);
        if (n <= 0 || static_cast<size_t>(n) >= sizeof(linha_csv)) return AUTONOMIA_SD_ESCREVER;
        tamanho_linha = n;
        return gravar_bytes(linha_csv, tamanho_linha, amostra ? "escrever amostra" : "escrever resumo");
    }
    const bool mpu = amostra && dados.mpu_ativo && !dados.simulado;
    const double segundos = medicoes.segundos_eletricos;
    const double wh = segundos > 0 ? medicoes.watts_segundo / calculos_veiculo::SEGUNDOS_POR_HORA : NAN;
    const uint32_t tempo_amostra_ms = amostra ? tempo_ms : medicoes.ultima_amostra_ms;
    const uint32_t esperadas = (tempo_amostra_ms - medicoes.primeira_amostra_ms + configuracao::INTERVALO_REGISTRO_TELEMETRIA_MS / 2) /
        configuracao::INTERVALO_REGISTRO_TELEMETRIA_MS;
    const uint32_t indice = amostra || medicoes.amostras == 0 ? medicoes.amostras : medicoes.amostras - 1;
    const uint32_t lacunas = esperadas > indice ? esperadas - indice : 0;
    const char* encerramento = motivo == AUTONOMIA_MANUAL ? "manual" : motivo == AUTONOMIA_TEMPO ? "tempo" :
        motivo == AUTONOMIA_DISTANCIA ? "distancia" : "";
    char valores[17][32];
    char horario[32]{};
    if (arquivo_com_hora) relogio_formatar_brasilia(relogio_utc_obter(), horario, sizeof(horario));
    const int escritos = std::snprintf(linha_csv, sizeof(linha_csv),
        "%s,%lu,%lu,%s,%s,%s,%s,%lu,%lu,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%s,%.3f,%lu,%s,%s,%s,%s,%s,%s%s%s\n",
        amostra ? "amostra" : "resumo", static_cast<unsigned long>(ciclo_atual), static_cast<unsigned long>(tempo_ms),
        condutor_csv, configuracao_atual.tipo == AUTONOMIA_TESTE_CONSUMO ? "consumo" : "velocidade",
        PISOS[configuracao_atual.piso], observacao_csv,
        static_cast<unsigned long>(configuracao_atual.duracao_s), static_cast<unsigned long>(configuracao_atual.distancia_m),
        numero(valores[0], medicoes.distancia, 6), numero(valores[1], velocidade ? dados.velocidade_kmh : NAN),
        numero(valores[2], medicoes.velocidade_maxima), numero(valores[3], eletrica ? dados.tensao_pacote_v : NAN),
        numero(valores[4], eletrica ? dados.corrente_a : NAN), numero(valores[5], eletrica ? dados.potencia_w : NAN),
        numero(valores[6], segundos > 0 ? medicoes.volts_segundo / segundos : NAN),
        numero(valores[7], segundos > 0 ? medicoes.amperes_segundo / segundos : NAN), numero(valores[8], wh, 6),
        numero(valores[9], segundos > 0 ? medicoes.amperes_segundo / calculos_veiculo::SEGUNDOS_POR_HORA : NAN, 6),
        numero(valores[10], calculos_veiculo::consumo_wh_km(wh, medicoes.distancia)),
        numero(valores[11], soc), numero(valores[12], medicoes.soc_inicial - soc), segundos,
        static_cast<unsigned long>(lacunas), amostra ? (dados.simulado ? "1" : "0") : "",
        numero(valores[13], mpu ? dados.aceleracao_x_ms2 : NAN),
        numero(valores[14], mpu ? dados.aceleracao_y_ms2 : NAN),
        numero(valores[15], mpu ? dados.aceleracao_z_ms2 : NAN),
        numero(valores[16], mpu && dados.mpu_calibrado ? dados.aceleracao_ms2 : NAN),
        encerramento, arquivo_com_hora ? "," : "", horario);
    if (escritos <= 0 || static_cast<size_t>(escritos) >= sizeof(linha_csv)) {
        ESP_LOGE(ETIQUETA, "Falha ao formatar %s do ciclo %lu em %s",
                 amostra ? "amostra" : "resumo", static_cast<unsigned long>(ciclo_atual), caminho_aberto);
        return AUTONOMIA_SD_ESCREVER;
    }
    tamanho_linha = static_cast<size_t>(escritos);
    return gravar_bytes(linha_csv, tamanho_linha, amostra ? "escrever amostra" : "escrever resumo");
}
}  // namespace

resposta_registro_autonomia_t consultar() {
    portENTER_CRITICAL(&trava);
    auto copia = estado;
    const auto inicio = inicio_publicado_us;
    const auto parada = fim_solicitado_us;
    portEXIT_CRITICAL(&trava);
    if (inicio > 0 && (copia.estado == AUTONOMIA_GRAVANDO || copia.estado == AUTONOMIA_FECHANDO)) {
        const int64_t ate_us = parada ? parada : esp_timer_get_time();
        int64_t decorrido = std::max<int64_t>(0, ate_us - inicio) / 1000;
        if (copia.duracao_s) decorrido = std::min<int64_t>(decorrido, copia.duracao_s * 1000LL);
        copia.tempo_ms = static_cast<uint32_t>(std::min<int64_t>(decorrido, UINT32_MAX));
    }
    return copia;
}

esp_err_t reservar_inicio(const solicitacao_registro_autonomia_t& pedido, uint32_t& id) {
    portENTER_CRITICAL(&trava);
    const bool gravando = estado.estado >= AUTONOMIA_ABRINDO && estado.estado <= AUTONOMIA_FECHANDO;
    const bool encerrar = pedido.operacao == AUTONOMIA_FECHAR_ENSAIO;
    const size_t tamanho_nome = std::strlen(pedido.nome);
    const bool mesmo_arquivo = strncasecmp(estado.arquivo, pedido.nome, tamanho_nome) == 0 &&
        strcasecmp(estado.arquivo + tamanho_nome, ".csv") == 0;
    esp_err_t resultado = ESP_ERR_INVALID_STATE;
    if (encerrar && mesmo_arquivo && (gravando || estado.estado == AUTONOMIA_CONSOLIDANDO)) {
        if (gravando) {
            if (!fim_solicitado_us) fim_solicitado_us = esp_timer_get_time();
            fechar_apos_sessao = true;
            estado.estado = AUTONOMIA_FECHANDO;
        }
        id = 0;
        resultado = ESP_OK;
    } else if (!gravando && estado.estado != AUTONOMIA_CONSOLIDANDO) {
        configuracao_pendente = pedido;
        estado = {};
        fim_solicitado_us = 0;
        inicio_publicado_us = 0;
        std::strcpy(estado.arquivo, pedido.nome);
        std::strcat(estado.arquivo, ".csv");
        fechar_apos_sessao = false;
        estado.estado = encerrar ? AUTONOMIA_CONSOLIDANDO : AUTONOMIA_ABRINDO;
        estado.duracao_s = pedido.duracao_s;
        estado.distancia_m = pedido.distancia_m;
        if (++sessao == 0) ++sessao;
        id = sessao;
        resultado = ESP_OK;
    }
    portEXIT_CRITICAL(&trava);
    return resultado;
}

void cancelar_inicio(uint32_t id) {
    portENTER_CRITICAL(&trava);
    if (id == sessao && inicio_publicado_us == 0) {
        estado = {};
        fechar_apos_sessao = false;
    }
    portEXIT_CRITICAL(&trava);
}

esp_err_t solicitar_parada() {
    const auto agora = esp_timer_get_time();
    portENTER_CRITICAL(&trava);
    if (estado.estado == AUTONOMIA_ABRINDO || estado.estado == AUTONOMIA_GRAVANDO) {
        fim_solicitado_us = agora;
        estado.estado = AUTONOMIA_FECHANDO;
    }
    const bool aceita = estado.estado == AUTONOMIA_FECHANDO || estado.estado == AUTONOMIA_CONCLUIDO;
    portEXIT_CRITICAL(&trava);
    return aceita ? ESP_OK : ESP_ERR_INVALID_STATE;
}

void executar_inicio(uint8_t operacao, uint32_t id, bool cartao_disponivel) {
    portENTER_CRITICAL(&trava);
    const auto copia = estado;
    const bool atual = id == sessao && (estado.estado == AUTONOMIA_ABRINDO ||
        estado.estado == AUTONOMIA_FECHANDO || estado.estado == AUTONOMIA_CONSOLIDANDO);
    if (atual) configuracao_atual = configuracao_pendente;
    portEXIT_CRITICAL(&trava);
    if (!atual) return;
    if (!cartao_disponivel) publicar_estado(AUTONOMIA_FALHOU, AUTONOMIA_ERRO_SD);
    else if (operacao == AUTONOMIA_FECHAR_ENSAIO) abrir_consolidacao(copia.arquivo);
    else abrir(copia.arquivo, operacao);
}

void gravar(const DadosTelemetriaVeiculo& dados) {
    if (arquivo < 0 || totais.ativa || dados.instante_amostra_us < inicio_us) return;
    verificar_encerramento(dados.instante_amostra_us);
    if (arquivo < 0 || totais.ativa) return;
    const auto tempo_ms = static_cast<uint32_t>((dados.instante_amostra_us - inicio_us) / 1000);
    const bool velocidade_valida = !dados.simulado && dados.velocidade_valida && std::isfinite(dados.velocidade_kmh);
    const bool eletrica_valida = !dados.simulado && dados.eletrica_valida && dados.instante_eletrica_us > 0 &&
        std::isfinite(dados.corrente_a) && std::isfinite(dados.tensao_pacote_v) && std::isfinite(dados.potencia_w);
    const bool soc_valido = eletrica_valida && dados.soc_estimado && std::isfinite(dados.carga_percentual);
    if (velocidade_valida && std::isfinite(dados.odometro_km)) {
        if (!std::isfinite(medicoes.odometro_inicial)) medicoes.odometro_inicial = dados.odometro_km;
        medicoes.distancia = std::max(0.0, dados.odometro_km - medicoes.odometro_inicial);
    }
    if (velocidade_valida)
        medicoes.velocidade_maxima = std::fmax(medicoes.velocidade_maxima, dados.velocidade_kmh);
    if (soc_valido) {
        if (!std::isfinite(medicoes.soc_inicial)) medicoes.soc_inicial = dados.carga_percentual;
        medicoes.soc_ultimo = dados.carga_percentual;
    }
    integrar_eletrica(dados, eletrica_valida);
    if (medicoes.amostras == 0) medicoes.primeira_amostra_ms = tempo_ms;
    const uint8_t erro = gravar_linha(dados, tempo_ms, velocidade_valida, eletrica_valida,
                                     soc_valido ? dados.carga_percentual : NAN, AUTONOMIA_SEM_MOTIVO);
    if (erro != AUTONOMIA_SEM_MOTIVO) {
        fechar(AUTONOMIA_SEM_MOTIVO, dados.instante_amostra_us, erro);
        return;
    }
    ++medicoes.amostras;
    medicoes.tempo_ms = tempo_ms;
    medicoes.ultima_amostra_ms = tempo_ms;
    if (tempo_ms - medicoes.ultimo_sync_ms >= INTERVALO_SYNC_MS) {
        const uint8_t erro = sincronizar();
        if (erro != AUTONOMIA_SEM_MOTIVO) {
            fechar(AUTONOMIA_SEM_MOTIVO, dados.instante_amostra_us, erro);
            return;
        }
        medicoes.ultimo_sync_ms = tempo_ms;
    }
    publicar_medicoes();
    if (velocidade_valida && configuracao_atual.distancia_m && medicoes.distancia * 1000.0 >= configuracao_atual.distancia_m)
        fechar(AUTONOMIA_DISTANCIA, dados.instante_amostra_us);
}

void verificar_prazo() {
    verificar_encerramento(esp_timer_get_time());
}

bool consolidando() { return totais.ativa; }

bool avancar_consolidacao() {
    if (!totais.ativa) return false;
    char* bloco = bloco_consolidacao_psram ? bloco_consolidacao_psram : setor_consolidacao;
    const size_t tamanho_bloco = bloco_consolidacao_psram ? TAMANHO_BLOCO_CONSOLIDACAO : sizeof(setor_consolidacao);
    const ssize_t lidos = read(arquivo, bloco, tamanho_bloco);
    if (lidos <= 0) {
        if (lidos < 0) erro_io("ler sessões para consolidar", errno);
        terminar_consolidacao(lidos < 0 ? AUTONOMIA_SD_VERIFICAR : AUTONOMIA_SEM_MOTIVO);
        return true;
    }
    for (ssize_t i = 0; i < lidos; ++i) {
        const char c = bloco[i];
        ++totais.posicao;
        if (c != '\n') {
            if (totais.tamanho < sizeof(linha_csv) - 1) linha_csv[totais.tamanho++] = c;
            else totais.linha_excedida = true;
            continue;
        }
        if (!totais.linha_excedida) {
            if (totais.tamanho && linha_csv[totais.tamanho - 1] == '\r') --totais.tamanho;
            linha_csv[totais.tamanho] = '\0';
            const uint8_t erro = processar_linha_consolidacao();
            if (erro != AUTONOMIA_SEM_MOTIVO) {
                terminar_consolidacao(erro);
                return true;
            }
        } else if (totais.inicio_linha == 0) {
            terminar_consolidacao(AUTONOMIA_CSV_INCOMPATIVEL);
            return true;
        }
        totais.inicio_linha = totais.posicao;
        totais.tamanho = 0;
        totais.linha_excedida = false;
    }
    return false;
}

void interromper() {
    if (totais.ativa) terminar_consolidacao(AUTONOMIA_ERRO_SD);
    else fechar(AUTONOMIA_SEM_MOTIVO, 0, AUTONOMIA_ERRO_SD);
}

bool consumir_falha_sd() {
    const bool falhou = falha_sd;
    falha_sd = false;
    return falhou;
}

bool arquivo_aberto(const char* nome) { return arquivo >= 0 && strcasecmp(nome_aberto, nome) == 0; }

bool em_andamento() {
    portENTER_CRITICAL(&trava);
    const bool ativo = (estado.estado >= AUTONOMIA_ABRINDO && estado.estado <= AUTONOMIA_FECHANDO) ||
        estado.estado == AUTONOMIA_CONSOLIDANDO;
    portEXIT_CRITICAL(&trava);
    return ativo;
}

void limpar_estado() {
    portENTER_CRITICAL(&trava);
    estado = {};
    portEXIT_CRITICAL(&trava);
}

size_t tamanho_cabecalho() { return sizeof(FORMATO_ENSAIOS) - 1; }
}  // namespace registro_autonomia
