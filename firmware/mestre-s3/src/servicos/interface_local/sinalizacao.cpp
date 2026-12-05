// Traduz estados do sistema em padrões de LEDs e buzzer.
#include "servicos/interface_local/sinalizacao.h"

#include <atomic>
#include <cstddef>

#include "esp_log.h"
#include "dispositivos/saidas/gpio_veiculo.h"
#include "nucleo/tempo.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "gerenciadores/indicadores.h"
#include "nucleo/configuracao/tarefas.h"
#include "protocolo_comandos.h"
#include "servicos/manutencao/ajustes.h"
#include "nucleo/configuracao/interface.h"
#include "servicos/manutencao/diagnostico.h"
#include "servicos/manutencao/ota.h"
#include "servicos/comunicacao/wifi_sessoes.h"
#include "servicos/veiculo/controle.h"

namespace {
constexpr char ETIQUETA[] = "sinalizacao";
constexpr TickType_t PASSO_TAREFA = pdMS_TO_TICKS(configuracao::PASSO_SINALIZACAO_MS);
static_assert(PASSO_TAREFA > 0);
constexpr UBaseType_t CAPACIDADE_FILA_EVENTOS = 8;
constexpr int64_t PASSO_TESTE_LED_MS = 350;

struct NotaMusical {
    uint16_t frequencia_hz;
    uint16_t duracao_ms;
    uint16_t pausa_apos_ms;
    uint8_t intensidade_percentual;
};

struct Melodia {
    const NotaMusical* notas;
    std::size_t quantidade;
};

struct TesteBuzzer {
    uint16_t frequencia_hz = 0;
    uint16_t duracao_ms = 0;
};

struct EventoPendente {
    EventoSinalizacao tipo;
    TesteBuzzer buzzer;
};

enum class PadraoAviso : uint8_t {
    Desligado,
    Aguardando,
    Pronto,
    Atencao,
    Atualizacao,
    Parada,
    Falha,
};

constexpr NotaMusical NOTAS_ARMADO[] = {
    {500, 140, 70, 42}, {940, 200, 0, 42},
};
constexpr NotaMusical NOTAS_PARADA[] = {
    {440, 400, 0, 55},
};
constexpr NotaMusical NOTAS_FALHA[] = {
    {620, 140, 100, 65}, {620, 140, 100, 65}, {620, 140, 0, 65},
};
constexpr Melodia MELODIA_ARMADO{NOTAS_ARMADO, 2};
constexpr Melodia MELODIA_PARADA{NOTAS_PARADA, 1};
constexpr Melodia MELODIA_FALHA{NOTAS_FALHA, 3};

struct SequenciadorMelodia {
    const Melodia* melodia = nullptr;
    std::size_t indice = 0;
    bool soando = false;
    int64_t proxima_transicao_ms = 0;
};

QueueHandle_t fila_eventos = nullptr;
TaskHandle_t tarefa_sinalizacao_handle = nullptr;
portMUX_TYPE trava_situacao = portMUX_INITIALIZER_UNLOCKED;
SituacaoSinalizacao situacao{};
SequenciadorMelodia sequenciador{};
std::atomic_bool som_liberado{false};
std::atomic_bool aviso_prioritario_ativo{false};
bool falha_critica_travada = false;
bool sistema_pronto = false;
int64_t aviso_temporario_ate_ms = 0;
int64_t proximo_alarme_falha_ms = 0;
int64_t ota_concluida_ate_ms = 0;
int64_t ultimo_log_erro_hardware_ms = -5000;
uint32_t conclusoes_ota_observadas = 0;
EstadoValidacaoOta validacao_mestre_observada = EstadoValidacaoOta::Inativa;

void registrar_resultado_hardware(esp_err_t erro) {
    if (erro == ESP_OK) {
        portENTER_CRITICAL(&trava_situacao);
        situacao.ultimo_erro = ESP_OK;
        portEXIT_CRITICAL(&trava_situacao);
        return;
    }
    portENTER_CRITICAL(&trava_situacao);
    situacao.falhas_hardware++;
    situacao.ultimo_erro = erro;
    portEXIT_CRITICAL(&trava_situacao);
    const int64_t instante_ms = tempo_monotonico::agora_ms();
    if (instante_ms - ultimo_log_erro_hardware_ms >= 5000) {
        ESP_LOGE(ETIQUETA, "Falha ao atualizar LEDs ou buzzer: %s",
                 esp_err_to_name(erro));
        ultimo_log_erro_hardware_ms = instante_ms;
    }
}

void atualizar_situacao_publica(EstadoSinalizacao estado) {
    portENTER_CRITICAL(&trava_situacao);
    situacao.estado = estado;
    situacao.sistema_pronto = sistema_pronto;
    situacao.falha_critica_travada = falha_critica_travada;
    situacao.melodia_em_execucao = sequenciador.melodia != nullptr;
    portEXIT_CRITICAL(&trava_situacao);
}

void interromper_melodia() {
    if (sequenciador.melodia == nullptr) return;
    registrar_resultado_hardware(gerenciador_indicadores_silenciar());
    sequenciador = {};
}

void iniciar_melodia(const Melodia& melodia, int64_t instante_ms) {
    interromper_melodia();
    sequenciador.melodia = &melodia;
    sequenciador.proxima_transicao_ms = instante_ms;
}

void atualizar_melodia(int64_t instante_ms) {
    if (sequenciador.melodia == nullptr ||
        instante_ms < sequenciador.proxima_transicao_ms) {
        return;
    }

    const NotaMusical& nota = sequenciador.melodia->notas[sequenciador.indice];
    if (sequenciador.soando) {
        registrar_resultado_hardware(gerenciador_indicadores_silenciar());
        if (++sequenciador.indice == sequenciador.melodia->quantidade) {
            sequenciador = {};
            return;
        }
        sequenciador.proxima_transicao_ms = instante_ms + nota.pausa_apos_ms;
        sequenciador.soando = false;
        return;
    }
    const uint8_t limite = ajustes_desenvolvedor_obter().buzzer_intensidade_percentual;
    const uint8_t intensidade = nota.intensidade_percentual < limite
        ? nota.intensidade_percentual : limite;
    const esp_err_t erro = gerenciador_indicadores_tocar_tom(nota.frequencia_hz, intensidade);
    registrar_resultado_hardware(erro);
    sequenciador.soando = true;
    sequenciador.proxima_transicao_ms = instante_ms + nota.duracao_ms;
}

EstadoSinalizacao determinar_estado_automatico(int64_t instante_ms) {
    if (falha_critica_travada) return EstadoSinalizacao::Falha;
    if (!sistema_pronto) return EstadoSinalizacao::Inicializando;

    const ResumoSaudeSistema saude = servico_diagnostico_obter_resumo();
    const SituacaoOta ota = servico_ota_obter_situacao();
    if (ota.conclusoes != conclusoes_ota_observadas ||
        (ota.validacao_mestre == EstadoValidacaoOta::Concluida &&
         validacao_mestre_observada != EstadoValidacaoOta::Concluida)) {
        ota_concluida_ate_ms = instante_ms + configuracao::DURACAO_SINAL_OTA_CONCLUIDO_MS;
    }
    conclusoes_ota_observadas = ota.conclusoes;
    validacao_mestre_observada = ota.validacao_mestre;

    if (saude.estado == EstadoSaudeSistema::Falha) return EstadoSinalizacao::Falha;
    if (ota.validacao_mestre == EstadoValidacaoOta::Validando ||
        ota.validacao_mestre == EstadoValidacaoOta::EmObservacao)
        return EstadoSinalizacao::OtaValidando;
    if (ota.estado == EstadoServicoOta::Baixando || ota.estado == EstadoServicoOta::Aplicado)
        return EstadoSinalizacao::OtaBaixando;
    if (ota.estado == EstadoServicoOta::Falha ||
        ota.validacao_mestre == EstadoValidacaoOta::Falha ||
        ota.validacao_mestre == EstadoValidacaoOta::Revertida)
        return EstadoSinalizacao::OtaFalha;
    if (instante_ms < ota_concluida_ate_ms) return EstadoSinalizacao::OtaConcluido;
    if (ota.estado == EstadoServicoOta::RedeIndisponivel || instante_ms < aviso_temporario_ate_ms ||
        saude.estado == EstadoSaudeSistema::Atencao ||
        saude.estado == EstadoSaudeSistema::Recuperando)
        return EstadoSinalizacao::Aviso;
    if (ota.estado == EstadoServicoOta::AguardandoAutorizacao)
        return EstadoSinalizacao::OtaAguardandoAutorizacao;
    if (ota.estado == EstadoServicoOta::AguardandoRede || ota.estado == EstadoServicoOta::Verificando)
        return EstadoSinalizacao::OtaVerificando;
    if (servico_wifi_obter_resumo().radio_ativo) return EstadoSinalizacao::WifiAtivo;
    return EstadoSinalizacao::Saudavel;
}

constexpr bool led_piscando(int64_t decorrido_ms, uint32_t periodo_ms) {
    return decorrido_ms % periodo_ms < periodo_ms / 2;
}

PadraoAviso determinar_padrao(EstadoSinalizacao estado, const estado_controle_remoto_t& controle,
                             bool armado, bool parada_ota) {
    if (falha_critica_travada || (controle.bloqueios & CONTROLE_BLOQUEIO_FALHA_TRAVADA))
        return PadraoAviso::Falha;
    if (controle.ota_em_andamento) return PadraoAviso::Atualizacao;
    if (controle.parada_solicitada && !parada_ota) return PadraoAviso::Parada;

    const uint8_t ultimo_corte = static_cast<uint8_t>(controle.ultimo_corte_rele);
    const bool falha_tracao = (ultimo_corte & (RELE_CORTE_MASCARA_SENSORES |
        RELE_CORTE_DAC | RELE_CORTE_SAIDAS | RELE_CORTE_INTERTRAVAMENTO)) != 0;
    if (controle.atuacao_habilitada && !armado && falha_tracao) return PadraoAviso::Falha;
    if (controle.atuacao_habilitada &&
        controle.estado_operacao == CONTROLE_ESTADO_ARMAMENTO_EXPIRADO &&
        (!controle.dac_disponivel || !controle.pedal_disponivel ||
         (controle.bloqueios & CONTROLE_BLOQUEIO_SEM_SENSORES))) return PadraoAviso::Falha;

    if (!controle.partida_concluida ||
        controle.estado_operacao == CONTROLE_ESTADO_ARMAMENTO_AUTOMATICO)
        return PadraoAviso::Aguardando;
    if ((!armado && controle.atuacao_habilitada) ||
        controle.bloqueios == CONTROLE_BLOQUEIO_SEM_LIMITES ||
        estado == EstadoSinalizacao::Aviso || estado == EstadoSinalizacao::OtaFalha ||
        estado == EstadoSinalizacao::Falha) return PadraoAviso::Atencao;
    return PadraoAviso::Pronto;
}

EstadoLeds leds_para_padrao(PadraoAviso padrao, int64_t decorrido_ms) {
    constexpr uint8_t brilho = configuracao::BRILHO_LED_INTEGRADO;
    constexpr CorLed verde{0, brilho, 0};
    constexpr CorLed amarelo{brilho, brilho / 2, 0};
    constexpr CorLed vermelho{brilho, 0, 0};

    switch (padrao) {
        case PadraoAviso::Aguardando:
            if (led_piscando(decorrido_ms, 1200)) return {false, false, true, amarelo};
            break;
        case PadraoAviso::Pronto:
            return {false, true, false, verde};
        case PadraoAviso::Atencao:
            return {false, false, true, amarelo};
        case PadraoAviso::Atualizacao:
            if (led_piscando(decorrido_ms, 400)) return {false, false, true, amarelo};
            break;
        case PadraoAviso::Parada:
            return {true, false, false, vermelho};
        case PadraoAviso::Falha:
            if (led_piscando(decorrido_ms, 1000)) return {true, false, false, vermelho};
            break;
        case PadraoAviso::Desligado:
            break;
    }
    return {};
}

void tratar_evento(const EventoPendente& evento, int64_t instante_ms,
                  TesteBuzzer& teste_buzzer_pendente, int64_t& inicio_teste_leds_ms) {
    portENTER_CRITICAL(&trava_situacao);
    situacao.eventos_recebidos++;
    portEXIT_CRITICAL(&trava_situacao);
    switch (evento.tipo) {
        case EventoSinalizacao::SistemaPronto:
            sistema_pronto = true;
            break;
        case EventoSinalizacao::AvisoTemporario:
            aviso_temporario_ate_ms = instante_ms + configuracao::DURACAO_AVISO_TEMPORARIO_MS;
            break;
        case EventoSinalizacao::FalhaCritica:
            falha_critica_travada = true;
            break;
        case EventoSinalizacao::LimparFalhaCritica:
            falha_critica_travada = false;
            break;
        case EventoSinalizacao::TestarBuzzer:
            teste_buzzer_pendente = evento.buzzer;
            break;
        case EventoSinalizacao::TestarLeds:
            inicio_teste_leds_ms = instante_ms;
            break;
    }
}

void tarefa_sinalizacao(void*) {
    EstadoSinalizacao estado_atual = EstadoSinalizacao::Inicializando;
    EstadoLeds leds_anteriores{};
    bool primeira_escrita = true;
    TesteBuzzer teste_buzzer_pendente{};
    NotaMusical nota_teste{};
    const Melodia melodia_teste{&nota_teste, 1};
    int64_t inicio_teste_leds_ms = -1;
    bool armado_anterior = false;
    bool parada_ota = false;
    PadraoAviso padrao_anterior = PadraoAviso::Desligado;
    int64_t inicio_estado_ms = 0;
    int64_t proxima_tentativa_leds_ms = 0;
    int64_t proxima_avaliacao_servicos_ms = 0;
    while (true) {
        const int64_t instante_ms = tempo_monotonico::agora_ms();
        EventoPendente evento{};
        bool evento_recebido = false;
        for (UBaseType_t i = 0; i < CAPACIDADE_FILA_EVENTOS &&
             xQueueReceive(fila_eventos, &evento, 0) == pdTRUE; ++i) {
            tratar_evento(evento, instante_ms, teste_buzzer_pendente, inicio_teste_leds_ms);
            evento_recebido = true;
        }

        if (evento_recebido || instante_ms >= proxima_avaliacao_servicos_ms) {
            estado_atual = determinar_estado_automatico(instante_ms);
            proxima_avaliacao_servicos_ms =
                instante_ms + configuracao::INTERVALO_AVALIACAO_SERVICOS_MS;
        }
        const auto controle = servico_controle_remoto_obter_estado();
        const bool armado = controle.atuacao_habilitada && saidas_veiculo_rele_ligado();
        if (!controle.parada_solicitada) parada_ota = false;
        else if (controle.ota_em_andamento) parada_ota = true;

        const PadraoAviso padrao = determinar_padrao(estado_atual, controle, armado, parada_ota);
        const bool mudou = padrao != padrao_anterior;
        const bool aviso_prioritario = padrao == PadraoAviso::Falha ||
            padrao == PadraoAviso::Parada || padrao == PadraoAviso::Atualizacao;
        aviso_prioritario_ativo.store(aviso_prioritario);
        if (mudou) {
            inicio_estado_ms = instante_ms;
            if (aviso_prioritario || padrao_anterior == PadraoAviso::Falha ||
                padrao_anterior == PadraoAviso::Parada)
                interromper_melodia();
            if (padrao == PadraoAviso::Falha) proximo_alarme_falha_ms = instante_ms;
        }
        // Evita sobrepor testes locais a uma falha, parada ou atualização.
        if (aviso_prioritario) {
            inicio_teste_leds_ms = -1;
            teste_buzzer_pendente = {};
        }
        if (som_liberado.load()) {
            if (padrao == PadraoAviso::Falha && instante_ms >= proximo_alarme_falha_ms) {
                iniciar_melodia(MELODIA_FALHA, instante_ms);
                proximo_alarme_falha_ms = instante_ms + configuracao::INTERVALO_ALARME_FALHA_MS;
            } else if (padrao == PadraoAviso::Parada && mudou) {
                iniciar_melodia(MELODIA_PARADA, instante_ms);
            } else if (armado && !armado_anterior && !aviso_prioritario) {
                iniciar_melodia(MELODIA_ARMADO, instante_ms);
            } else if (sequenciador.melodia == nullptr && teste_buzzer_pendente.duracao_ms > 0) {
                nota_teste = {teste_buzzer_pendente.frequencia_hz, teste_buzzer_pendente.duracao_ms, 0, 45};
                teste_buzzer_pendente = {};
                iniciar_melodia(melodia_teste, instante_ms);
            }
        }
        armado_anterior = armado;
        padrao_anterior = padrao;

        EstadoLeds leds = leds_para_padrao(padrao, instante_ms - inicio_estado_ms);
        if (inicio_teste_leds_ms >= 0) {
            const auto etapa = (instante_ms - inicio_teste_leds_ms) / PASSO_TESTE_LED_MS;
            if (falha_critica_travada || etapa >= 3) inicio_teste_leds_ms = -1;
            else {
                const uint8_t brilho = configuracao::BRILHO_LED_INTEGRADO;
                leds = {etapa == 0, etapa == 1, etapa == 2,
                    {static_cast<uint8_t>(etapa != 1 ? brilho : 0),
                     static_cast<uint8_t>(etapa == 1 ? brilho : etapa == 2 ? brilho / 2 : 0), 0}};
            }
        }
        if (!ajustes_desenvolvedor_led_integrado_ativo()) leds.integrado = {};
        if (instante_ms >= proxima_tentativa_leds_ms &&
            (primeira_escrita || !(leds == leds_anteriores))) {
            const esp_err_t erro_leds = gerenciador_indicadores_definir_leds(leds);
            registrar_resultado_hardware(erro_leds);
            if (erro_leds == ESP_OK) {
                leds_anteriores = leds;
                primeira_escrita = false;
                proxima_tentativa_leds_ms = 0;
            } else {
                proxima_tentativa_leds_ms = instante_ms + 500;
            }
        }
        atualizar_melodia(tempo_monotonico::agora_ms());
        atualizar_situacao_publica(estado_atual);
        vTaskDelay(PASSO_TAREFA);
    }
}
}  // namespace

