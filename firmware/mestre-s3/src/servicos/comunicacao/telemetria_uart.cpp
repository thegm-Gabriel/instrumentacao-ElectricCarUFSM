// Coordena o ciclo de publicação e acompanha confirmações da telemetria UART.
#include "servicos/comunicacao/telemetria_uart.h"

#include <algorithm>
#include <cstddef>
#include <cmath>

#include "gerenciadores/uart.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nucleo/configuracao/comunicacao.h"
#include "nucleo/configuracao/diagnostico.h"
#include "nucleo/configuracao/historico.h"
#include "nucleo/configuracao/tarefas.h"
#include "nucleo/tempo.h"
#include "servicos/manutencao/supervisao.h"
#include "servicos/veiculo/telemetria_veiculo.h"

namespace {
constexpr char ETIQUETA[] = "servico_telemetria";
static_assert(
    TAMANHO_PACOTE_TELEMETRIA <=
        configuracao::TAMANHO_MAXIMO_MENSAGEM_UART_ASSINCRONA,
    "O quadro de telemetria excede o limite da fila UART assincrona");

EstatisticasTelemetria estatisticas{};
portMUX_TYPE trava_estatisticas = portMUX_INITIALIZER_UNLOCKED;
TaskHandle_t tarefa_publicacao_handle = nullptr;
ConsumidorAmostraTelemetria consumir_amostra_local = nullptr;
uint32_t intervalo_durante_ota_ms =
    configuracao::INTERVALO_TELEMETRIA_OTA_PADRAO_MS;
bool enlace_disponivel = false;
bool iniciado = false;

struct MonitorConfirmacao {
    SateliteTelemetria satelite;
    DestinoUart destino;
    const char* nome;
    uint32_t instante_ultima_confirmacao_ms = 0;
    uint32_t ultimo_log_identidade_ms = 0;
    EstatisticasLinkTelemetria estatisticas{};
    pacote_telemetria_t ultimo_pacote{};
    uint16_t proxima_sequencia = 0;
    bool atualizando = false;
};

MonitorConfirmacao monitores[] = {
    {SateliteTelemetria::Equipe, DestinoUart::Equipe, "equipe"},
    {SateliteTelemetria::Visitantes, DestinoUart::Visitantes, "visitantes"},
};

MonitorConfirmacao* encontrar_monitor(SateliteTelemetria satelite) {
    for (auto& monitor : monitores) {
        if (monitor.satelite == satelite) return &monitor;
    }
    return nullptr;
}

void registrar_confirmacao(MonitorConfirmacao& monitor,
                           const confirmacao_telemetria_t& confirmacao) {
    const uint8_t tipo_esperado = monitor.satelite == SateliteTelemetria::Equipe
                                      ? SATELITE_TELEMETRIA_EQUIPE
                                      : SATELITE_TELEMETRIA_VISITANTES;
    if (confirmacao.tipo_satelite != tipo_esperado) {
        const uint32_t agora_ms = tempo_monotonico::agora_ms32();
        portENTER_CRITICAL(&trava_estatisticas);
        monitor.estatisticas.confirmacoes_invalidas++;
        const bool deve_registrar = monitor.ultimo_log_identidade_ms == 0 ||
                                     agora_ms - monitor.ultimo_log_identidade_ms >= 5000u;
        if (deve_registrar) monitor.ultimo_log_identidade_ms = agora_ms;
        portEXIT_CRITICAL(&trava_estatisticas);
        if (deve_registrar) {
            ESP_LOGE(ETIQUETA,
                     "%s respondeu como tipo %u; esperado=%u. Verifique a ligação das UARTs",
                     monitor.nome, static_cast<unsigned>(confirmacao.tipo_satelite),
                     static_cast<unsigned>(tipo_esperado));
        }
        return;
    }
    const uint32_t agora_ms = tempo_monotonico::agora_ms32();
    const uint32_t latencia_ms = agora_ms - confirmacao.tempo_mestre_ms;
    portENTER_CRITICAL(&trava_estatisticas);
    auto& link = monitor.estatisticas;
    link.respondeu = true;
    link.ultima_sequencia_confirmada = confirmacao.sequencia;
    link.tipo_satelite = confirmacao.tipo_satelite;
    link.versao_maior = confirmacao.versao_maior;
    link.versao_menor = confirmacao.versao_menor;
    link.versao_correcao = confirmacao.versao_correcao;
    link.capacidades = confirmacao.capacidades;
    link.latencia_atual_ms = latencia_ms;
    link.latencia_media_ms = link.confirmacoes_recebidas == 0
                                 ? latencia_ms
                                 : (link.latencia_media_ms * 7u + latencia_ms) / 8u;
    if (latencia_ms > link.maior_latencia_ms) link.maior_latencia_ms = latencia_ms;
    link.confirmacoes_recebidas++;
    monitor.instante_ultima_confirmacao_ms = agora_ms;
    portEXIT_CRITICAL(&trava_estatisticas);
}

uint16_t escalar_uint16(float valor, float fator) {
    return static_cast<uint16_t>(std::lround(
        std::clamp(valor * fator, 0.0f, 65535.0f)));
}

int16_t escalar_int16(float valor, float fator) {
    return static_cast<int16_t>(std::lround(
        std::clamp(valor * fator, -32768.0f, 32767.0f)));
}

uint32_t escalar_uint32(float valor, float fator) {
    const double escalado = static_cast<double>(valor) * fator;
    return static_cast<uint32_t>(std::llround(
        std::clamp(escalado, 0.0, 4294967295.0)));
}

bool dados_validos(const DadosTelemetriaVeiculo& dados) {
    if (dados.tensao_adc_bruta > 4095 || static_cast<uint8_t>(dados.marcha) > 3 ||
        !std::isfinite(dados.velocidade_kmh) || !std::isfinite(dados.aceleracao_ms2) ||
        !std::isfinite(dados.aceleracao_g) ||
        !std::isfinite(dados.aceleracao_x_g) ||
        !std::isfinite(dados.aceleracao_y_g) ||
        !std::isfinite(dados.aceleracao_z_g) ||
        !std::isfinite(dados.aceleracao_x_ms2) ||
        !std::isfinite(dados.aceleracao_y_ms2) ||
        !std::isfinite(dados.aceleracao_z_ms2) ||
        !std::isfinite(dados.giroscopio_x_graus_s) ||
        !std::isfinite(dados.giroscopio_y_graus_s) ||
        !std::isfinite(dados.giroscopio_z_graus_s) ||
        !std::isfinite(dados.temperatura_mpu_c) ||
        (dados.mpu_ativo &&
         (dados.temperatura_mpu_c < -40.0f ||
          dados.temperatura_mpu_c > 85.0f)) ||
        dados.sentido_aceleracao_longitudinal < -1 ||
        dados.sentido_aceleracao_longitudinal > 1 ||
        dados.eixo_longitudinal_mpu > 2 ||
        !std::isfinite(dados.acelerador_percentual) ||
        !std::isfinite(dados.freio_percentual) ||
        !std::isfinite(dados.tensao_pacote_v) || !std::isfinite(dados.corrente_a) ||
        (dados.eletrica_valida &&
         (dados.tensao_pacote_v < 0.0f || dados.tensao_pacote_v > 65.535f ||
          dados.corrente_a < -327.68f || dados.corrente_a > 327.67f ||
          dados.potencia_w < -32768.0f || dados.potencia_w > 32767.0f ||
          !std::isfinite(dados.ina_tensao_shunt_mv) ||
          !std::isfinite(dados.ina_temperatura_c) ||
          dados.ina_tensao_shunt_mv < -163.84f ||
          dados.ina_tensao_shunt_mv > 163.84f ||
          dados.ina_temperatura_c < -40.0f ||
          dados.ina_temperatura_c > 125.0f)) ||
        !std::isfinite(dados.carga_percentual) || !std::isfinite(dados.latitude) ||
        !std::isfinite(dados.longitude) || !std::isfinite(dados.rumo_graus) ||
        !std::isfinite(dados.potencia_w) || !std::isfinite(dados.autonomia_km) ||
        !std::isfinite(dados.percurso_km) || !std::isfinite(dados.odometro_km) ||
        dados.acelerador_percentual < 0.0f || dados.acelerador_percentual > 100.0f ||
        dados.freio_percentual < 0.0f || dados.freio_percentual > 100.0f ||
        dados.carga_percentual < 0.0f || dados.carga_percentual > 100.0f ||
        dados.latitude < -90.0 || dados.latitude > 90.0 ||
        dados.longitude < -180.0 || dados.longitude > 180.0) {
        return false;
    }
    for (float tensao : dados.tensoes_celulas_v) {
        if (!std::isfinite(tensao) || tensao < 0.0f) return false;
    }
    for (float distancia : dados.distancias_cm) {
        if (!std::isfinite(distancia) || distancia < 0.0f) return false;
    }
    return true;
}

esp_err_t enviar_pacote(const DadosTelemetriaVeiculo& dados, unsigned destinos) {
    if (!dados_validos(dados)) {
        ESP_LOGE(ETIQUETA, "Pacote rejeitado: dados ausentes, não finitos ou fora da faixa");
        return ESP_ERR_INVALID_ARG;
    }

    pacote_telemetria_t pacote{};
    pacote.inicio_1 = TELEMETRIA_INICIO_1;
    pacote.inicio_2 = TELEMETRIA_INICIO_2;
    pacote.versao = TELEMETRIA_VERSAO_PROTOCOLO;
    pacote.tipo = TELEMETRIA_TIPO_DADOS;
    pacote.tamanho_carga = TELEMETRIA_TAMANHO_CARGA_DADOS;
    pacote.tempo_mestre_ms = static_cast<uint32_t>(dados.instante_amostra_us / 1000);
    pacote.tensao_adc_bruta = dados.tensao_adc_bruta;
    pacote.aceleracao_x = dados.aceleracao_x;
    pacote.aceleracao_y = dados.aceleracao_y;
    pacote.aceleracao_z = dados.aceleracao_z;
    pacote.giroscopio_x = dados.giroscopio_x;
    pacote.giroscopio_y = dados.giroscopio_y;
    pacote.giroscopio_z = dados.giroscopio_z;
    pacote.marcha = static_cast<uint8_t>(dados.marcha) & 0x7Fu;
    if (dados.simulado) pacote.marcha |= 0x80u;
    pacote.velocidade_centesimos_kmh =
        escalar_uint16(dados.velocidade_kmh, 100.0f);
    pacote.aceleracao_milesimos_ms2 = escalar_int16(dados.aceleracao_ms2, 1000.0f);
    pacote.acelerador_decimos_percentual =
        escalar_uint16(dados.acelerador_percentual, 10.0f);
    pacote.freio_decimos_percentual =
        escalar_uint16(dados.freio_percentual, 10.0f);
    pacote.tensao_pacote_mv =
        escalar_uint16(dados.tensao_pacote_v, 1000.0f);
    pacote.corrente_centesimos_a = escalar_int16(dados.corrente_a, 100.0f);
    pacote.carga_decimos_percentual =
        escalar_uint16(dados.carga_percentual, 10.0f);
    for (size_t indice = 0; indice < 4; ++indice) {
        pacote.tensoes_celulas_mv[indice] =
            escalar_uint16(dados.tensoes_celulas_v[indice], 1000.0f);
    }
    pacote.latitude_micrograus = static_cast<int32_t>(std::llround(
        std::clamp(dados.latitude * 1000000.0, -2147483648.0, 2147483647.0)));
    pacote.longitude_micrograus = static_cast<int32_t>(std::llround(
        std::clamp(dados.longitude * 1000000.0, -2147483648.0, 2147483647.0)));
    pacote.rumo_decimos_grau =
        escalar_uint16(dados.rumo_graus, 10.0f);
    for (size_t indice = 0; indice < 8; ++indice) {
        pacote.distancias_cm[indice] =
            escalar_uint16(dados.distancias_cm[indice], 1.0f);
    }
    pacote.autonomia_decimos_km =
        escalar_uint16(dados.autonomia_km, 10.0f);
    if (!dados.simulado && dados.autonomia_valida)
        pacote.autonomia_decimos_km |= TELEMETRIA_AUTONOMIA_REAL_VALIDA;
    pacote.percurso_metros = escalar_uint32(dados.percurso_km, 1000.0f);
    pacote.odometro_metros = escalar_uint32(dados.odometro_km, 1000.0f);
    pacote.aceleracao_x_milesimos_g =
        escalar_int16(dados.aceleracao_x_g, 1000.0f);
    pacote.aceleracao_y_milesimos_g =
        escalar_int16(dados.aceleracao_y_g, 1000.0f);
    pacote.aceleracao_z_milesimos_g =
        escalar_int16(dados.aceleracao_z_g, 1000.0f);
    pacote.giroscopio_x_centesimos_graus_s =
        escalar_int16(dados.giroscopio_x_graus_s, 100.0f);
    pacote.giroscopio_y_centesimos_graus_s =
        escalar_int16(dados.giroscopio_y_graus_s, 100.0f);
    pacote.giroscopio_z_centesimos_graus_s =
        escalar_int16(dados.giroscopio_z_graus_s, 100.0f);
    pacote.aceleracao_longitudinal_milesimos_g =
        escalar_int16(dados.aceleracao_g, 1000.0f);
    pacote.temperatura_mpu_centesimos_c =
        escalar_int16(dados.temperatura_mpu_c, 100.0f);
    if (dados.eletrica_valida && !dados.simulado) {
        pacote.estado_ina = TELEMETRIA_INA_PRESENTE;
        pacote.ina_shunt_microvolts = static_cast<int32_t>(
            std::lround(dados.ina_tensao_shunt_mv * 1000.0f));
        pacote.ina_temperatura_centesimos_c =
            escalar_int16(dados.ina_temperatura_c, 100.0f);
        pacote.ina_diagnostico = dados.ina_diagnostico;
        if (dados.ina_energia_valida && std::isfinite(dados.ina_energia_wh) &&
            dados.ina_energia_wh >= 0.0 && dados.ina_energia_wh <= 4294967.295) {
            pacote.estado_ina |= TELEMETRIA_INA_ENERGIA_VALIDA;
            pacote.ina_energia_mwh = static_cast<uint32_t>(
                std::llround(dados.ina_energia_wh * 1000.0));
        }
        if (dados.ina_carga_valida && std::isfinite(dados.ina_carga_ah) &&
            dados.ina_carga_ah >= -2147483.648 &&
            dados.ina_carga_ah <= 2147483.647) {
            pacote.estado_ina |= TELEMETRIA_INA_CARGA_VALIDA;
            pacote.ina_carga_mah = static_cast<int32_t>(
                std::llround(dados.ina_carga_ah * 1000.0));
        }
    }
    if (dados.soc_estimado) pacote.estado_ina |= TELEMETRIA_SOC_ESTIMADO;
    pacote.potencia_w = escalar_int16(dados.potencia_w, 1.0f);
    if (dados.mpu_ativo) pacote.estado_mpu |= TELEMETRIA_MPU_ATIVO;
    if (dados.simulado || dados.eletrica_valida) {
        pacote.estado_mpu |= TELEMETRIA_ELETRICA_VALIDA;
        const auto potencia_em_16_avos = static_cast<int32_t>(
            std::lround(std::clamp(dados.potencia_w, -32768.0f, 32767.0f) * 16.0f));
        protocolo_telemetria_definir_potencia(&pacote, potencia_em_16_avos);
    }
    if (dados.mpu_calibrado) pacote.estado_mpu |= TELEMETRIA_MPU_CALIBRADO;
    if (dados.eixo_longitudinal_compativel) {
        pacote.estado_mpu |= TELEMETRIA_MPU_EIXO_COMPATIVEL;
    }
    const uint8_t sentido_mpu = dados.sentido_aceleracao_longitudinal > 0
                                    ? TELEMETRIA_MPU_SENTIDO_FRENTE
                                : dados.sentido_aceleracao_longitudinal < 0
                                    ? TELEMETRIA_MPU_SENTIDO_TRAS
                                    : TELEMETRIA_MPU_SENTIDO_NEUTRO;
    pacote.estado_mpu |=
        sentido_mpu << TELEMETRIA_MPU_SENTIDO_DESLOCAMENTO;
    pacote.estado_mpu |=
        dados.eixo_longitudinal_mpu << TELEMETRIA_MPU_EIXO_DESLOCAMENTO;
    esp_err_t erro = ESP_OK;
    pacote_telemetria_t ultimo_enviado{};
    for (size_t i = 0; i < sizeof(monitores) / sizeof(monitores[0]); ++i) {
        if (!(destinos & (1u << i))) continue;
        auto& monitor = monitores[i];
        const uint32_t prazo_ms = std::max<uint32_t>(1000u,
            3u * servico_telemetria_obter_intervalo_atual(monitor.satelite));
        portENTER_CRITICAL(&trava_estatisticas);
        const uint32_t agora_ms = tempo_monotonico::agora_ms32();
        const uint32_t suportados = monitor.instante_ultima_confirmacao_ms != 0 &&
            agora_ms - monitor.instante_ultima_confirmacao_ms <= prazo_ms
            ? monitor.estatisticas.capacidades : 0u;
        portEXIT_CRITICAL(&trava_estatisticas);
        auto quadro = pacote;
        quadro.sequencia = monitor.proxima_sequencia++;
        if (dados.soc_estimado && !(suportados & CAPACIDADE_SATELITE_TELEMETRIA_SOC)) {
            quadro.estado_ina &= static_cast<uint8_t>(~TELEMETRIA_SOC_ESTIMADO);
            quadro.carga_decimos_percentual = 0;
        }
        // Preserve o SOC mesmo sem suporte aos bits de potência fracionária.
        if (!(suportados & CAPACIDADE_SATELITE_POTENCIA_FRACIONARIA)) {
            quadro.estado_ina &= TELEMETRIA_ESTADO_INA_MASCARA;
            quadro.potencia_w = escalar_int16(dados.potencia_w, 1.0f);
        }
        quadro.crc16 = protocolo_telemetria_calcular_crc16(&quadro);
        ultimo_enviado = quadro;
        const esp_err_t envio = gerenciador_uart_publicar_telemetria(
            monitor.destino, &quadro, sizeof(quadro));
        // A consulta de diagnóstico mantém os dados completos do Mestre.
        pacote.sequencia = quadro.sequencia;
        pacote.crc16 = protocolo_telemetria_calcular_crc16(&pacote);
        portENTER_CRITICAL(&trava_estatisticas);
        monitor.ultimo_pacote = pacote;
        portEXIT_CRITICAL(&trava_estatisticas);
        if (erro == ESP_OK) erro = envio;
    }

    portENTER_CRITICAL(&trava_estatisticas);
    estatisticas.ultima_sequencia = ultimo_enviado.sequencia;
    estatisticas.ultimo_crc16 = ultimo_enviado.crc16;
    estatisticas.pacotes_gerados++;
    if (erro != ESP_OK) {
        estatisticas.pacotes_com_falha++;
    }
    portEXIT_CRITICAL(&trava_estatisticas);

    return erro;
}

void avancar_prazo(int64_t& prazo_ms, int64_t agora_ms, uint32_t intervalo_ms) {
    // Mantém a fase e pula períodos perdidos sem enfileirar amostras repetidas.
    prazo_ms += ((agora_ms - prazo_ms) / intervalo_ms + 1) * intervalo_ms;
}

void tarefa_publicacao(void*) {
    (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    struct PrazoEnvio {
        int64_t proximo_ms;
        int64_t ultimo_ms;
        uint32_t intervalo_ms;
    };
    constexpr size_t quantidade_satelites = sizeof(monitores) / sizeof(monitores[0]);
    int64_t ultimo_log_erro_envio_ms = -5000;
    int64_t proximo_retrato_ms = tempo_monotonico::agora_ms();
    PrazoEnvio prazos[quantidade_satelites];
    for (auto& prazo : prazos) {
        prazo = {proximo_retrato_ms, proximo_retrato_ms, configuracao::INTERVALO_TELEMETRIA_MS};
    }
    while (true) {
        const int64_t agora_ms = tempo_monotonico::agora_ms();
        int64_t proximo_despertar_ms = proximo_retrato_ms;
        unsigned destinos = 0;
        portENTER_CRITICAL(&trava_estatisticas);
        const bool transmitir = enlace_disponivel;
        portEXIT_CRITICAL(&trava_estatisticas);
        if (transmitir) {
            for (size_t i = 0; i < quantidade_satelites; ++i) {
                auto& prazo = prazos[i];
                const auto intervalo = servico_telemetria_obter_intervalo_atual(monitores[i].satelite);
                if (prazo.intervalo_ms != intervalo) {
                    prazo.intervalo_ms = intervalo;
                    prazo.proximo_ms = prazo.ultimo_ms + intervalo;
                }
                if (agora_ms >= prazo.proximo_ms) destinos |= 1u << i;
                proximo_despertar_ms = std::min(proximo_despertar_ms, prazo.proximo_ms);
            }
        }
        const bool ciclo_local = agora_ms >= proximo_retrato_ms;
        if (destinos == 0 && !ciclo_local) {
            const auto ticks = static_cast<TickType_t>(
                ((proximo_despertar_ms - agora_ms) * configTICK_RATE_HZ + 999) / 1000);
            (void)ulTaskNotifyTake(pdTRUE, ticks);
            continue;
        }
        const auto amostra = telemetria_veiculo::atualizar();

        if (ciclo_local) {
            if (configuracao::HABILITAR_REGISTRO_TELEMETRIA) consumir_amostra_local(amostra);
            avancar_prazo(proximo_retrato_ms, agora_ms,
                          configuracao::INTERVALO_REGISTRO_TELEMETRIA_MS);
        }
        if (destinos != 0) {
            const esp_err_t erro_envio = enviar_pacote(amostra, destinos);
            if (erro_envio != ESP_OK && agora_ms - ultimo_log_erro_envio_ms >= 5000) {
                ESP_LOGW(ETIQUETA, "Telemetria não enviada: %s",
                         esp_err_to_name(erro_envio));
                ultimo_log_erro_envio_ms = agora_ms;
            }
            for (size_t i = 0; i < quantidade_satelites; ++i) {
                if (!(destinos & (1u << i))) continue;
                auto& prazo = prazos[i];
                prazo.ultimo_ms = agora_ms;
                avancar_prazo(prazo.proximo_ms, agora_ms, prazo.intervalo_ms);
            }
        }
        servico_supervisao_alimentar(ModuloSupervisionado::TarefaTelemetria);
    }
}

esp_err_t criar_tarefa_publicacao() {
    if (tarefa_publicacao_handle != nullptr) return ESP_ERR_INVALID_STATE;
    if (configuracao::criar_tarefa(tarefa_publicacao, "telemetria", nullptr,
                                   &tarefa_publicacao_handle) != pdPASS) {
        tarefa_publicacao_handle = nullptr;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t recuperar_tarefa_publicacao() {
    if (tarefa_publicacao_handle != nullptr) {
        // A notificação antecipa o ciclo sem interromper as operações em andamento.
        xTaskNotifyGive(tarefa_publicacao_handle);
        ESP_LOGW(ETIQUETA, "Tarefa de telemetria notificada para antecipar o próximo ciclo");
        return ESP_OK;
    }

    esp_err_t erro = criar_tarefa_publicacao();
    if (erro != ESP_OK) return erro;
    erro = servico_supervisao_associar_tarefa(ModuloSupervisionado::TarefaTelemetria,
                                              tarefa_publicacao_handle);
    if (erro != ESP_OK) {
        vTaskDelete(tarefa_publicacao_handle);
        tarefa_publicacao_handle = nullptr;
        return erro;
    }
    xTaskNotifyGive(tarefa_publicacao_handle);
    return ESP_OK;
}
}  // namespace

esp_err_t servico_telemetria_iniciar() {
    if (iniciado) return ESP_OK;
    const esp_err_t erro = telemetria_veiculo::iniciar();
    if (erro != ESP_OK) return erro;
    iniciado = true;
    ESP_LOGI(ETIQUETA,
             "Serviço pronto para publicar dados e acompanhar confirmações");
    return ESP_OK;
}

void servico_telemetria_habilitar_enlace() {
    portENTER_CRITICAL(&trava_estatisticas);
    enlace_disponivel = true;
    portEXIT_CRITICAL(&trava_estatisticas);
    if (tarefa_publicacao_handle != nullptr) xTaskNotifyGive(tarefa_publicacao_handle);
}

esp_err_t servico_telemetria_iniciar_publicacao(ConsumidorAmostraTelemetria consumidor) {
    if (consumidor == nullptr) return ESP_ERR_INVALID_ARG;
    if (!iniciado || tarefa_publicacao_handle != nullptr) return ESP_ERR_INVALID_STATE;
    // O primeiro ciclo da tarefa pode executar assim que ela é criada.
    consumir_amostra_local = consumidor;
    esp_err_t erro = criar_tarefa_publicacao();
    if (erro != ESP_OK) {
        consumir_amostra_local = nullptr;
        return erro;
    }

    const auto modulo = ModuloSupervisionado::TarefaTelemetria;
    erro = servico_supervisao_registrar(
        modulo, "tarefa de telemetria",
        configuracao::INTERVALO_REGISTRO_TELEMETRIA_MS +
            configuracao::MARGEM_SUPERVISAO_TELEMETRIA_MS,
        recuperar_tarefa_publicacao);
    if (erro == ESP_OK) {
        erro = servico_supervisao_associar_tarefa(modulo, tarefa_publicacao_handle);
        if (erro != ESP_OK) (void)servico_supervisao_desregistrar(modulo);
    }
    if (erro != ESP_OK) {
        vTaskDelete(tarefa_publicacao_handle);
        tarefa_publicacao_handle = nullptr;
        consumir_amostra_local = nullptr;
        return erro;
    }
    xTaskNotifyGive(tarefa_publicacao_handle);
    return ESP_OK;
}

esp_err_t servico_telemetria_receber_confirmacao(
    SateliteTelemetria satelite, const confirmacao_telemetria_t& confirmacao) {
    MonitorConfirmacao* monitor = encontrar_monitor(satelite);
    if (monitor == nullptr) return ESP_ERR_INVALID_ARG;
    if (protocolo_telemetria_confirmacao_valida(&confirmacao)) {
        registrar_confirmacao(*monitor, confirmacao);
        return ESP_OK;
    }
    portENTER_CRITICAL(&trava_estatisticas);
    monitor->estatisticas.confirmacoes_invalidas++;
    portEXIT_CRITICAL(&trava_estatisticas);
    return ESP_ERR_INVALID_CRC;
}

EstatisticasTelemetria servico_telemetria_obter_estatisticas() {
    portENTER_CRITICAL(&trava_estatisticas);
    EstatisticasTelemetria copia = estatisticas;
    portEXIT_CRITICAL(&trava_estatisticas);
    return copia;
}

bool servico_telemetria_obter_ultimo_pacote_validado(DestinoUart destino,
                                                    pacote_telemetria_t& pacote) {
    for (const auto& monitor : monitores) {
        if (monitor.destino != destino) continue;
        portENTER_CRITICAL(&trava_estatisticas);
        pacote = monitor.ultimo_pacote;
        portEXIT_CRITICAL(&trava_estatisticas);
        return pacote.inicio_1 == TELEMETRIA_INICIO_1;
    }
    return false;
}

EstatisticasLinkTelemetria servico_telemetria_obter_estatisticas_link(
    SateliteTelemetria satelite) {
    EstatisticasLinkTelemetria copia{};
    const MonitorConfirmacao* monitor = encontrar_monitor(satelite);
    if (monitor == nullptr) return copia;
    portENTER_CRITICAL(&trava_estatisticas);
    const uint32_t agora_ms = tempo_monotonico::agora_ms32();
    copia = monitor->estatisticas;
    copia.idade_ultima_confirmacao_ms = monitor->instante_ultima_confirmacao_ms == 0
        ? UINT32_MAX : agora_ms - monitor->instante_ultima_confirmacao_ms;
    portEXIT_CRITICAL(&trava_estatisticas);
    return copia;
}

esp_err_t servico_telemetria_definir_intervalo_durante_ota(
    uint32_t intervalo_ms) {
    if (intervalo_ms < configuracao::INTERVALO_TELEMETRIA_OTA_MINIMO_MS ||
        intervalo_ms > configuracao::INTERVALO_TELEMETRIA_OTA_MAXIMO_MS) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&trava_estatisticas);
    intervalo_durante_ota_ms = intervalo_ms;
    portEXIT_CRITICAL(&trava_estatisticas);
    if (tarefa_publicacao_handle != nullptr) xTaskNotifyGive(tarefa_publicacao_handle);
    ESP_LOGI(ETIQUETA, "Durante OTA, telemetria a cada %lu ms",
             static_cast<unsigned long>(intervalo_ms));
    return ESP_OK;
}

uint32_t servico_telemetria_obter_intervalo_durante_ota() {
    portENTER_CRITICAL(&trava_estatisticas);
    const uint32_t intervalo = intervalo_durante_ota_ms;
    portEXIT_CRITICAL(&trava_estatisticas);
    return intervalo;
}

uint32_t servico_telemetria_obter_intervalo_atual(SateliteTelemetria satelite) {
    const auto* monitor = encontrar_monitor(satelite);
    portENTER_CRITICAL(&trava_estatisticas);
    const uint32_t intervalo = monitor != nullptr && monitor->atualizando
        ? intervalo_durante_ota_ms
        : static_cast<uint32_t>(configuracao::INTERVALO_TELEMETRIA_MS);
    portEXIT_CRITICAL(&trava_estatisticas);
    return intervalo;
}

void servico_telemetria_definir_ota_satelite_ativa(DestinoUart destino, bool ativa) {
    uint32_t intervalo = configuracao::INTERVALO_TELEMETRIA_MS;
    portENTER_CRITICAL(&trava_estatisticas);
    for (auto& monitor : monitores) {
        if (monitor.destino == destino) monitor.atualizando = ativa;
    }
    if (ativa) intervalo = intervalo_durante_ota_ms;
    portEXIT_CRITICAL(&trava_estatisticas);
    if (tarefa_publicacao_handle != nullptr) xTaskNotifyGive(tarefa_publicacao_handle);
    ESP_LOGI(ETIQUETA, "%s: intervalo de telemetria=%lu ms",
             ativa ? "OTA de satélite ativa" : "OTA de satélite encerrada",
             static_cast<unsigned long>(intervalo));
}
