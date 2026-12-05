// Orquestra descoberta, autorização e execução das atualizações OTA.
#include "nucleo/configuracao/tarefas.h"
#include "nucleo/memoria.h"
#include "servicos/manutencao/supervisao.h"
#include "servicos/manutencao/ota.h"
#include "servicos/veiculo/controle.h"

#include <algorithm>
#include <atomic>
#include <initializer_list>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gerenciadores/ota_local.h"
#include "servicos/manutencao/ota_satelites.h"
#include "nvs.h"
#include "nucleo/configuracao/ota.h"
#include "nucleo/configuracao/wifi.h"
#include "servicos/comunicacao/wifi_sessoes.h"
#include "servicos/comunicacao/relogio_http.h"
#include "servicos/comunicacao/telemetria_uart.h"
#include "protocolo_telemetria.h"
#include "protocolo_ota_satelites.h"

namespace {
constexpr char ETIQUETA[] = "servico_ota";
constexpr EventBits_t BIT_VERIFICAR = BIT0;
constexpr EventBits_t BIT_AUTORIZAR = BIT1;
constexpr EventBits_t BIT_OFERTA_ALTERADA = BIT2;
constexpr EventBits_t BIT_INTERVALO_ALTERADO = BIT3;
constexpr char ESPACO_NVS_OTA[] = "ota_config";
constexpr char CHAVE_INTERVALO[] = "intervalo_min";

struct FirmwareManifestoOta {
    char versao[32] = {};
    char url_firmware[512] = {};
    char sha256[65] = {};
    uint32_t tamanho_bytes = 0;
};

struct ManifestoOta {
    FirmwareManifestoOta mestre;
    FirmwareManifestoOta equipe;
    FirmwareManifestoOta visitantes;
};

struct RespostaHttp {
    char dados[configuracao::TAMANHO_MAXIMO_MANIFESTO_OTA + 1] = {};
    size_t tamanho = 0;
    bool excedeu_limite = false;
};

EventGroupHandle_t eventos_ota = nullptr;
SemaphoreHandle_t mutex_estado = nullptr;
TaskHandle_t tarefa_ota_handle = nullptr;
SituacaoOta situacao{};
ManifestoOta* manifesto_disponivel = nullptr;
AlvoOta alvo_autorizado = AlvoOta::Nenhum;
RespostaHttp* resposta_http = nullptr;
std::atomic<bool> iniciado{false};
enum class FaseInstalacao { Inativa, Cancelavel, Finalizando };
FaseInstalacao fase_instalacao = FaseInstalacao::Inativa;
bool cancelamento_em_andamento = false;
int64_t prazo_autorizacao_ms = 0;

bool autorizacao_no_prazo() {
    return prazo_autorizacao_ms > esp_timer_get_time() / 1000;
}

void definir_estado(EstadoServicoOta estado, esp_err_t erro = ESP_OK);
bool interpretar_versao(const char* texto, int partes[3]);

bool wifi_ocupado_para_ota(const char* operacao) {
    const ResumoWifi wifi = servico_wifi_obter_resumo();
    if (!wifi.sessao_em_andamento) return false;
    ESP_LOGW(ETIQUETA, "%s recusada: Wi-Fi ocupado pela %s", operacao,
             servico_wifi_nome_finalidade_sessao(wifi.finalidade_sessao));
    return true;
}

void registrar_memoria_ota(const char* etapa) {
    constexpr uint32_t capacidades = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ESP_LOGI(ETIQUETA, "Heap interno OTA (%s): livre %zu B, maior bloco %zu B, mínimo desde a partida %zu B",
             etapa, heap_caps_get_free_size(capacidades),
             heap_caps_get_largest_free_block(capacidades),
             heap_caps_get_minimum_free_size(capacidades));
}

class SessaoWifiOta {
public:
    SessaoWifiOta() = default;
    esp_err_t ativar(bool* ocupado = nullptr) {
        registrar_memoria_ota("antes da rede");
        const esp_err_t erro =
            servico_wifi_abrir_sessao(FinalidadeSessaoWifi::Ota, ocupado);
        ativo_ = erro == ESP_OK;
        if (ativo_) registrar_memoria_ota("rede conectada");
        return erro;
    }
    ~SessaoWifiOta() {
        if (ativo_) {
            registrar_memoria_ota("antes de fechar a rede");
            const esp_err_t erro =
                servico_wifi_encerrar_sessao(FinalidadeSessaoWifi::Ota);
            if (erro != ESP_OK) {
                ESP_LOGW(ETIQUETA, "Falha ao encerrar a sessão Wi-Fi da OTA: %s",
                         esp_err_to_name(erro));
            }
        }
    }
    SessaoWifiOta(const SessaoWifiOta&) = delete;
    SessaoWifiOta& operator=(const SessaoWifiOta&) = delete;

private:
    bool ativo_ = false;
};

uint32_t carregar_intervalo_verificacao() {
    uint32_t minutos = configuracao::INTERVALO_VERIFICACAO_OTA_PADRAO_MIN;
    nvs_handle_t armazenamento = 0;
    if (nvs_open(ESPACO_NVS_OTA, NVS_READONLY, &armazenamento) == ESP_OK) {
        uint32_t salvo = 0;
        if (nvs_get_u32(armazenamento, CHAVE_INTERVALO, &salvo) == ESP_OK &&
            salvo >= configuracao::INTERVALO_VERIFICACAO_OTA_MINIMO_MIN &&
            salvo <= configuracao::INTERVALO_VERIFICACAO_OTA_MAXIMO_MIN) {
            minutos = salvo;
        }
        nvs_close(armazenamento);
    }
    return minutos;
}

esp_err_t salvar_intervalo_verificacao(uint32_t minutos) {
    nvs_handle_t armazenamento = 0;
    esp_err_t erro = nvs_open(ESPACO_NVS_OTA, NVS_READWRITE, &armazenamento);
    if (erro == ESP_OK) erro = nvs_set_u32(armazenamento, CHAVE_INTERVALO, minutos);
    if (erro == ESP_OK) erro = nvs_commit(armazenamento);
    if (armazenamento != 0) nvs_close(armazenamento);
    return erro;
}

void definir_estado(EstadoServicoOta estado, esp_err_t erro) {
    if (mutex_estado == nullptr) return;
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    situacao.estado = estado;
    situacao.ultimo_erro = erro;
    if (erro != ESP_OK) situacao.falhas++;
    xSemaphoreGive(mutex_estado);
}

bool cancelamento_foi_solicitado() {
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    const bool solicitado = cancelamento_em_andamento;
    xSemaphoreGive(mutex_estado);
    return solicitado;
}

bool autorizar_finalizacao() {
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    const bool autorizado = fase_instalacao == FaseInstalacao::Cancelavel &&
        !cancelamento_em_andamento;
    if (autorizado) fase_instalacao = FaseInstalacao::Finalizando;
    xSemaphoreGive(mutex_estado);
    return autorizado;
}

// Chamado com mutex_estado adquirido.
void descartar_oferta_ota() {
    *manifesto_disponivel = {};
    alvo_autorizado = AlvoOta::Nenhum;
    prazo_autorizacao_ms = 0;
    situacao.versao_disponivel[0] = '\0';
    situacao.estado = EstadoServicoOta::Cancelado;
    situacao.alvo_ativo = AlvoOta::Nenhum;
    situacao.ultimo_erro = ESP_OK;
    for (auto* satelite : {&situacao.equipe, &situacao.visitantes}) {
        if (satelite->estado == EstadoOtaSatelite::AguardandoAutorizacao ||
            satelite->estado == EstadoOtaSatelite::Transferindo ||
            satelite->estado == EstadoOtaSatelite::Reiniciando) {
            satelite->estado = EstadoOtaSatelite::Cancelado;
            satelite->ultimo_erro = ESP_OK;
        }
    }
    cancelamento_em_andamento = false;
}

// Chamado com mutex_estado adquirido.
void adiar_ota_sem_rede(esp_err_t erro) {
    descartar_oferta_ota();
    situacao.estado = EstadoServicoOta::RedeIndisponivel;
    situacao.progresso = {};
    situacao.ultimo_erro = erro;
}

void concluir_cancelamento(AlvoOta alvo) {
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    descartar_oferta_ota();
    xSemaphoreGive(mutex_estado);
    ESP_LOGW(ETIQUETA, "Atualização de %s cancelada",
             servico_ota_nome_alvo(alvo));
}

esp_err_t tratar_evento_http(esp_http_client_event_t* evento) {
    if (evento->event_id == HTTP_EVENT_ON_HEADER) {
        relogio_http_processar_cabecalho(evento->header_key, evento->header_value);
        return ESP_OK;
    }
    if (evento->event_id != HTTP_EVENT_ON_DATA || evento->data == nullptr ||
        evento->data_len <= 0) {
        return ESP_OK;
    }
    const int codigo_http = esp_http_client_get_status_code(evento->client);
    if (codigo_http >= 300 && codigo_http < 400) {
        // Não misturar uma eventual página de redirecionamento do GitHub com
        // o JSON recebido na requisição seguinte.
        return ESP_OK;
    }
    auto* resposta = static_cast<RespostaHttp*>(evento->user_data);
    if (resposta == nullptr) return ESP_ERR_INVALID_ARG;
    const size_t recebido = static_cast<size_t>(evento->data_len);
    if (resposta->tamanho + recebido > configuracao::TAMANHO_MAXIMO_MANIFESTO_OTA) {
        resposta->excedeu_limite = true;
        return ESP_FAIL;
    }
    std::memcpy(&resposta->dados[resposta->tamanho], evento->data, recebido);
    resposta->tamanho += recebido;
    resposta->dados[resposta->tamanho] = '\0';
    return ESP_OK;
}

bool copiar_texto_json(cJSON* raiz, const char* chave, char* destino, size_t capacidade) {
    cJSON* item = cJSON_GetObjectItemCaseSensitive(raiz, chave);
    if (!cJSON_IsString(item) || item->valuestring == nullptr || item->valuestring[0] == '\0' ||
        std::strlen(item->valuestring) >= capacidade) {
        return false;
    }
    std::strcpy(destino, item->valuestring);
    return true;
}

bool ler_firmware_manifesto(cJSON* objeto, FirmwareManifestoOta* firmware) {
    if (!cJSON_IsObject(objeto) || firmware == nullptr) return false;
    cJSON* tamanho = cJSON_GetObjectItemCaseSensitive(objeto, "tamanho_bytes");
    const bool valido = copiar_texto_json(objeto, "versao", firmware->versao,
                                          sizeof(firmware->versao)) &&
                        copiar_texto_json(objeto, "url_firmware",
                                          firmware->url_firmware,
                                          sizeof(firmware->url_firmware)) &&
                        copiar_texto_json(objeto, "sha256", firmware->sha256,
                                          sizeof(firmware->sha256)) &&
                        cJSON_IsNumber(tamanho) && tamanho->valuedouble > 0 &&
                        tamanho->valuedouble <= UINT32_MAX;
    if (!valido || std::strncmp(firmware->url_firmware, "https://", 8) != 0 ||
        !gerenciador_ota_sha256_valido(firmware->sha256)) return false;
    firmware->tamanho_bytes = static_cast<uint32_t>(tamanho->valuedouble);
    return true;
}

esp_err_t baixar_manifesto(ManifestoOta* manifesto) {
    if (manifesto == nullptr) return ESP_ERR_INVALID_ARG;
    if (resposta_http == nullptr) return ESP_ERR_INVALID_STATE;
    std::memset(resposta_http, 0, sizeof(*resposta_http));

    esp_http_client_config_t configuracao_http{};
    configuracao_http.url = configuracao::ENDERECO_MANIFESTO_OTA;
    configuracao_http.event_handler = tratar_evento_http;
    configuracao_http.user_data = resposta_http;
    configuracao_http.crt_bundle_attach = esp_crt_bundle_attach;
    configuracao_http.timeout_ms = static_cast<int>(configuracao::TEMPO_LIMITE_HTTP_MS);
    configuracao_http.buffer_size_tx = configuracao::TAMANHO_BUFFER_HTTP_TX;
    configuracao_http.max_redirection_count = configuracao::MAXIMO_REDIRECIONAMENTOS_OTA;
    configuracao_http.keep_alive_enable = true;
    configuracao_http.user_agent = "UFSM-Carro-Mestre-Manifesto/1";

    esp_http_client_handle_t cliente = esp_http_client_init(&configuracao_http);
    if (cliente == nullptr) return ESP_ERR_NO_MEM;
    esp_err_t erro = esp_http_client_perform(cliente);
    const int codigo_http = esp_http_client_get_status_code(cliente);
    esp_http_client_cleanup(cliente);

    if (erro != ESP_OK) {
        ESP_LOGE(ETIQUETA, "Não foi possível baixar o manifesto da atualização: %s",
                 esp_err_to_name(erro));
        return erro;
    }
    if (codigo_http != 200) {
        ESP_LOGE(ETIQUETA,
                 "O servidor respondeu HTTP %d ao buscar o manifesto; confira o release e seus arquivos",
                 codigo_http);
        return ESP_ERR_HTTP_BASE;
    }
    if (resposta_http->excedeu_limite || resposta_http->tamanho == 0) {
        ESP_LOGE(ETIQUETA, "Manifesto vazio ou maior que %u bytes",
                 static_cast<unsigned>(configuracao::TAMANHO_MAXIMO_MANIFESTO_OTA));
        return ESP_ERR_INVALID_SIZE;
    }

    cJSON* raiz = cJSON_ParseWithLength(resposta_http->dados,
                                        resposta_http->tamanho);
    if (raiz == nullptr) return ESP_ERR_INVALID_RESPONSE;
    cJSON* formato = cJSON_GetObjectItemCaseSensitive(raiz, "versao_formato");
    bool estrutura_valida = false;
    if (cJSON_IsNumber(formato) && formato->valueint == 2) {
        cJSON* firmwares = cJSON_GetObjectItemCaseSensitive(raiz, "firmwares");
        estrutura_valida = cJSON_IsObject(firmwares) &&
            ler_firmware_manifesto(cJSON_GetObjectItemCaseSensitive(
                                      firmwares, "mestre-s3"), &manifesto->mestre) &&
            ler_firmware_manifesto(cJSON_GetObjectItemCaseSensitive(
                                      firmwares, "equipe-s3"), &manifesto->equipe) &&
            ler_firmware_manifesto(cJSON_GetObjectItemCaseSensitive(
                                      firmwares, "visitantes-s3"), &manifesto->visitantes) &&
            std::strlen(manifesto->equipe.versao) < OTA_SATELITE_TAMANHO_VERSAO &&
            std::strlen(manifesto->visitantes.versao) < OTA_SATELITE_TAMANHO_VERSAO;
    }
    int partes_mestre[3]{};
    int partes_equipe[3]{};
    int partes_visitantes[3]{};
    estrutura_valida = estrutura_valida &&
        interpretar_versao(manifesto->mestre.versao, partes_mestre) &&
        interpretar_versao(manifesto->equipe.versao, partes_equipe) &&
        interpretar_versao(manifesto->visitantes.versao, partes_visitantes) &&
        partes_equipe[0] <= UINT8_MAX && partes_equipe[1] <= UINT8_MAX &&
        partes_equipe[2] <= UINT8_MAX && partes_visitantes[0] <= UINT8_MAX &&
        partes_visitantes[1] <= UINT8_MAX && partes_visitantes[2] <= UINT8_MAX;
    cJSON_Delete(raiz);

    if (!estrutura_valida) {
        ESP_LOGE(ETIQUETA,
                 "Manifesto OTA inválido: esperado formato 2 com mestre, equipe e visitantes");
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

bool interpretar_versao(const char* texto, int partes[3]) {
    if (texto == nullptr) return false;
    const char* cursor = texto[0] == 'v' || texto[0] == 'V' ? texto + 1 : texto;
    for (int indice = 0; indice < 3; indice++) {
        if (!std::isdigit(static_cast<unsigned char>(*cursor))) return false;
        char* fim = nullptr;
        long valor = std::strtol(cursor, &fim, 10);
        if (valor < 0 || valor > 65535 || fim == cursor) return false;
        partes[indice] = static_cast<int>(valor);
        if (indice < 2) {
            if (*fim != '.') return false;
            cursor = fim + 1;
        } else if (*fim != '\0' && *fim != '-') {
            return false;
        }
    }
    return true;
}

bool versao_mais_nova(const char* candidata, const char* atual) {
    int nova[3]{};
    int instalada[3]{};
    if (!interpretar_versao(candidata, nova) || !interpretar_versao(atual, instalada)) {
        ESP_LOGE(ETIQUETA, "Versão inválida: disponível='%s' atual='%s'", candidata, atual);
        return false;
    }
    for (int indice = 0; indice < 3; indice++) {
        if (nova[indice] != instalada[indice]) return nova[indice] > instalada[indice];
    }
    return false;
}

bool satelite_em_observacao(uint32_t capacidades) {
    constexpr uint32_t mascara = CAPACIDADE_SATELITE_OTA_ESTADO_BOOT |
        ESTADO_SATELITE_OTA_EM_OBSERVACAO;
    return (capacidades & mascara) == mascara;
}

void atualizar_etapa_satelite(SituacaoOtaSatelite& estado, uint32_t capacidades) {
    estado.acompanhando_validacao = true;
    estado.progresso_etapa_conhecido = (capacidades & CAPACIDADE_SATELITE_OTA_PROGRESSO) != 0;
    estado.estado = estado.progresso_etapa_conhecido && (capacidades & ESTADO_SATELITE_OTA_VALIDANDO)
        ? EstadoOtaSatelite::Validando : EstadoOtaSatelite::EmObservacao;
    const uint32_t percentual =
        (capacidades >> SATELITE_OTA_PROGRESSO_DESLOCAMENTO) & SATELITE_OTA_PROGRESSO_MASCARA;
    estado.progresso.percentual_decimos =
        estado.progresso_etapa_conhecido ? std::min<uint32_t>(percentual, 100u) * 10u : 0u;
}

SituacaoOtaSatelite avaliar_satelite(const EstatisticasLinkTelemetria& link,
                                     const FirmwareManifestoOta& firmware) {
    SituacaoOtaSatelite resultado{};
    std::strncpy(resultado.versao_disponivel, firmware.versao,
                 sizeof(resultado.versao_disponivel) - 1);
    resultado.progresso.tamanho_total = firmware.tamanho_bytes;
    if (!link.respondeu || link.idade_ultima_confirmacao_ms > 5000) {
        resultado.estado = EstadoOtaSatelite::Indisponivel;
        return resultado;
    }
    std::snprintf(resultado.versao_atual, sizeof(resultado.versao_atual),
                  "%u.%u.%u", static_cast<unsigned>(link.versao_maior),
                  static_cast<unsigned>(link.versao_menor),
                  static_cast<unsigned>(link.versao_correcao));
    if ((link.capacidades & CAPACIDADE_SATELITE_OTA_UART) == 0) {
        resultado.estado = EstadoOtaSatelite::NaoSuportado;
        return resultado;
    }
    if (satelite_em_observacao(link.capacidades)) {
        atualizar_etapa_satelite(resultado, link.capacidades);
    } else if (firmware.versao[0] != '\0') {
        resultado.estado = versao_mais_nova(firmware.versao, resultado.versao_atual)
            ? EstadoOtaSatelite::AguardandoAutorizacao : EstadoOtaSatelite::Atualizado;
    }
    return resultado;
}

bool estado_satelite_reconciliavel(EstadoOtaSatelite estado) {
    return estado == EstadoOtaSatelite::Desconhecido ||
           estado == EstadoOtaSatelite::Indisponivel ||
           estado == EstadoOtaSatelite::NaoSuportado ||
           estado == EstadoOtaSatelite::Atualizado ||
           estado == EstadoOtaSatelite::AguardandoAutorizacao ||
           estado == EstadoOtaSatelite::Falha;
}

// A confirmação do boot vem da UART e continua sendo observada mesmo se
// outra atualização estiver ativa ou o manifesto não estiver disponível.
void reconciliar_satelite(SituacaoOtaSatelite& atual, const EstatisticasLinkTelemetria& link,
                           const FirmwareManifestoOta& firmware, AlvoOta alvo,
                           bool atualizar_oferta) {
    if (atual.estado == EstadoOtaSatelite::Transferindo ||
        atual.estado == EstadoOtaSatelite::Reiniciando) return;

    const SituacaoOtaSatelite avaliado = avaliar_satelite(link, firmware);
    const bool acompanhado = atual.acompanhando_validacao ||
        atual.estado == EstadoOtaSatelite::Concluido;
    if (avaliado.versao_atual[0] == '\0') {
        if (atual.acompanhando_validacao) {
            atual.estado = EstadoOtaSatelite::Indisponivel;
            atual.progresso.percentual_decimos = 0;
        } else if (atualizar_oferta && estado_satelite_reconciliavel(atual.estado)) {
            atual = avaliado;
        }
        return;
    }

    if (acompanhado && versao_mais_nova(atual.versao_atual, avaliado.versao_atual)) {
        atual.estado = EstadoOtaSatelite::Revertido;
        atual.acompanhando_validacao = false;
        atual.ultimo_erro = ESP_ERR_INVALID_VERSION;
        std::strcpy(atual.versao_atual, avaliado.versao_atual);
        ++situacao.falhas;
        ESP_LOGW(ETIQUETA, "%s voltou a uma versão anterior", servico_ota_nome_alvo(alvo));
        return;
    }

    if (avaliado.acompanhando_validacao) {
        if (std::strcmp(atual.versao_atual, avaliado.versao_atual) != 0) atual = avaliado;
        atualizar_etapa_satelite(atual, link.capacidades);
        return;
    }

    if (atual.acompanhando_validacao) {
        atual.acompanhando_validacao = false;
        atual.estado = (link.capacidades & CAPACIDADE_SATELITE_OTA_ESTADO_BOOT) != 0
            ? EstadoOtaSatelite::Concluido : EstadoOtaSatelite::Retornou;
        atual.ultimo_erro = ESP_OK;
        std::strcpy(atual.versao_atual, avaliado.versao_atual);
        if (atual.estado == EstadoOtaSatelite::Concluido) {
            atual.progresso.percentual_decimos = 1000;
            ++situacao.conclusoes;
            situacao.ultimo_alvo_concluido = alvo;
        }
        return;
    }

    if (atualizar_oferta &&
        (estado_satelite_reconciliavel(atual.estado) ||
         ((atual.estado == EstadoOtaSatelite::Concluido ||
           atual.estado == EstadoOtaSatelite::Retornou) &&
          avaliado.estado == EstadoOtaSatelite::AguardandoAutorizacao))) {
        atual = avaliado;
    }
}

void reconciliar_satelites_com_enlace_atual() {
    if (mutex_estado == nullptr) return;
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    const auto equipe = servico_telemetria_obter_estatisticas_link(SateliteTelemetria::Equipe);
    const auto visitantes = servico_telemetria_obter_estatisticas_link(SateliteTelemetria::Visitantes);

    const bool atualizar_ofertas =
        (situacao.estado == EstadoServicoOta::Atualizado ||
         situacao.estado == EstadoServicoOta::AguardandoAutorizacao) &&
        manifesto_disponivel->equipe.versao[0] != '\0' &&
        manifesto_disponivel->visitantes.versao[0] != '\0' &&
        alvo_autorizado == AlvoOta::Nenhum &&
        fase_instalacao == FaseInstalacao::Inativa;

    // Evita reclassificar um alvo que já foi escolhido pela instalação em curso.
    if (fase_instalacao == FaseInstalacao::Inativa || situacao.alvo_ativo != AlvoOta::Equipe) {
        reconciliar_satelite(situacao.equipe, equipe, manifesto_disponivel->equipe,
                             AlvoOta::Equipe, atualizar_ofertas);
    }
    if (fase_instalacao == FaseInstalacao::Inativa || situacao.alvo_ativo != AlvoOta::Visitantes) {
        reconciliar_satelite(situacao.visitantes, visitantes, manifesto_disponivel->visitantes,
                             AlvoOta::Visitantes, atualizar_ofertas);
    }
    if (atualizar_ofertas) {
        const bool possui_pendente = situacao.versao_disponivel[0] != '\0' ||
            situacao.equipe.estado == EstadoOtaSatelite::AguardandoAutorizacao ||
            situacao.visitantes.estado == EstadoOtaSatelite::AguardandoAutorizacao;
        situacao.estado = possui_pendente ? EstadoServicoOta::AguardandoAutorizacao
                                          : EstadoServicoOta::Atualizado;
        if (!possui_pendente) prazo_autorizacao_ms = 0;
        else if (prazo_autorizacao_ms == 0) {
            prazo_autorizacao_ms = esp_timer_get_time() / 1000 +
                configuracao::TEMPO_LIMITE_AUTORIZACAO_OTA_MS;
        }
    }
    xSemaphoreGive(mutex_estado);
}

esp_err_t verificar_atualizacao() {
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    situacao.verificacoes++;
    xSemaphoreGive(mutex_estado);
    definir_estado(EstadoServicoOta::AguardandoRede);
    SessaoWifiOta sessao_wifi;
    ManifestoOta recebido{};
    bool rede_indisponivel = false;
    esp_err_t erro = sessao_wifi.ativar();
    if (erro == ESP_OK) {
        definir_estado(EstadoServicoOta::Verificando);
        ESP_LOGI(ETIQUETA, "Verificando se existe uma nova versão do firmware...");
        erro = baixar_manifesto(&recebido);
        rede_indisponivel = erro != ESP_OK && !servico_wifi_obter_resumo().conectado;
    } else {
        rede_indisponivel = true;
    }
    if (erro != ESP_OK) {
        if (rede_indisponivel) {
            xSemaphoreTake(mutex_estado, portMAX_DELAY);
            adiar_ota_sem_rede(erro);
            xSemaphoreGive(mutex_estado);
            ESP_LOGW(ETIQUETA, "Verificação OTA adiada: Wi-Fi indisponível (%s)",
                     esp_err_to_name(erro));
        } else {
            definir_estado(EstadoServicoOta::Falha, erro);
        }
        return erro;
    }

    const char* versao_atual = esp_app_get_description()->version;
    const bool mestre_pendente = versao_mais_nova(recebido.mestre.versao, versao_atual);
    const SituacaoOtaSatelite equipe = avaliar_satelite(
        servico_telemetria_obter_estatisticas_link(SateliteTelemetria::Equipe),
        recebido.equipe);
    const SituacaoOtaSatelite visitantes = avaliar_satelite(
        servico_telemetria_obter_estatisticas_link(SateliteTelemetria::Visitantes),
        recebido.visitantes);
    const bool possui_pendente = mestre_pendente ||
        equipe.estado == EstadoOtaSatelite::AguardandoAutorizacao ||
        visitantes.estado == EstadoOtaSatelite::AguardandoAutorizacao;
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    *manifesto_disponivel = recebido;
    if (!situacao.equipe.acompanhando_validacao) situacao.equipe = equipe;
    if (!situacao.visitantes.acompanhando_validacao) situacao.visitantes = visitantes;
    if (mestre_pendente) {
        std::strcpy(situacao.versao_disponivel, recebido.mestre.versao);
    } else {
        situacao.versao_disponivel[0] = '\0';
    }
    situacao.estado = possui_pendente ? EstadoServicoOta::AguardandoAutorizacao
                                      : EstadoServicoOta::Atualizado;
    situacao.alvo_ativo = AlvoOta::Nenhum;
    if (!possui_pendente) prazo_autorizacao_ms = 0;
    else if (prazo_autorizacao_ms == 0) {
        prazo_autorizacao_ms = esp_timer_get_time() / 1000 +
            configuracao::TEMPO_LIMITE_AUTORIZACAO_OTA_MS;
    }
    situacao.ultimo_erro = ESP_OK;
    xSemaphoreGive(mutex_estado);
    ESP_LOGI(ETIQUETA, "Resultado OTA: mestre=%s | equipe=%s | visitantes=%s",
             mestre_pendente ? "atualização disponível" : "atualizado",
             servico_ota_nome_estado_satelite(equipe.estado),
             servico_ota_nome_estado_satelite(visitantes.estado));
    if (possui_pendente) {
        ESP_LOGW(ETIQUETA,
                 "Há firmware novo aguardando autorização OTA por até %lu segundo(s)",
                 static_cast<unsigned long>(
                     configuracao::TEMPO_LIMITE_AUTORIZACAO_OTA_MS / 1000));
    } else {
        ESP_LOGI(ETIQUETA, "Todos os alvos acessíveis já usam as versões mais recentes");
    }
    return ESP_OK;
}

void calcular_progresso(ProgressoTransferenciaOta* progresso, uint32_t bytes,
                        uint32_t total, uint32_t decorrido_ms) {
    progresso->bytes_transferidos = bytes;
    progresso->tamanho_total = total;
    progresso->tempo_decorrido_ms = decorrido_ms;
    progresso->percentual_decimos = total == 0
        ? 0 : (bytes >= total ? 1000u : static_cast<uint32_t>(
              (static_cast<uint64_t>(bytes) * 1000u) / total));
    progresso->taxa_bytes_por_segundo = decorrido_ms == 0
                                      ? 0
                                      : static_cast<uint32_t>(
                                            (static_cast<uint64_t>(bytes) * 1000u) /
                                            decorrido_ms);
    const uint32_t restantes = bytes >= total ? 0 : total - bytes;
    progresso->tempo_restante_segundos = progresso->taxa_bytes_por_segundo == 0
        ? 0 : (restantes + progresso->taxa_bytes_por_segundo - 1) /
              progresso->taxa_bytes_por_segundo;
}

void atualizar_progresso_satelite(uint32_t bytes, uint32_t total,
                                  uint32_t decorrido_ms) {
    servico_supervisao_informar_atividade(ModuloSupervisionado::Ota,
        "servico_ota", "transferindo satelite", 180000);
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    SituacaoOtaSatelite* alvo = situacao.alvo_ativo == AlvoOta::Equipe
                                    ? &situacao.equipe : &situacao.visitantes;
    const uint32_t percentual_anterior = alvo->progresso.percentual_decimos;
    calcular_progresso(&alvo->progresso, bytes, total, decorrido_ms);
    const uint32_t percentual = alvo->progresso.percentual_decimos;
    const uint32_t taxa = alvo->progresso.taxa_bytes_por_segundo;
    const AlvoOta nome_alvo = situacao.alvo_ativo;
    xSemaphoreGive(mutex_estado);
    if (percentual / 100u != percentual_anterior / 100u || percentual == 1000u) {
        ESP_LOGI(ETIQUETA, "OTA %s: %lu.%lu%% (%lu/%lu bytes, %.2f MB/s)",
                 servico_ota_nome_alvo(nome_alvo),
                 static_cast<unsigned long>(percentual / 10u),
                 static_cast<unsigned long>(percentual % 10u),
                 static_cast<unsigned long>(bytes), static_cast<unsigned long>(total),
                 taxa / (1024.0 * 1024.0));
    }
}

void atualizar_progresso_mestre(uint32_t bytes, uint32_t total,
                                uint32_t decorrido_ms) {
    servico_supervisao_informar_atividade(ModuloSupervisionado::Ota,
        "servico_ota", "download/gravacao mestre", 180000);
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    calcular_progresso(&situacao.progresso, bytes, total, decorrido_ms);
    xSemaphoreGive(mutex_estado);
}

esp_err_t executar_atualizacao_mestre(const FirmwareManifestoOta& firmware) {
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    situacao.estado = EstadoServicoOta::Baixando;
    situacao.alvo_ativo = AlvoOta::Mestre;
    situacao.progresso = {};
    situacao.progresso.tamanho_total = firmware.tamanho_bytes;
    xSemaphoreGive(mutex_estado);
    ESP_LOGW(ETIQUETA,
             "Atualização do mestre para %s autorizada. Iniciando download seguro",
             firmware.versao);
    ConfiguracaoOta configuracao_gerenciador{};
    configuracao_gerenciador.endereco_https = firmware.url_firmware;
    configuracao_gerenciador.versao_esperada = firmware.versao;
    configuracao_gerenciador.sha256_esperado = firmware.sha256;
    configuracao_gerenciador.tempo_limite_ms = configuracao::TEMPO_LIMITE_HTTP_MS;
    configuracao_gerenciador.tamanho_esperado = firmware.tamanho_bytes;
    configuracao_gerenciador.tamanho_buffer_http_tx =
        configuracao::TAMANHO_BUFFER_HTTP_TX;
    configuracao_gerenciador.observador_progresso = atualizar_progresso_mestre;

    esp_err_t erro = gerenciador_ota_iniciar(configuracao_gerenciador);
    if (erro == ESP_OK) {
        erro = gerenciador_ota_executar(cancelamento_foi_solicitado, autorizar_finalizacao, [] {
            return servico_wifi_restabelecer_sessao(FinalidadeSessaoWifi::Ota,
                configuracao::TEMPO_RECONEXAO_WIFI_OTA_MS);
        });
    }
    registrar_memoria_ota("fim da transferência ao Mestre");
    if (erro != ESP_OK) {
        if (cancelamento_foi_solicitado()) {
            concluir_cancelamento(AlvoOta::Mestre);
            return erro;
        }
        definir_estado(EstadoServicoOta::Falha, erro);
        ESP_LOGE(ETIQUETA,
                 "A atualização do mestre falhou: %s. O firmware atual continua ativo",
                 esp_err_to_name(erro));
        return erro;
    }
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    situacao.conclusoes++;
    situacao.ultimo_alvo_concluido = AlvoOta::Mestre;
    xSemaphoreGive(mutex_estado);
    definir_estado(EstadoServicoOta::Aplicado);
    ESP_LOGW(ETIQUETA, "Firmware do mestre validado. Reinício em 3 segundos");
    vTaskDelay(pdMS_TO_TICKS(3000));
    esp_restart();
    return ESP_OK;
}

esp_err_t aguardar_confirmacao_satelite(AlvoOta alvo, const FirmwareManifestoOta& firmware,
                                        uint32_t& capacidades) {
    int esperada[3]{};
    if (!interpretar_versao(firmware.versao, esperada)) return ESP_ERR_INVALID_VERSION;
    const SateliteTelemetria satelite = alvo == AlvoOta::Equipe
        ? SateliteTelemetria::Equipe : SateliteTelemetria::Visitantes;
    const int64_t limite_ms = esp_timer_get_time() / 1000 +
        configuracao::TEMPO_LIMITE_CONFIRMACAO_SATELITE_MS;
    do {
        const auto link = servico_telemetria_obter_estatisticas_link(satelite);
        if (link.respondeu && link.idade_ultima_confirmacao_ms <= 5000u &&
            link.versao_maior == esperada[0] && link.versao_menor == esperada[1] &&
            link.versao_correcao == esperada[2]) {
            capacidades = link.capacidades;
            return ESP_OK;
        }
        vTaskDelay(pdMS_TO_TICKS(configuracao::INTERVALO_CONFIRMACAO_SATELITE_MS));
    } while (esp_timer_get_time() / 1000 < limite_ms);
    return ESP_ERR_TIMEOUT;
}

esp_err_t executar_atualizacao_satelite(
    AlvoOta alvo, const FirmwareManifestoOta& firmware) {
    const SateliteTelemetria satelite = alvo == AlvoOta::Equipe
                                            ? SateliteTelemetria::Equipe
                                            : SateliteTelemetria::Visitantes;
    const SituacaoOtaSatelite pre_validacao = avaliar_satelite(
        servico_telemetria_obter_estatisticas_link(satelite), firmware);
    if (pre_validacao.estado == EstadoOtaSatelite::Atualizado ||
        (pre_validacao.acompanhando_validacao &&
         !versao_mais_nova(firmware.versao, pre_validacao.versao_atual))) {
        xSemaphoreTake(mutex_estado, portMAX_DELAY);
        SituacaoOtaSatelite* estado = alvo == AlvoOta::Equipe
                                          ? &situacao.equipe
                                          : &situacao.visitantes;
        *estado = pre_validacao;
        xSemaphoreGive(mutex_estado);
        ESP_LOGI(ETIQUETA,
                 "OTA de %s dispensada: a versão esperada já está ativa",
                 servico_ota_nome_alvo(alvo));
        return ESP_OK;
    }
    if (pre_validacao.estado != EstadoOtaSatelite::AguardandoAutorizacao) {
        xSemaphoreTake(mutex_estado, portMAX_DELAY);
        SituacaoOtaSatelite* estado = alvo == AlvoOta::Equipe
                                          ? &situacao.equipe
                                          : &situacao.visitantes;
        *estado = pre_validacao;
        estado->ultimo_erro = ESP_ERR_INVALID_STATE;
        situacao.estado = EstadoServicoOta::AguardandoAutorizacao;
        situacao.alvo_ativo = AlvoOta::Nenhum;
        situacao.ultimo_erro = ESP_ERR_INVALID_STATE;
        xSemaphoreGive(mutex_estado);
        ESP_LOGW(ETIQUETA,
                 "OTA de %s adiada após pré-validação: %s",
                 servico_ota_nome_alvo(alvo),
                 servico_ota_nome_estado_satelite(pre_validacao.estado));
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    SituacaoOtaSatelite* estado = alvo == AlvoOta::Equipe
                                      ? &situacao.equipe : &situacao.visitantes;
    estado->estado = EstadoOtaSatelite::Transferindo;
    estado->progresso = {};
    estado->progresso.tamanho_total = firmware.tamanho_bytes;
    estado->ultimo_erro = ESP_OK;
    situacao.estado = EstadoServicoOta::Baixando;
    situacao.alvo_ativo = alvo;
    situacao.progresso = {};
    xSemaphoreGive(mutex_estado);

    ConfiguracaoTransferenciaOtaSatelite transferencia{};
    transferencia.destino = alvo == AlvoOta::Equipe
                                ? DestinoUart::Equipe : DestinoUart::Visitantes;
    transferencia.endereco_https = firmware.url_firmware;
    transferencia.versao = firmware.versao;
    transferencia.sha256 = firmware.sha256;
    transferencia.tamanho_bytes = firmware.tamanho_bytes;
    const EstatisticasLinkTelemetria link =
        servico_telemetria_obter_estatisticas_link(
            alvo == AlvoOta::Equipe ? SateliteTelemetria::Equipe
                                    : SateliteTelemetria::Visitantes);
    transferencia.tamanho_bloco =
        (link.capacidades & CAPACIDADE_SATELITE_OTA_BLOCO_4096) != 0
            ? OTA_SATELITE_TAMANHO_MAXIMO_CARGA
            : OTA_SATELITE_TAMANHO_CARGA_COMPATIVEL;
    transferencia.tempo_limite_http_ms = configuracao::TEMPO_LIMITE_HTTP_MS;
    servico_telemetria_definir_ota_satelite_ativa(transferencia.destino, true);
    bool finalizacao_incerta = false;
    esp_err_t erro = cancelamento_foi_solicitado()
                         ? ESP_ERR_INVALID_STATE
                         : transporte_ota_satelites_executar(
                               transferencia, atualizar_progresso_satelite,
                               cancelamento_foi_solicitado, autorizar_finalizacao,
                               finalizacao_incerta);
    servico_telemetria_definir_ota_satelite_ativa(transferencia.destino, false);
    registrar_memoria_ota("fim da transferência ao satélite");

    if (erro != ESP_OK && cancelamento_foi_solicitado()) {
        concluir_cancelamento(alvo);
        return erro;
    }

    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    estado = alvo == AlvoOta::Equipe ? &situacao.equipe : &situacao.visitantes;
    const bool aguardar_boot = erro == ESP_OK || finalizacao_incerta;
    estado->ultimo_erro = aguardar_boot ? ESP_OK : erro;
    estado->estado = aguardar_boot ? EstadoOtaSatelite::Reiniciando
                                    : EstadoOtaSatelite::Falha;
    situacao.estado = aguardar_boot ? EstadoServicoOta::Baixando : EstadoServicoOta::Falha;
    situacao.ultimo_erro = estado->ultimo_erro;
    if (!aguardar_boot) {
        ++situacao.falhas;
        fase_instalacao = FaseInstalacao::Cancelavel;
    }
    xSemaphoreGive(mutex_estado);
    if (!aguardar_boot) {
        ESP_LOGE(ETIQUETA, "OTA do satélite %s falhou: %s; firmware anterior preservado",
                 servico_ota_nome_alvo(alvo), esp_err_to_name(erro));
        return erro;
    }
    ESP_LOGI(ETIQUETA, "%s: aguardando a nova versão responder (%s)",
             servico_ota_nome_alvo(alvo),
             finalizacao_incerta ? "ACK final ausente" : "ACK final recebido");
    uint32_t capacidades = 0;
    erro = aguardar_confirmacao_satelite(alvo, firmware, capacidades);
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    estado = alvo == AlvoOta::Equipe ? &situacao.equipe : &situacao.visitantes;
    estado->ultimo_erro = erro;
    estado->estado = EstadoOtaSatelite::Falha;
    estado->acompanhando_validacao = false;
    if (erro == ESP_OK) {
        std::strncpy(estado->versao_atual, firmware.versao, sizeof(estado->versao_atual) - 1);
        if (satelite_em_observacao(capacidades)) {
            atualizar_etapa_satelite(*estado, capacidades);
        } else if ((capacidades & CAPACIDADE_SATELITE_OTA_ESTADO_BOOT) != 0) {
            estado->estado = EstadoOtaSatelite::Concluido;
            ++situacao.conclusoes;
            situacao.ultimo_alvo_concluido = alvo;
        } else {
            estado->estado = EstadoOtaSatelite::Retornou;
        }
    }
    fase_instalacao = FaseInstalacao::Cancelavel;
    const bool ainda_pendente = situacao.versao_disponivel[0] != '\0' ||
        situacao.equipe.estado == EstadoOtaSatelite::AguardandoAutorizacao ||
        situacao.visitantes.estado == EstadoOtaSatelite::AguardandoAutorizacao;
    situacao.estado = erro != ESP_OK
                          ? EstadoServicoOta::Falha
                          : ainda_pendente
                                ? EstadoServicoOta::AguardandoAutorizacao
                                : EstadoServicoOta::Atualizado;
    situacao.ultimo_erro = erro;
    if (erro != ESP_OK) situacao.falhas++;
    if (erro == ESP_OK) situacao.alvo_ativo = AlvoOta::Nenhum;
    xSemaphoreGive(mutex_estado);
    if (erro != ESP_OK) {
        ESP_LOGE(ETIQUETA,
                 "O satélite %s não confirmou a versão %s após reiniciar; sequência interrompida",
                 servico_ota_nome_alvo(alvo), firmware.versao);
        return erro;
    }
    ESP_LOGI(ETIQUETA, "Satélite %s voltou executando a versão %s",
             servico_ota_nome_alvo(alvo), firmware.versao);
    return ESP_OK;
}

esp_err_t executar_atualizacao_todos(
    const ManifestoOta& manifesto, bool atualizar_equipe,
    bool atualizar_visitantes, bool atualizar_mestre) {
    ESP_LOGW(ETIQUETA,
             "Atualização conjunta autorizada: satélites primeiro, mestre por último");
    esp_err_t erro = ESP_OK;
    if (atualizar_equipe) {
        erro = executar_atualizacao_satelite(AlvoOta::Equipe,
                                             manifesto.equipe);
    }
    if (erro == ESP_OK && atualizar_visitantes) {
        erro = executar_atualizacao_satelite(AlvoOta::Visitantes,
                                             manifesto.visitantes);
    }
    if (erro != ESP_OK) {
        ESP_LOGE(ETIQUETA,
                 "Atualização conjunta interrompida antes do mestre: %s",
                 esp_err_to_name(erro));
        return erro;
    }
    if (atualizar_mestre) {
        return executar_atualizacao_mestre(manifesto.mestre);
    }

    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    situacao.estado = EstadoServicoOta::Atualizado;
    situacao.alvo_ativo = AlvoOta::Nenhum;
    situacao.ultimo_erro = ESP_OK;
    xSemaphoreGive(mutex_estado);
    ESP_LOGI(ETIQUETA,
             "Atualização conjunta concluída; o mestre já estava atualizado");
    return ESP_OK;
}

void executar_atualizacao_autorizada() {
    ManifestoOta manifesto{};
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    const AlvoOta alvo = alvo_autorizado;
    if (situacao.estado != EstadoServicoOta::AguardandoAutorizacao ||
        alvo == AlvoOta::Nenhum || !autorizacao_no_prazo()) {
        xSemaphoreGive(mutex_estado);
        ESP_LOGW(ETIQUETA,
                 "A instalação não foi iniciada porque não existe atualização pendente");
        return;
    }
    manifesto = *manifesto_disponivel;
    const bool atualizar_mestre = situacao.versao_disponivel[0] != '\0';
    const bool atualizar_equipe =
        situacao.equipe.estado == EstadoOtaSatelite::AguardandoAutorizacao;
    const bool atualizar_visitantes =
        situacao.visitantes.estado == EstadoOtaSatelite::AguardandoAutorizacao;
    fase_instalacao = FaseInstalacao::Cancelavel;
    situacao.estado = EstadoServicoOta::AguardandoRede;
    situacao.alvo_ativo = alvo;
    situacao.ultimo_erro = ESP_OK;
    xSemaphoreGive(mutex_estado);

    SessaoWifiOta sessao_wifi;
    bool wifi_ocupado = false;
    const esp_err_t erro_wifi = cancelamento_foi_solicitado()
        ? ESP_ERR_INVALID_STATE : sessao_wifi.ativar(&wifi_ocupado);

    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    const bool cancelada = cancelamento_em_andamento || !autorizacao_no_prazo();
    alvo_autorizado = AlvoOta::Nenhum;
    if (cancelada || erro_wifi != ESP_OK) {
        fase_instalacao = FaseInstalacao::Inativa;
        situacao.alvo_ativo = AlvoOta::Nenhum;
        if (cancelada) {
            descartar_oferta_ota();
        } else if (wifi_ocupado) {
            situacao.estado = EstadoServicoOta::AguardandoAutorizacao;
        } else {
            adiar_ota_sem_rede(erro_wifi);
        }
        xSemaphoreGive(mutex_estado);
        if (cancelada) {
            ESP_LOGW(ETIQUETA, "Instalação OTA cancelada durante a preparação da rede");
        } else if (wifi_ocupado) {
            ESP_LOGW(ETIQUETA, "Wi-Fi ocupado. A oferta OTA continua disponível até o prazo original");
        } else {
            ESP_LOGW(ETIQUETA, "Instalação OTA adiada: Wi-Fi indisponível (%s)",
                     esp_err_to_name(erro_wifi));
        }
        return;
    }
    xSemaphoreGive(mutex_estado);

    // O desarme precede qualquer download ou gravação de firmware.
    if (!cancelamento_foi_solicitado()) {
        const esp_err_t erro_parada = servico_controle_remoto_preparar_ota();
        if (erro_parada != ESP_OK) {
            definir_estado(EstadoServicoOta::Falha, erro_parada);
            ESP_LOGE(ETIQUETA, "OTA impedida: não foi possível confirmar a parada");
        } else if (!cancelamento_foi_solicitado()) {
            if (alvo == AlvoOta::Todos) {
                executar_atualizacao_todos(manifesto, atualizar_equipe,
                                           atualizar_visitantes, atualizar_mestre);
            } else if (alvo == AlvoOta::Mestre) {
                executar_atualizacao_mestre(manifesto.mestre);
            } else {
                executar_atualizacao_satelite(alvo, alvo == AlvoOta::Equipe
                    ? manifesto.equipe : manifesto.visitantes);
            }
        }
        servico_controle_remoto_encerrar_ota();
    }

    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    if (cancelamento_em_andamento) descartar_oferta_ota();
    fase_instalacao = FaseInstalacao::Inativa;
    situacao.alvo_ativo = AlvoOta::Nenhum;
    if (situacao.estado != EstadoServicoOta::AguardandoAutorizacao)
        prazo_autorizacao_ms = 0;
    xSemaphoreGive(mutex_estado);
}

void tarefa_ota(void*) {
    bool verificar = true;
    while (true) {
        if (verificar) {
            servico_supervisao_informar_atividade(ModuloSupervisionado::Ota,
                "servico_ota", "rede/verificacao manifesto", 180000);
            verificar_atualizacao();
        }
        xSemaphoreTake(mutex_estado, portMAX_DELAY);
        const uint32_t intervalo_minutos = situacao.intervalo_verificacao_minutos;
        const int64_t prazo = prazo_autorizacao_ms;
        xSemaphoreGive(mutex_estado);
        uint32_t espera_ms = intervalo_minutos * 60UL * 1000UL;
        if (prazo != 0) {
            const int64_t restante_ms = prazo - esp_timer_get_time() / 1000;
            if (restante_ms <= 0) espera_ms = 0;
            else if (restante_ms < espera_ms) espera_ms = static_cast<uint32_t>(restante_ms);
        }
        const TickType_t espera = pdMS_TO_TICKS(espera_ms);
        servico_supervisao_informar_atividade(ModuloSupervisionado::Ota,
            "servico_ota", "aguardando solicitacao", 0);
        EventBits_t eventos = xEventGroupWaitBits(
            eventos_ota, BIT_VERIFICAR | BIT_AUTORIZAR | BIT_OFERTA_ALTERADA |
                            BIT_INTERVALO_ALTERADO,
            pdTRUE, pdFALSE, espera);
        servico_supervisao_informar_atividade(ModuloSupervisionado::Ota,
            "servico_ota", "processando solicitacao", 180000);
        xSemaphoreTake(mutex_estado, portMAX_DELAY);
        const bool expirou = situacao.estado == EstadoServicoOta::AguardandoAutorizacao &&
                             prazo_autorizacao_ms != 0 && !autorizacao_no_prazo();
        if (expirou) descartar_oferta_ota();
        xSemaphoreGive(mutex_estado);
        if (expirou) ESP_LOGW(ETIQUETA, "Prazo de autorização OTA esgotado");
        if ((eventos & BIT_AUTORIZAR) != 0) executar_atualizacao_autorizada();
        verificar = (eventos & BIT_VERIFICAR) != 0 ||
                   (eventos == 0 && !expirou);
    }
}

}  // namespace

esp_err_t servico_ota_iniciar() {
    if (!configuracao::HABILITAR_OTA) return ESP_ERR_NOT_SUPPORTED;
    if (iniciado) return ESP_OK;
    if (!servico_wifi_obter_resumo().inicializado) {
        ESP_LOGE(ETIQUETA, "OTA requer que o serviço Wi-Fi seja iniciado primeiro");
        return ESP_ERR_INVALID_STATE;
    }
    if (mutex_estado == nullptr) mutex_estado = xSemaphoreCreateMutex();
    if (eventos_ota == nullptr) eventos_ota = xEventGroupCreate();
    if (mutex_estado == nullptr || eventos_ota == nullptr) {
        if (eventos_ota != nullptr) {
            vEventGroupDelete(eventos_ota);
            eventos_ota = nullptr;
        }
        if (mutex_estado != nullptr) {
            vSemaphoreDelete(mutex_estado);
            mutex_estado = nullptr;
        }
        return ESP_ERR_NO_MEM;
    }
    if (resposta_http == nullptr) {
        resposta_http = static_cast<RespostaHttp*>(heap_caps_calloc(
            1, sizeof(RespostaHttp), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (resposta_http == nullptr) {
            ESP_LOGW(ETIQUETA,
                     "PSRAM sem espaço para o manifesto; usando RAM interna");
            resposta_http = static_cast<RespostaHttp*>(heap_caps_calloc(
                1, sizeof(RespostaHttp), MALLOC_CAP_8BIT));
        }
    }
    if (manifesto_disponivel == nullptr) {
        void* dados = memoria::alocar_dados(1, sizeof(ManifestoOta));
        if (dados != nullptr) manifesto_disponivel = new (dados) ManifestoOta{};
    }
    if (resposta_http == nullptr || manifesto_disponivel == nullptr) {
        heap_caps_free(resposta_http);
        heap_caps_free(manifesto_disponivel);
        resposta_http = nullptr;
        manifesto_disponivel = nullptr;
        vEventGroupDelete(eventos_ota);
        eventos_ota = nullptr;
        vSemaphoreDelete(mutex_estado);
        mutex_estado = nullptr;
        return ESP_ERR_NO_MEM;
    }

    xEventGroupClearBits(eventos_ota, BIT_VERIFICAR | BIT_AUTORIZAR |
                                      BIT_OFERTA_ALTERADA | BIT_INTERVALO_ALTERADO);
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    situacao = {};
    *manifesto_disponivel = {};
    alvo_autorizado = AlvoOta::Nenhum;
    prazo_autorizacao_ms = 0;
    situacao.estado = EstadoServicoOta::AguardandoRede;
    std::strncpy(situacao.versao_atual, esp_app_get_description()->version,
                 sizeof(situacao.versao_atual) - 1);
    const uint32_t intervalo_minutos = carregar_intervalo_verificacao();
    situacao.intervalo_verificacao_minutos = intervalo_minutos;
    xSemaphoreGive(mutex_estado);

    if (configuracao::criar_tarefa(tarefa_ota, "servico_ota", nullptr, &tarefa_ota_handle) != pdPASS) {
        tarefa_ota_handle = nullptr;
        vEventGroupDelete(eventos_ota);
        eventos_ota = nullptr;
        vSemaphoreDelete(mutex_estado);
        mutex_estado = nullptr;
        heap_caps_free(resposta_http);
        heap_caps_free(manifesto_disponivel);
        resposta_http = nullptr;
        manifesto_disponivel = nullptr;
        situacao = {};
        situacao.estado = EstadoServicoOta::Falha;
        situacao.ultimo_erro = ESP_ERR_NO_MEM;
        return ESP_ERR_NO_MEM;
    }
    // Publica mutex e eventos somente quando têm vida útil garantida.
    iniciado.store(true, std::memory_order_release);
    ESP_LOGI(ETIQUETA,
             "Serviço OTA pronto. Versão instalada: %s. Verificação inicial e depois a cada %lu minuto(s)",
             esp_app_get_description()->version,
             static_cast<unsigned long>(intervalo_minutos));
    return ESP_OK;
}

esp_err_t servico_ota_confirmar_firmware_em_execucao() {
    return gerenciador_ota_confirmar_firmware_em_execucao();
}

void servico_ota_informar_validacao_mestre(EstadoValidacaoOta estado, uint32_t duracao_ms) {
    if (mutex_estado == nullptr) return;
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    situacao.validacao_mestre = estado;
    situacao.periodo_validacao_inicio_us = esp_timer_get_time();
    situacao.periodo_validacao_fim_us = situacao.periodo_validacao_inicio_us + duracao_ms * 1000LL;
    if (estado == EstadoValidacaoOta::Falha || estado == EstadoValidacaoOta::Revertida)
        ++situacao.falhas;
    xSemaphoreGive(mutex_estado);
}

esp_err_t servico_ota_rejeitar_firmware_em_execucao() {
    return gerenciador_ota_rejeitar_firmware_em_execucao();
}

esp_err_t servico_ota_solicitar_verificacao() {
    if (!iniciado || eventos_ota == nullptr) return ESP_ERR_INVALID_STATE;
    if (wifi_ocupado_para_ota("Verificação OTA")) return ESP_ERR_INVALID_STATE;
    const SituacaoOta atual = servico_ota_obter_situacao();
    if (atual.estado == EstadoServicoOta::Verificando ||
        atual.estado == EstadoServicoOta::Baixando) {
        ESP_LOGW(ETIQUETA, "Verificação OTA recusada: outra operação OTA está ativa");
        return ESP_ERR_INVALID_STATE;
    }
    xEventGroupSetBits(eventos_ota, BIT_VERIFICAR);
    return ESP_OK;
}

namespace {
// A guarda da imagem em uso deve terminar antes de instalar outra versão.
bool validacao_mestre_ativa() {
    return situacao.validacao_mestre == EstadoValidacaoOta::Validando ||
           situacao.validacao_mestre == EstadoValidacaoOta::EmObservacao;
}
}  // namespace

esp_err_t servico_ota_autorizar_atualizacao() {
    if (!iniciado || eventos_ota == nullptr) return ESP_ERR_INVALID_STATE;
    if (wifi_ocupado_para_ota("Autorização OTA")) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    const bool aguardando = !validacao_mestre_ativa() && fase_instalacao == FaseInstalacao::Inativa &&
        situacao.estado == EstadoServicoOta::AguardandoAutorizacao &&
                            situacao.versao_disponivel[0] != '\0' &&
                            alvo_autorizado == AlvoOta::Nenhum && autorizacao_no_prazo();
    if (aguardando) alvo_autorizado = AlvoOta::Mestre;
    xSemaphoreGive(mutex_estado);
    if (!aguardando) {
        ESP_LOGW(ETIQUETA,
                 "Não há atualização pendente para autorizar. Verifique primeiro se existe uma nova versão");
        return ESP_ERR_INVALID_STATE;
    }
    xEventGroupSetBits(eventos_ota, BIT_AUTORIZAR);
    return ESP_OK;
}

esp_err_t servico_ota_autorizar_atualizacao_todos() {
    if (!iniciado || eventos_ota == nullptr) return ESP_ERR_INVALID_STATE;
    if (wifi_ocupado_para_ota("Autorização OTA conjunta")) {
        return ESP_ERR_INVALID_STATE;
    }
    reconciliar_satelites_com_enlace_atual();
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    const auto alvo_disponivel = [](EstadoOtaSatelite estado) {
        return estado == EstadoOtaSatelite::Atualizado ||
               estado == EstadoOtaSatelite::AguardandoAutorizacao ||
               estado == EstadoOtaSatelite::Concluido ||
               estado == EstadoOtaSatelite::EmObservacao ||
               estado == EstadoOtaSatelite::Validando ||
               estado == EstadoOtaSatelite::Retornou;
    };
    const bool algum_pendente = situacao.versao_disponivel[0] != '\0' ||
        situacao.equipe.estado == EstadoOtaSatelite::AguardandoAutorizacao ||
        situacao.visitantes.estado == EstadoOtaSatelite::AguardandoAutorizacao;
    const bool aguardando =
        !validacao_mestre_ativa() && fase_instalacao == FaseInstalacao::Inativa &&
        situacao.estado == EstadoServicoOta::AguardandoAutorizacao &&
        algum_pendente && alvo_disponivel(situacao.equipe.estado) &&
        alvo_disponivel(situacao.visitantes.estado) &&
        alvo_autorizado == AlvoOta::Nenhum && autorizacao_no_prazo();
    if (aguardando) alvo_autorizado = AlvoOta::Todos;
    const EstadoOtaSatelite estado_equipe = situacao.equipe.estado;
    const EstadoOtaSatelite estado_visitantes = situacao.visitantes.estado;
    xSemaphoreGive(mutex_estado);
    if (!aguardando) {
        ESP_LOGW(
            ETIQUETA,
            "Atualização conjunta recusada: equipe=%s, visitantes=%s; ambos devem estar acessíveis e suportar OTA",
            servico_ota_nome_estado_satelite(estado_equipe),
            servico_ota_nome_estado_satelite(estado_visitantes));
        return ESP_ERR_INVALID_STATE;
    }
    xEventGroupSetBits(eventos_ota, BIT_AUTORIZAR);
    return ESP_OK;
}

esp_err_t servico_ota_autorizar_atualizacao_satelite(AlvoOta alvo) {
    if (!iniciado || eventos_ota == nullptr ||
        (alvo != AlvoOta::Equipe && alvo != AlvoOta::Visitantes)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (wifi_ocupado_para_ota("Autorização OTA de satélite")) {
        return ESP_ERR_INVALID_STATE;
    }
    reconciliar_satelites_com_enlace_atual();
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    const SituacaoOtaSatelite& satelite = alvo == AlvoOta::Equipe
                                              ? situacao.equipe : situacao.visitantes;
    const bool aguardando = !validacao_mestre_ativa() && fase_instalacao == FaseInstalacao::Inativa &&
        situacao.estado == EstadoServicoOta::AguardandoAutorizacao &&
                            satelite.estado == EstadoOtaSatelite::AguardandoAutorizacao &&
                            alvo_autorizado == AlvoOta::Nenhum && autorizacao_no_prazo();
    if (aguardando) alvo_autorizado = alvo;
    xSemaphoreGive(mutex_estado);
    if (!aguardando) {
        ESP_LOGW(ETIQUETA, "Não há atualização pendente e compatível para %s",
                 servico_ota_nome_alvo(alvo));
        return ESP_ERR_INVALID_STATE;
    }
    xEventGroupSetBits(eventos_ota, BIT_AUTORIZAR);
    return ESP_OK;
}

esp_err_t servico_ota_cancelar_atualizacao() {
    if (!iniciado || eventos_ota == nullptr) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    const bool executando = fase_instalacao == FaseInstalacao::Cancelavel;
    const bool aguardando = fase_instalacao == FaseInstalacao::Inativa &&
        situacao.estado == EstadoServicoOta::AguardandoAutorizacao;
    if (executando) cancelamento_em_andamento = true;
    if (aguardando) descartar_oferta_ota();
    xSemaphoreGive(mutex_estado);
    if (!aguardando && !executando) return ESP_ERR_INVALID_STATE;
    if (aguardando) {
        xEventGroupSetBits(eventos_ota, BIT_OFERTA_ALTERADA);
        ESP_LOGW(ETIQUETA, "Oferta OTA cancelada");
    } else {
        ESP_LOGW(ETIQUETA, "Cancelamento solicitado para a instalação OTA ativa");
    }
    return ESP_OK;
}

esp_err_t servico_ota_definir_intervalo_verificacao(uint32_t minutos) {
    if (!iniciado || mutex_estado == nullptr || eventos_ota == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    if (minutos < configuracao::INTERVALO_VERIFICACAO_OTA_MINIMO_MIN ||
        minutos > configuracao::INTERVALO_VERIFICACAO_OTA_MAXIMO_MIN) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t erro = salvar_intervalo_verificacao(minutos);
    if (erro != ESP_OK) return erro;
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    situacao.intervalo_verificacao_minutos = minutos;
    xSemaphoreGive(mutex_estado);
    xEventGroupSetBits(eventos_ota, BIT_INTERVALO_ALTERADO);
    ESP_LOGI(ETIQUETA, "Intervalo das verificações OTA alterado para %lu minuto(s)",
             static_cast<unsigned long>(minutos));
    return ESP_OK;
}

esp_err_t servico_ota_restaurar_intervalo_se_ausente(uint32_t minutos) {
    if (minutos < configuracao::INTERVALO_VERIFICACAO_OTA_MINIMO_MIN ||
        minutos > configuracao::INTERVALO_VERIFICACAO_OTA_MAXIMO_MIN) {
        return ESP_ERR_INVALID_ARG;
    }
    if (iniciado) return ESP_ERR_INVALID_STATE;
    nvs_handle_t armazenamento = 0;
    const esp_err_t abertura = nvs_open(ESPACO_NVS_OTA, NVS_READONLY,
                                        &armazenamento);
    if (abertura == ESP_OK) {
        uint32_t existente = 0;
        const esp_err_t consulta = nvs_get_u32(armazenamento, CHAVE_INTERVALO,
                                               &existente);
        nvs_close(armazenamento);
        if (consulta != ESP_ERR_NVS_NOT_FOUND) {
            return consulta == ESP_OK ? ESP_ERR_INVALID_STATE : consulta;
        }
    } else if (abertura != ESP_ERR_NVS_NOT_FOUND) {
        return abertura;
    }
    return salvar_intervalo_verificacao(minutos);
}

SituacaoOta servico_ota_obter_situacao() {
    if (!iniciado.load(std::memory_order_acquire)) {
        SituacaoOta inicial{};
        std::strncpy(inicial.versao_atual, esp_app_get_description()->version,
                     sizeof(inicial.versao_atual) - 1);
        return inicial;
    }
    reconciliar_satelites_com_enlace_atual();
    xSemaphoreTake(mutex_estado, portMAX_DELAY);
    const SituacaoOta copia = situacao;
    xSemaphoreGive(mutex_estado);
    return copia;
}

bool servico_ota_observar_conclusao(uint32_t& conclusoes_observadas, AlvoOta& alvo) {
    const SituacaoOta atual = servico_ota_obter_situacao();
    if (atual.conclusoes == conclusoes_observadas) return false;
    conclusoes_observadas = atual.conclusoes;
    alvo = atual.ultimo_alvo_concluido;
    return true;
}

const char* servico_ota_nome_estado(EstadoServicoOta estado) {
    switch (estado) {
        case EstadoServicoOta::Desabilitado: return "desabilitado";
        case EstadoServicoOta::Inicializando: return "inicializando";
        case EstadoServicoOta::AguardandoRede: return "aguardando rede";
        case EstadoServicoOta::Verificando: return "verificando";
        case EstadoServicoOta::Atualizado: return "atualizado";
        case EstadoServicoOta::AguardandoAutorizacao: return "aguardando autorização";
        case EstadoServicoOta::Baixando: return "baixando";
        case EstadoServicoOta::Aplicado: return "aplicado";
        case EstadoServicoOta::Cancelado: return "cancelado";
        case EstadoServicoOta::Falha: return "falha";
        case EstadoServicoOta::RedeIndisponivel: return "adiada: Wi-Fi indisponível";
    }
    return "desconhecido";
}

const char* servico_ota_nome_estado_satelite(EstadoOtaSatelite estado) {
    switch (estado) {
        case EstadoOtaSatelite::Desconhecido: return "desconhecido";
        case EstadoOtaSatelite::Indisponivel: return "sem comunicação";
        case EstadoOtaSatelite::NaoSuportado: return "OTA ainda não suportada";
        case EstadoOtaSatelite::Atualizado: return "atualizado";
        case EstadoOtaSatelite::AguardandoAutorizacao: return "aguardando autorização";
        case EstadoOtaSatelite::Transferindo: return "transferindo";
        case EstadoOtaSatelite::Reiniciando: return "reiniciando";
        case EstadoOtaSatelite::Concluido: return "concluído";
        case EstadoOtaSatelite::Cancelado: return "cancelado";
        case EstadoOtaSatelite::Falha: return "falha";
        case EstadoOtaSatelite::EmObservacao: return "em observação";
        case EstadoOtaSatelite::Validando: return "validando firmware";
        case EstadoOtaSatelite::Retornou: return "versão em execução";
        case EstadoOtaSatelite::Revertido: return "voltou à versão anterior";
    }
    return "desconhecido";
}

const char* servico_ota_nome_alvo(AlvoOta alvo) {
    switch (alvo) {
        case AlvoOta::Todos: return "todos";
        case AlvoOta::Mestre: return "mestre";
        case AlvoOta::Equipe: return "equipe";
        case AlvoOta::Visitantes: return "visitantes";
        case AlvoOta::Nenhum: return "nenhum";
    }
    return "desconhecido";
}