esp_err_t servico_sinalizacao_iniciar() {
    portENTER_CRITICAL(&trava_situacao);
    const bool ja_iniciado = situacao.iniciado;
    portEXIT_CRITICAL(&trava_situacao);
    if (ja_iniciado) return ESP_OK;

    esp_err_t erro = gerenciador_indicadores_iniciar();
    if (erro != ESP_OK) return erro;
    fila_eventos = xQueueCreate(CAPACIDADE_FILA_EVENTOS, sizeof(EventoPendente));
    if (fila_eventos == nullptr) return ESP_ERR_NO_MEM;

    conclusoes_ota_observadas = servico_ota_obter_situacao().conclusoes;
    portENTER_CRITICAL(&trava_situacao);
    situacao = {};
    situacao.iniciado = true;
    situacao.estado = EstadoSinalizacao::Inicializando;
    portEXIT_CRITICAL(&trava_situacao);
    if (configuracao::criar_tarefa(tarefa_sinalizacao, "sinalizacao", nullptr, &tarefa_sinalizacao_handle) != pdPASS) {
        vQueueDelete(fila_eventos);
        fila_eventos = nullptr;
        tarefa_sinalizacao_handle = nullptr;
        portENTER_CRITICAL(&trava_situacao);
        situacao = {};
        situacao.ultimo_erro = ESP_ERR_NO_MEM;
        portEXIT_CRITICAL(&trava_situacao);
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(ETIQUETA, "Serviço de LEDs e buzzer iniciado sem bloqueio da aplicação");
    return ESP_OK;
}

void servico_sinalizacao_liberar_som() {
    som_liberado.store(true);
}

static esp_err_t enfileirar_evento(const EventoPendente& evento) {
    if (fila_eventos == nullptr) return ESP_ERR_INVALID_STATE;
    if (aviso_prioritario_ativo.load() &&
        (evento.tipo == EventoSinalizacao::TestarLeds || evento.tipo == EventoSinalizacao::TestarBuzzer))
        return ESP_ERR_INVALID_STATE;
    const bool urgente = evento.tipo == EventoSinalizacao::FalhaCritica ||
                         evento.tipo == EventoSinalizacao::LimparFalhaCritica;
    // Mantém a ordem entre ativação e limpeza da falha crítica.
    BaseType_t resultado = xQueueSend(fila_eventos, &evento, 0);
    if (resultado != pdTRUE && urgente) {
        // Reserva espaço para uma mudança crítica mesmo sob rajada de eventos.
        EventoPendente descartado{};
        if (xQueueReceive(fila_eventos, &descartado, 0) == pdTRUE) {
            portENTER_CRITICAL(&trava_situacao);
            situacao.eventos_descartados++;
            portEXIT_CRITICAL(&trava_situacao);
            resultado = xQueueSend(fila_eventos, &evento, 0);
        }
    }
    if (resultado != pdTRUE) {
        portENTER_CRITICAL(&trava_situacao);
        situacao.eventos_descartados++;
        situacao.ultimo_erro = ESP_ERR_TIMEOUT;
        portEXIT_CRITICAL(&trava_situacao);
        ESP_LOGW(ETIQUETA, "Fila de eventos cheia; sinalização %u descartada",
                 static_cast<unsigned>(evento.tipo));
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t servico_sinalizacao_notificar(EventoSinalizacao evento) {
    if (evento == EventoSinalizacao::TestarBuzzer)
        return servico_sinalizacao_testar_buzzer(TESTE_BUZZER_FREQUENCIA_PADRAO_HZ,
                                               TESTE_BUZZER_DURACAO_PADRAO_MS);
    return enfileirar_evento({evento, {}});
}

esp_err_t servico_sinalizacao_testar_buzzer(uint32_t frequencia_hz, uint32_t duracao_ms) {
    if (!teste_buzzer_parametros_validos(frequencia_hz, duracao_ms)) return ESP_ERR_INVALID_ARG;
    return enfileirar_evento({EventoSinalizacao::TestarBuzzer,
        {static_cast<uint16_t>(frequencia_hz), static_cast<uint16_t>(duracao_ms)}});
}

SituacaoSinalizacao servico_sinalizacao_obter_situacao() {
    portENTER_CRITICAL(&trava_situacao);
    const SituacaoSinalizacao copia = situacao;
    portEXIT_CRITICAL(&trava_situacao);
    return copia;
}

const char* servico_sinalizacao_nome_estado(EstadoSinalizacao estado) {
    switch (estado) {
        case EstadoSinalizacao::Desligado: return "desligado";
        case EstadoSinalizacao::Inicializando: return "inicializando";
        case EstadoSinalizacao::Saudavel: return "saudável";
        case EstadoSinalizacao::WifiAtivo: return "Wi-Fi ativo";
        case EstadoSinalizacao::OtaVerificando: return "verificando OTA";
        case EstadoSinalizacao::OtaAguardandoAutorizacao:
            return "OTA aguardando autorização";
        case EstadoSinalizacao::OtaBaixando: return "instalando OTA";
        case EstadoSinalizacao::OtaValidando: return "validando OTA";
        case EstadoSinalizacao::OtaConcluido: return "OTA concluído";
        case EstadoSinalizacao::OtaFalha: return "falha OTA";
        case EstadoSinalizacao::Aviso: return "aviso";
        case EstadoSinalizacao::Falha: return "falha";
    }
    return "desconhecido";
}
