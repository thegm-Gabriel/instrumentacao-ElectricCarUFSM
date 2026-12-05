// Consolida saúde, falhas e um retrato neutro dos subsistemas.
#include "nucleo/configuracao/tracao.h"
#include "nucleo/configuracao/tarefas.h"
#include "nucleo/memoria.h"
#include "nucleo/configuracao/diagnostico.h"
#include "servicos/manutencao/diagnostico.h"

#include <cstring>
#include <new>
#include <cstdio>
#include <algorithm>

#include "driver/temperature_sensor.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "dispositivos/entradas/encoder.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gerenciadores/i2c.h"
#include "gerenciadores/uart.h"
#include "servicos/veiculo/odometro.h"
#include "servicos/veiculo/aquisicao.h"
#include "servicos/veiculo/aceleracao.h"
#include "servicos/veiculo/controle.h"
#include "servicos/manutencao/ota.h"
#include "servicos/manutencao/supervisao.h"
#include "servicos/veiculo/telemetria_veiculo.h"
#include "servicos/comunicacao/telemetria_uart.h"
#include "servicos/comunicacao/wifi_sessoes.h"

namespace {
constexpr char ETIQUETA[] = "diagnostico";


struct MemoriaEstadoSaude {
    uint32_t erros_uart_observados = 0;
    uint32_t erros_i2c_observados = 0;
    uint32_t descartes_uart_observados = 0;
    uint32_t falhas_ota_observadas = 0;
    int64_t alerta_uart_ate_ms = 0;
    int64_t alerta_i2c_ate_ms = 0;
    int64_t alerta_ota_ate_ms = 0;
    int64_t alerta_divergencia_ate_ms = 0;
    uint32_t divergencias_observadas = 0;
    int64_t recuperando_ate_ms = 0;
    int64_t inicio_janela_uart_ms = 0;
    uint32_t erros_uart_na_janela = 0;
    int64_t inicio_janela_i2c_ms = 0;
    uint32_t erros_i2c_na_janela = 0;
    uint8_t amostras_memoria_critica = 0;
    uint8_t amostras_memoria_critica_recuperada = 0;
    uint8_t amostras_memoria_baixa = 0;
    uint8_t amostras_memoria_recuperada = 0;
    bool alerta_memoria_ativo = false;
    bool alerta_memoria_critica_ativo = false;
    uint8_t amostras_equipe_sem_resposta = 0;
    uint8_t amostras_visitantes_sem_resposta = 0;
    uint8_t amostras_wifi_fraco = 0;
    uint8_t amostras_wifi_recuperado = 0;
    uint8_t amostras_sem_velocidade = 0;
    uint8_t amostras_sem_dac = 0;
    uint8_t amostras_sem_pedal = 0;
    uint8_t amostras_mpu_sem_calibracao = 0;
    bool alerta_wifi_fraco_ativo = false;
};

EstatisticasSensoresDiagnostico diagnostico{};
MemoriaEstadoSaude memoria_saude{};
ResumoSaudeSistema resumo_publicado{};
portMUX_TYPE trava_diagnostico = portMUX_INITIALIZER_UNLOCKED;
TaskHandle_t tarefa_diagnostico = nullptr;
struct DadosTarefas {
    DiagnosticoTarefas publicadas{};
    DiagnosticoTarefas coleta{};
    TaskStatus_t estados[MAXIMO_TAREFAS_DIAGNOSTICO]{};
    uint64_t cpu_anterior[MAXIMO_TAREFAS_DIAGNOSTICO]{};
    uint32_t ids_anteriores[MAXIMO_TAREFAS_DIAGNOSTICO]{};
    uint64_t total_cpu_anterior = 0;
};
DadosTarefas* dados_tarefas = nullptr;
ResumoCpuTarefas cpu_publicada{};
uint32_t menor_pilha_tarefas = 0;
char tarefa_menor_pilha[24]{};
bool pilhas_medidas = false;
uint32_t menor_heap_interno = UINT32_MAX;
uint32_t menor_bloco_interno = UINT32_MAX;
uint32_t menor_psram = UINT32_MAX;
uint32_t menor_bloco_psram = UINT32_MAX;
temperature_sensor_handle_t sensor_temperatura = nullptr;
esp_err_t temperatura_ultimo_erro = ESP_ERR_INVALID_STATE;

void iniciar_sensor_temperatura() {
    if (sensor_temperatura != nullptr) return;
    const temperature_sensor_config_t configuracao =
        TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    temperatura_ultimo_erro =
        temperature_sensor_install(&configuracao, &sensor_temperatura);
    if (temperatura_ultimo_erro == ESP_OK) {
        temperatura_ultimo_erro = temperature_sensor_enable(sensor_temperatura);
    }
    if (temperatura_ultimo_erro != ESP_OK) {
        if (sensor_temperatura != nullptr) {
            (void)temperature_sensor_uninstall(sensor_temperatura);
            sensor_temperatura = nullptr;
        }
        ESP_LOGW(ETIQUETA, "Temperatura interna indisponível: %s",
                 esp_err_to_name(temperatura_ultimo_erro));
    }
}

void atualizar_tarefas() {
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    if (dados_tarefas == nullptr) return;
    auto& dados = *dados_tarefas;
    configRUN_TIME_COUNTER_TYPE total = 0;
    const UBaseType_t quantidade = uxTaskGetSystemState(
        dados.estados, MAXIMO_TAREFAS_DIAGNOSTICO, &total);
    dados.coleta = {};
    dados.coleta.coletado_em_ms = esp_timer_get_time() / 1000;
    dados.coleta.valido = quantidade != 0;
    dados.coleta.quantidade = quantidade;
    uint32_t menor = UINT32_MAX;
    const char* nome_menor = "-";
    for (UBaseType_t i = 0; i < quantidade; ++i) {
        const auto& origem = dados.estados[i];
        auto& destino = dados.coleta.tarefas[i];
        std::snprintf(destino.nome, sizeof(destino.nome), "%s", origem.pcTaskName);
        destino.identificador = origem.xTaskNumber;
        destino.prioridade = origem.uxCurrentPriority;
        destino.estado = static_cast<uint8_t>(origem.eCurrentState);
        destino.pilha_minima_livre_bytes = origem.usStackHighWaterMark;
        if (std::strcmp(destino.nome, "telemetria") == 0)
            servico_supervisao_atualizar_pilha(ModuloSupervisionado::TarefaTelemetria, destino.pilha_minima_livre_bytes);
        if (std::strcmp(destino.nome, "enlace_equipe") == 0)
            servico_supervisao_atualizar_pilha(ModuloSupervisionado::UartEquipe, destino.pilha_minima_livre_bytes);
        if (std::strcmp(destino.nome, "enlace_visitantes") == 0)
            servico_supervisao_atualizar_pilha(ModuloSupervisionado::UartVisitantes, destino.pilha_minima_livre_bytes);
        if (std::strcmp(destino.nome, "controle_remoto") == 0)
            servico_supervisao_atualizar_pilha(ModuloSupervisionado::ControleVeiculo, destino.pilha_minima_livre_bytes);
#if CONFIG_FREERTOS_VTASKLIST_INCLUDE_COREID
        destino.nucleo = origem.xCoreID == tskNO_AFFINITY ? -1 : origem.xCoreID;
#endif
        const auto* politica = configuracao::politica_tarefa(destino.nome);
        destino.pilha_reservada_bytes =
            politica != nullptr ? politica->pilha_bytes
                                : configuracao::pilha_tarefa_sistema(
                                      destino.nome);
        // Pilhas do SDK continuam na tabela, mas não definem a saúde do
        // aplicativo: seus tamanhos e margens pertencem ao ESP-IDF.
        if (politica != nullptr &&
            destino.pilha_minima_livre_bytes < menor) {
            menor = destino.pilha_minima_livre_bytes;
            nome_menor = destino.nome;
        }
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
        if (dados.total_cpu_anterior != 0 && total > dados.total_cpu_anterior) {
            for (std::size_t j = 0; j < MAXIMO_TAREFAS_DIAGNOSTICO; ++j) {
                if (dados.ids_anteriores[j] != destino.identificador ||
                    origem.ulRunTimeCounter < dados.cpu_anterior[j]) continue;
                const uint64_t uso = (origem.ulRunTimeCounter - dados.cpu_anterior[j]) * 1000ULL /
                                     (total - dados.total_cpu_anterior);
                destino.cpu_decimos = static_cast<uint16_t>(std::min<uint64_t>(uso, 1000));
                destino.cpu_valida = true;
                break;
            }
        }
#endif
    }
    if (quantidade != 0 && menor != UINT32_MAX) {
        menor_pilha_tarefas = menor;
        std::snprintf(tarefa_menor_pilha, sizeof(tarefa_menor_pilha), "%s",
                      nome_menor);
        pilhas_medidas = true;
        for (std::size_t i = 0; i < MAXIMO_TAREFAS_DIAGNOSTICO; ++i) {
            dados.ids_anteriores[i] = i < quantidade ? dados.estados[i].xTaskNumber : 0;
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
            dados.cpu_anterior[i] = i < quantidade ? dados.estados[i].ulRunTimeCounter : 0;
#endif
        }
        dados.total_cpu_anterior = total;
    } else {
        // Uma coleta inválida não deve manter um alerta de pilha antigo.
        pilhas_medidas = false;
        menor_pilha_tarefas = 0;
        tarefa_menor_pilha[0] = '\0';
        dados.total_cpu_anterior = 0;
    }
    ResumoCpuTarefas cpu{};
    cpu.quantidade = static_cast<uint16_t>(quantidade);
    bool encontrou_idle_0 = false;
    bool encontrou_idle_1 = false;
    for (UBaseType_t i = 0; i < quantidade; ++i) {
        const auto& tarefa = dados.coleta.tarefas[i];
        if (!tarefa.cpu_valida) continue;
        if (std::strcmp(tarefa.nome, "IDLE0") == 0) {
            cpu.nucleo_0_decimos = 1000U - std::min<uint16_t>(tarefa.cpu_decimos, 1000U);
            encontrou_idle_0 = true;
        } else if (std::strcmp(tarefa.nome, "IDLE1") == 0) {
            cpu.nucleo_1_decimos = 1000U - std::min<uint16_t>(tarefa.cpu_decimos, 1000U);
            encontrou_idle_1 = true;
        } else if (tarefa.cpu_decimos > cpu.tarefa_pico_decimos) {
            cpu.tarefa_pico_decimos = tarefa.cpu_decimos;
            std::memcpy(cpu.tarefa_pico, tarefa.nome, sizeof(cpu.tarefa_pico));
        }
    }
    cpu.valido = dados.coleta.valido && encontrou_idle_0 && encontrou_idle_1;

    portENTER_CRITICAL(&trava_diagnostico);
    dados.publicadas = dados.coleta;
    cpu_publicada = cpu;
    portEXIT_CRITICAL(&trava_diagnostico);
#endif
}

void registrar_resultado(RegistroErroDiagnostico& registro, esp_err_t resultado,
                         uint64_t instante_ms) {
    registro.ultimo_erro = resultado;
    if (resultado == ESP_OK) {
        registro.consecutivos = 0;
        return;
    }
    registro.total++;
    registro.consecutivos++;
    if (registro.primeira_ocorrencia_ms == 0) {
        registro.primeira_ocorrencia_ms = instante_ms;
    }
    registro.ultima_ocorrencia_ms = instante_ms;
}

ResumoSaudeSistema calcular_resumo() {
    const EstatisticasSensoresDiagnostico sensores =
        servico_diagnostico_obter_sensores();
    const auto odometro = servico_odometro_obter_estado();
    const auto controle = servico_controle_remoto_obter_estado();
    const auto aceleracao = servico_aceleracao_obter_estado();
    const EstatisticasI2c i2c = gerenciador_i2c_obter_estatisticas();
    const EstatisticasUart equipe =
        gerenciador_uart_obter_estatisticas(DestinoUart::Equipe);
    const EstatisticasUart visitantes =
        gerenciador_uart_obter_estatisticas(DestinoUart::Visitantes);
    const SituacaoOta ota = servico_ota_obter_situacao();
    const ResumoWifi wifi = servico_wifi_obter_resumo();
    const EstatisticasTelemetria telemetria =
        servico_telemetria_obter_estatisticas();
    const EstatisticasLinkTelemetria link_equipe =
        servico_telemetria_obter_estatisticas_link(SateliteTelemetria::Equipe);
    const EstatisticasLinkTelemetria link_visitantes =
        servico_telemetria_obter_estatisticas_link(SateliteTelemetria::Visitantes);
    const EstadoModuloSupervisionado supervisao_telemetria =
        servico_supervisao_obter_estado(ModuloSupervisionado::TarefaTelemetria);
    const EstadoModuloSupervisionado supervisao_equipe =
        servico_supervisao_obter_estado(ModuloSupervisionado::UartEquipe);
    const EstadoModuloSupervisionado supervisao_visitantes =
        servico_supervisao_obter_estado(ModuloSupervisionado::UartVisitantes);

    ResumoSaudeSistema resumo{};
    resumo.valido = true;
    resumo.tempo_ativo_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    resumo.heap_livre = esp_get_free_heap_size();
    resumo.menor_heap_livre = esp_get_minimum_free_heap_size();
    resumo.bytes_pilha_livres = menor_pilha_tarefas;
    std::snprintf(resumo.tarefa_menor_pilha,
                  sizeof(resumo.tarefa_menor_pilha), "%s",
                  pilhas_medidas ? tarefa_menor_pilha : "-");
    resumo.heap_interno_livre =
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    resumo.maior_bloco_heap_interno =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    resumo.psram_livre =
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    resumo.maior_bloco_psram =
        heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    menor_heap_interno = std::min(menor_heap_interno,
                                  resumo.heap_interno_livre);
    menor_bloco_interno = std::min(menor_bloco_interno,
                                   resumo.maior_bloco_heap_interno);
    menor_psram = std::min(menor_psram, resumo.psram_livre);
    menor_bloco_psram = std::min(menor_bloco_psram,
                                 resumo.maior_bloco_psram);
    resumo.menor_heap_interno_livre = menor_heap_interno;
    resumo.menor_maior_bloco_heap_interno = menor_bloco_interno;
    resumo.menor_psram_livre = menor_psram;
    resumo.menor_maior_bloco_psram = menor_bloco_psram;
    resumo.temperatura_ultimo_erro = temperatura_ultimo_erro;
    if (sensor_temperatura != nullptr &&
        servico_aquisicao_sensor_ativo(SensorControlado::TemperaturaEsp)) {
        float temperatura_c = 0.0f;
        temperatura_ultimo_erro =
            temperature_sensor_get_celsius(sensor_temperatura,
                                           &temperatura_c);
        resumo.temperatura_ultimo_erro = temperatura_ultimo_erro;
        if (temperatura_ultimo_erro == ESP_OK) {
            resumo.temperatura_valida = true;
            resumo.temperatura_centesimos_c = static_cast<int32_t>(
                temperatura_c * 100.0f +
                (temperatura_c >= 0.0f ? 0.5f : -0.5f));
        }
    }
    resumo.motivo_ultimo_reset = static_cast<uint32_t>(esp_reset_reason());
    resumo.erros_sensores = sensores.adc.total + sensores.mpu6050.total +
                            sensores.encoder.total + sensores.ina228.total;
    resumo.erros_i2c = i2c.erros;
    resumo.erros_uart = equipe.erros_envio + equipe.erros_recepcao +
                        visitantes.erros_envio + visitantes.erros_recepcao;
    resumo.descartes_uart =
        equipe.mensagens_descartadas + visitantes.mensagens_descartadas;
    resumo.falhas_ota = ota.falhas;
    resumo.wifi_ativo = wifi.radio_ativo;
    resumo.wifi_conectado = wifi.conectado;
    resumo.wifi_rssi_dbm = wifi.rssi_dbm;
    resumo.equipe_respondendo =
        link_equipe.respondeu &&
        link_equipe.idade_ultima_confirmacao_ms <=
            servico_telemetria_obter_intervalo_atual(SateliteTelemetria::Equipe) * 3u + 500u;
    resumo.visitantes_respondendo =
        link_visitantes.respondeu &&
        link_visitantes.idade_ultima_confirmacao_ms <=
            servico_telemetria_obter_intervalo_atual(SateliteTelemetria::Visitantes) * 3u + 500u;
    resumo.latencia_equipe_ms = link_equipe.latencia_atual_ms;
    resumo.latencia_visitantes_ms = link_visitantes.latencia_atual_ms;
    resumo.falhas_supervisao = supervisao_telemetria.falhas_detectadas +
                               supervisao_equipe.falhas_detectadas +
                               supervisao_visitantes.falhas_detectadas +
                               servico_supervisao_obter_estado(ModuloSupervisionado::ControleVeiculo).falhas_detectadas;

    const int64_t instante_ms = esp_timer_get_time() / 1000;
    uint32_t causas = CausaSaudeNenhuma;
    const bool psram_disponivel =
        heap_caps_get_total_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != 0;
    const bool memoria_emergencia =
        resumo.heap_interno_livre < configuracao::HEAP_INTERNO_EMERGENCIA_BYTES ||
        resumo.maior_bloco_heap_interno < configuracao::BLOCO_INTERNO_EMERGENCIA_BYTES ||
        (psram_disponivel &&
         (resumo.psram_livre < configuracao::PSRAM_EMERGENCIA_BYTES ||
          resumo.maior_bloco_psram < configuracao::BLOCO_PSRAM_EMERGENCIA_BYTES));
    const bool memoria_critica =
        resumo.heap_interno_livre < configuracao::HEAP_INTERNO_CRITICO_BYTES ||
        resumo.maior_bloco_heap_interno < configuracao::BLOCO_INTERNO_CRITICO_BYTES ||
        (psram_disponivel &&
         (resumo.psram_livre < configuracao::PSRAM_CRITICA_BYTES ||
          resumo.maior_bloco_psram < configuracao::BLOCO_PSRAM_CRITICO_BYTES));
    const bool memoria_baixa =
        resumo.heap_interno_livre < configuracao::HEAP_INTERNO_ATENCAO_BYTES ||
        resumo.maior_bloco_heap_interno < configuracao::BLOCO_INTERNO_ATENCAO_BYTES ||
        (psram_disponivel &&
         (resumo.psram_livre < configuracao::PSRAM_ATENCAO_BYTES ||
          resumo.maior_bloco_psram < configuracao::BLOCO_PSRAM_ATENCAO_BYTES));
    // TLS, OTA e Wi-Fi usam RAM temporariamente. O mínimo histórico fica no
    // retrato; a saúde considera pressão sustentada e uma faixa de emergência.
    if (memoria_critica) {
        memoria_saude.amostras_memoria_critica_recuperada = 0;
        if (memoria_saude.amostras_memoria_critica < configuracao::AMOSTRAS_CRITICAS_MEMORIA)
            memoria_saude.amostras_memoria_critica++;
    } else {
        memoria_saude.amostras_memoria_critica = 0;
        if (memoria_saude.amostras_memoria_critica_recuperada <
            configuracao::AMOSTRAS_RECUPERACAO_MEMORIA)
            memoria_saude.amostras_memoria_critica_recuperada++;
    }
    if (memoria_emergencia ||
        memoria_saude.amostras_memoria_critica >= configuracao::AMOSTRAS_CRITICAS_MEMORIA)
        memoria_saude.alerta_memoria_critica_ativo = true;
    if (!memoria_critica &&
        memoria_saude.amostras_memoria_critica_recuperada >=
            configuracao::AMOSTRAS_RECUPERACAO_MEMORIA)
        memoria_saude.alerta_memoria_critica_ativo = false;

    if (memoria_baixa) {
        memoria_saude.amostras_memoria_recuperada = 0;
        if (memoria_saude.amostras_memoria_baixa < configuracao::AMOSTRAS_ALERTA_MEMORIA)
            memoria_saude.amostras_memoria_baixa++;
        if (memoria_saude.amostras_memoria_baixa >= configuracao::AMOSTRAS_ALERTA_MEMORIA)
            memoria_saude.alerta_memoria_ativo = true;
    } else {
        memoria_saude.amostras_memoria_baixa = 0;
        if (memoria_saude.amostras_memoria_recuperada < configuracao::AMOSTRAS_RECUPERACAO_MEMORIA)
            memoria_saude.amostras_memoria_recuperada++;
        if (memoria_saude.amostras_memoria_recuperada >= configuracao::AMOSTRAS_RECUPERACAO_MEMORIA)
            memoria_saude.alerta_memoria_ativo = false;
    }
    if (memoria_saude.alerta_memoria_critica_ativo) {
        causas |= CausaSaudeHeapCritico;
    } else if (memoria_saude.alerta_memoria_ativo) {
        causas |= CausaSaudeMemoriaBaixa;
    }
    if (pilhas_medidas &&
        resumo.bytes_pilha_livres < configuracao::PILHA_CRITICA_BYTES) {
        causas |= CausaSaudePilhaCritica;
    }
    if ((servico_aquisicao_sensor_ativo(SensorControlado::Adc) &&
         sensores.adc.consecutivos >= 3) ||
        (servico_aquisicao_sensor_ativo(SensorControlado::Mpu6050) &&
         sensores.mpu6050.consecutivos >= 3) ||
        (servico_aquisicao_sensor_ativo(SensorControlado::Encoders) &&
         sensores.encoder.consecutivos >= 3) ||
        (servico_aquisicao_sensor_ativo(SensorControlado::Ina228) &&
         sensores.ina228.consecutivos >= 3)) causas |= CausaSaudeSensor;
    if (odometro.iniciado && sensores.persistencia_odometro.ultimo_erro != ESP_OK) {
        causas |= CausaSaudePersistencia;
    }
    // Os últimos códigos permanecem disponíveis para diagnóstico, mas não
    // mantêm a saúde em atenção para sempre. O contador abaixo abre uma janela
    // temporária e erros recorrentes renovam essa janela.
    const bool supervisao_ativa = supervisao_telemetria.em_recuperacao ||
        supervisao_equipe.em_recuperacao || supervisao_visitantes.em_recuperacao ||
        (supervisao_telemetria.registrado &&
         supervisao_telemetria.idade_ultimo_pulso_ms >
             supervisao_telemetria.tempo_limite_ms) ||
        (supervisao_equipe.registrado &&
         supervisao_equipe.idade_ultimo_pulso_ms >
             supervisao_equipe.tempo_limite_ms) ||
        (supervisao_visitantes.registrado &&
         supervisao_visitantes.idade_ultimo_pulso_ms >
             supervisao_visitantes.tempo_limite_ms);
    if (supervisao_ativa) causas |= CausaSaudeSupervisao;
    for (unsigned i = static_cast<unsigned>(ModuloSupervisionado::Aceleracao);
         i < static_cast<unsigned>(ModuloSupervisionado::Quantidade); ++i) {
        const auto modulo = servico_supervisao_obter_estado(static_cast<ModuloSupervisionado>(i));
        resumo.falhas_supervisao += modulo.falhas_detectadas;
        if (modulo.atrasado) causas |= CausaSaudeSupervisao;
    }
    const auto contar_amostras = [](uint8_t& amostras, bool condicao,
                                    uint8_t limite) {
        if (!condicao) amostras = 0;
        else if (amostras < limite) amostras++;
        return amostras >= limite;
    };
    const bool encoders_ativos = servico_aquisicao_sensor_ativo(SensorControlado::Encoders);
    if (encoders_ativos && odometro.divergencias_detectadas > memoria_saude.divergencias_observadas)
        memoria_saude.alerta_divergencia_ate_ms = instante_ms + 10000;
    memoria_saude.divergencias_observadas = odometro.divergencias_detectadas;
    if (encoders_ativos && (!odometro.rodas_coerentes || instante_ms < memoria_saude.alerta_divergencia_ate_ms))
        causas |= CausaSaudeEncodersDivergentes;
    if (contar_amostras(memoria_saude.amostras_sem_velocidade,
            controle.partida_concluida && encoders_ativos && odometro.rodas_coerentes &&
            !servico_odometro_velocidade_valida(odometro, esp_timer_get_time()), 3))
        causas |= CausaSaudeVelocidadeIndisponivel;
    if (contar_amostras(memoria_saude.amostras_sem_dac,
            controle.partida_concluida && configuracao::HABILITAR_SAIDA_ACELERADOR_DAC &&
            !controle.dac_disponivel, 3))
        causas |= CausaSaudeDacIndisponivel;
    if (contar_amostras(memoria_saude.amostras_sem_pedal,
            controle.partida_concluida && servico_aquisicao_sensor_ativo(SensorControlado::Adc) &&
            (!controle.pedal_disponivel || controle.amostra_pedal_restante_ms == 0), 3))
        causas |= CausaSaudePedalIndisponivel;
    if (contar_amostras(memoria_saude.amostras_mpu_sem_calibracao,
            controle.partida_concluida && servico_aquisicao_sensor_ativo(SensorControlado::Mpu6050) &&
            aceleracao.iniciado && aceleracao.ultimo_erro == ESP_OK && !aceleracao.calibrado, 5))
        causas |= CausaSaudeMpuSemCalibracao;
    if ((controle.bloqueios & CONTROLE_BLOQUEIO_FALHA_TRAVADA) != 0)
        causas |= CausaSaudeSaidasTracao;
    if (contar_amostras(memoria_saude.amostras_equipe_sem_resposta,
                       telemetria.pacotes_gerados >= 10u &&
                           !resumo.equipe_respondendo,
                       configuracao::AMOSTRAS_SEM_RESPOSTA))
        causas |= CausaSaudeEquipeSemResposta;
    if (contar_amostras(memoria_saude.amostras_visitantes_sem_resposta,
                       telemetria.pacotes_gerados >= 10u &&
                           !resumo.visitantes_respondendo,
                       configuracao::AMOSTRAS_SEM_RESPOSTA))
        causas |= CausaSaudeVisitantesSemResposta;
    if (!wifi.conectado) {
        memoria_saude.amostras_wifi_fraco = 0;
        memoria_saude.amostras_wifi_recuperado = 0;
        memoria_saude.alerta_wifi_fraco_ativo = false;
    } else if (wifi.rssi_dbm < -85) {
        memoria_saude.amostras_wifi_recuperado = 0;
        if (memoria_saude.amostras_wifi_fraco < configuracao::AMOSTRAS_WIFI_FRACO)
            memoria_saude.amostras_wifi_fraco++;
        if (memoria_saude.amostras_wifi_fraco >= configuracao::AMOSTRAS_WIFI_FRACO)
            memoria_saude.alerta_wifi_fraco_ativo = true;
    } else if (wifi.rssi_dbm > -80) {
        memoria_saude.amostras_wifi_fraco = 0;
        if (memoria_saude.amostras_wifi_recuperado < configuracao::AMOSTRAS_WIFI_RECUPERADO)
            memoria_saude.amostras_wifi_recuperado++;
        if (memoria_saude.amostras_wifi_recuperado >= configuracao::AMOSTRAS_WIFI_RECUPERADO)
            memoria_saude.alerta_wifi_fraco_ativo = false;
    } else {
        memoria_saude.amostras_wifi_fraco = 0;
        memoria_saude.amostras_wifi_recuperado = 0;
    }
    if (memoria_saude.alerta_wifi_fraco_ativo)
        causas |= CausaSaudeWifiFraco;

    portENTER_CRITICAL(&trava_diagnostico);
    const auto rajada_recente = [instante_ms](uint32_t total,
        uint32_t& observado, int64_t& inicio_ms, uint32_t& acumulados) {
        if (inicio_ms == 0) {
            inicio_ms = instante_ms;
            observado = total;
            return false;
        }
        if (total < observado) {
            inicio_ms = instante_ms;
            acumulados = 0;
            observado = total;
            return false;
        }
        if (instante_ms - inicio_ms >= 15000) {
            inicio_ms = instante_ms;
            acumulados = 0;
        }
        acumulados += std::min(total - observado, 3u - acumulados);
        observado = total;
        if (acumulados < 3u) return false;
        acumulados = 0;
        inicio_ms = instante_ms;
        return true;
    };
    if (rajada_recente(resumo.erros_i2c, memoria_saude.erros_i2c_observados,
                      memoria_saude.inicio_janela_i2c_ms,
                      memoria_saude.erros_i2c_na_janela)) {
        memoria_saude.alerta_i2c_ate_ms = instante_ms + 10000;
    }
    if (rajada_recente(resumo.erros_uart, memoria_saude.erros_uart_observados,
                      memoria_saude.inicio_janela_uart_ms,
                      memoria_saude.erros_uart_na_janela) ||
        resumo.descartes_uart > memoria_saude.descartes_uart_observados) {
        memoria_saude.alerta_uart_ate_ms = instante_ms + 5000;
    }
    if (resumo.falhas_ota > memoria_saude.falhas_ota_observadas) {
        memoria_saude.alerta_ota_ate_ms = instante_ms + 10000;
    }
    memoria_saude.descartes_uart_observados = resumo.descartes_uart;
    memoria_saude.falhas_ota_observadas = resumo.falhas_ota;
    if (instante_ms < memoria_saude.alerta_i2c_ate_ms) causas |= CausaSaudeI2c;
    if (instante_ms < memoria_saude.alerta_uart_ate_ms) causas |= CausaSaudeUart;
    if (instante_ms < memoria_saude.alerta_ota_ate_ms)
        causas |= CausaSaudeOtaRecente;
    if (causas != CausaSaudeNenhuma) {
        memoria_saude.recuperando_ate_ms = instante_ms + 2000;
    }
    const bool recuperando = causas == CausaSaudeNenhuma &&
                             instante_ms < memoria_saude.recuperando_ate_ms;
    portEXIT_CRITICAL(&trava_diagnostico);

    resumo.causas_ativas = causas;
    const uint32_t causas_criticas =
        CausaSaudeHeapCritico | CausaSaudePilhaCritica | CausaSaudeSaidasTracao;
    if ((causas & causas_criticas) != 0) {
        resumo.estado = EstadoSaudeSistema::Falha;
    } else if (causas != CausaSaudeNenhuma) {
        resumo.estado = EstadoSaudeSistema::Atencao;
    } else if (recuperando) {
        resumo.estado = EstadoSaudeSistema::Recuperando;
    }
    return resumo;
}

void tarefa_atualizacao(void*) {
    uint32_t ciclos = 0;
    while (true) {
        if (ciclos++ % 5 == 0) atualizar_tarefas();
        const ResumoSaudeSistema novo = calcular_resumo();
        portENTER_CRITICAL(&trava_diagnostico);
        resumo_publicado = novo;
        portEXIT_CRITICAL(&trava_diagnostico);
        vTaskDelay(pdMS_TO_TICKS(configuracao::INTERVALO_DIAGNOSTICO_MS));
    }
}
}  // namespace

void servico_diagnostico_obter_tarefas(DiagnosticoTarefas* destino) {
    if (destino == nullptr) return;
    portENTER_CRITICAL(&trava_diagnostico);
    if (dados_tarefas != nullptr) *destino = dados_tarefas->publicadas;
    else *destino = {};
    portEXIT_CRITICAL(&trava_diagnostico);
}

PaginaDiagnosticoTarefas servico_diagnostico_obter_pagina_tarefas(
    std::size_t inicio, DiagnosticoTarefa* destino, std::size_t limite) {
    portENTER_CRITICAL(&trava_diagnostico);
    PaginaDiagnosticoTarefas pagina{};
    if (dados_tarefas != nullptr) {
        const auto& publicadas = dados_tarefas->publicadas;
        pagina.valido = publicadas.valido;
        pagina.total = publicadas.quantidade;
        pagina.coletado_em_ms = publicadas.coletado_em_ms;
        if (pagina.valido && destino != nullptr && inicio < pagina.total) {
            pagina.quantidade = std::min(limite, pagina.total - inicio);
            std::copy_n(publicadas.tarefas + inicio, pagina.quantidade, destino);
        }
    }
    portEXIT_CRITICAL(&trava_diagnostico);
    return pagina;
}

ResumoCpuTarefas servico_diagnostico_obter_cpu() {
    portENTER_CRITICAL(&trava_diagnostico);
    const ResumoCpuTarefas copia = cpu_publicada;
    portEXIT_CRITICAL(&trava_diagnostico);
    return copia;
}

esp_err_t servico_diagnostico_iniciar() {
    if (tarefa_diagnostico != nullptr) return ESP_OK;
#if CONFIG_FREERTOS_USE_TRACE_FACILITY
    if (dados_tarefas == nullptr) {
        void* memoria_tarefas = memoria::alocar_dados(1, sizeof(DadosTarefas));
        if (memoria_tarefas != nullptr) {
            auto* dados = new (memoria_tarefas) DadosTarefas{};
            portENTER_CRITICAL(&trava_diagnostico);
            dados_tarefas = dados;
            portEXIT_CRITICAL(&trava_diagnostico);
        } else {
            ESP_LOGW(ETIQUETA, "Diagnóstico detalhado de tarefas sem buffer de memória");
        }
    }
#endif
    // O sensor interno é complementar e não impede o monitoramento restante.
    iniciar_sensor_temperatura();
    const ResumoSaudeSistema inicial = calcular_resumo();
    portENTER_CRITICAL(&trava_diagnostico);
    resumo_publicado = inicial;
    portEXIT_CRITICAL(&trava_diagnostico);
    if (configuracao::criar_tarefa(tarefa_atualizacao, "diagnostico", nullptr, &tarefa_diagnostico) != pdPASS) {
        tarefa_diagnostico = nullptr;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(ETIQUETA, "Saúde do sistema atualizada a cada %lu ms",
             static_cast<unsigned long>(configuracao::INTERVALO_DIAGNOSTICO_MS));
    return ESP_OK;
}

esp_err_t servico_diagnostico_registrar_resultado(
    SensorControlado sensor, esp_err_t resultado) {
    RegistroErroDiagnostico* registro = nullptr;
    switch (sensor) {
        case SensorControlado::Adc: registro = &diagnostico.adc; break;
        case SensorControlado::Mpu6050: registro = &diagnostico.mpu6050; break;
        case SensorControlado::Encoders: registro = &diagnostico.encoder; break;
        case SensorControlado::Ina228: registro = &diagnostico.ina228; break;
        default: return ESP_ERR_INVALID_ARG;
    }
    const uint64_t instante_ms =
        static_cast<uint64_t>(esp_timer_get_time() / 1000);
    portENTER_CRITICAL(&trava_diagnostico);
    registrar_resultado(*registro, resultado, instante_ms);
    portEXIT_CRITICAL(&trava_diagnostico);
    return ESP_OK;
}

EstatisticasSensoresDiagnostico servico_diagnostico_obter_sensores() {
    const EstadoOdometro odometro = servico_odometro_obter_estado();
    portENTER_CRITICAL(&trava_diagnostico);
    EstatisticasSensoresDiagnostico copia = diagnostico;
    portEXIT_CRITICAL(&trava_diagnostico);
    copia.encoder.total += odometro.erros_leitura + odometro.erros_validacao +
                           odometro.divergencias_detectadas;
    copia.persistencia_odometro.total = odometro.erros_persistencia;
    copia.persistencia_odometro.ultimo_erro = odometro.ultimo_erro_persistencia;
    copia.persistencia_odometro.consecutivos =
        odometro.ultimo_erro_persistencia == ESP_OK ? 0 : 1;
    if (copia.encoder.ultimo_erro == ESP_OK &&
        odometro.ultimo_erro_leitura != ESP_OK) {
        copia.encoder.ultimo_erro = odometro.ultimo_erro_leitura;
        copia.encoder.consecutivos = 1;
    }
    if (copia.encoder.ultimo_erro == ESP_OK &&
        odometro.ultimo_erro_validacao != ESP_OK) {
        copia.encoder.ultimo_erro = odometro.ultimo_erro_validacao;
        copia.encoder.consecutivos = 1;
    }
    if (!odometro.rodas_coerentes) {
        copia.encoder.ultimo_erro = ESP_ERR_INVALID_RESPONSE;
        copia.encoder.consecutivos = 1;
    }
    return copia;
}

ResumoSaudeSistema servico_diagnostico_obter_resumo() {
    portENTER_CRITICAL(&trava_diagnostico);
    const ResumoSaudeSistema copia = resumo_publicado;
    portEXIT_CRITICAL(&trava_diagnostico);
    return copia;
}

RetratoDiagnosticoSistema servico_diagnostico_obter_retrato() {
    RetratoDiagnosticoSistema retrato{};
    retrato.coletado_em_ms = static_cast<uint64_t>(esp_timer_get_time() / 1000);
    (void)telemetria_veiculo::obter_ultima(retrato.telemetria_atual);
    const EstatisticasTelemetria telemetria =
        servico_telemetria_obter_estatisticas();
    retrato.telemetria.ultima_sequencia = telemetria.ultima_sequencia;
    retrato.telemetria.pacotes_gerados = telemetria.pacotes_gerados;
    retrato.telemetria.pacotes_com_falha = telemetria.pacotes_com_falha;
    retrato.telemetria.ultimo_crc16 = telemetria.ultimo_crc16;
    retrato.sensores = servico_diagnostico_obter_sensores();
    retrato.saude = servico_diagnostico_obter_resumo();
    const EstatisticasI2c i2c = gerenciador_i2c_obter_estatisticas();
    retrato.i2c = {i2c.operacoes_ok, i2c.erros, i2c.sondagens_ok,
                   i2c.enderecos_ausentes, i2c.ultimo_erro,
                   i2c.esperas_expiradas, i2c.timeouts_transferencia};

    const auto copiar_supervisao = [](const EstadoModuloSupervisionado& origem) {
        return DiagnosticoSupervisao{origem.idade_ultimo_pulso_ms,
                                     origem.falhas_detectadas,
                                     origem.recuperacoes_ok};
    };
    retrato.supervisao_telemetria = copiar_supervisao(
        servico_supervisao_obter_estado(ModuloSupervisionado::TarefaTelemetria));
    retrato.supervisao_equipe = copiar_supervisao(
        servico_supervisao_obter_estado(ModuloSupervisionado::UartEquipe));
    retrato.supervisao_visitantes = copiar_supervisao(
        servico_supervisao_obter_estado(ModuloSupervisionado::UartVisitantes));

    const auto copiar_encoder = [](const EstadoEncoderIncremental& origem) {
        DiagnosticoEncoder destino{};
        destino.inicializado = origem.inicializado;
        destino.pino_a = static_cast<int>(origem.pino_a);
        destino.pino_b = static_cast<int>(origem.pino_b);
        destino.contagens_por_giro = origem.contagens_por_giro;
        destino.contagem_atual = origem.contagem_atual;
        destino.transbordamentos_compensados = origem.transbordamentos_compensados;
        destino.leituras_ok = origem.leituras_ok;
        destino.erros_leitura = origem.erros_leitura;
        return destino;
    };
    retrato.encoder_esquerdo = copiar_encoder(encoder_incremental_obter_estado(
        EncoderIncrementalId::RodaEsquerda));
    retrato.encoder_direito = copiar_encoder(encoder_incremental_obter_estado(
        EncoderIncrementalId::RodaDireita));

    const EstadoOdometro odometro = servico_odometro_obter_estado();
    retrato.odometro.roda_esquerda = {
        odometro.roda_esquerda.contagens_acumuladas,
        odometro.roda_esquerda.percurso_m,
        odometro.roda_esquerda.velocidade_kmh,
        odometro.roda_esquerda.metros_por_contagem};
    retrato.odometro.roda_direita = {
        odometro.roda_direita.contagens_acumuladas,
        odometro.roda_direita.percurso_m,
        odometro.roda_direita.velocidade_kmh,
        odometro.roda_direita.metros_por_contagem};
    retrato.odometro.percurso_m = odometro.percurso_m;
    retrato.odometro.odometro_m = odometro.odometro_m;
    retrato.odometro.velocidade_kmh = odometro.velocidade_kmh;
    retrato.odometro.erros_persistencia = odometro.erros_persistencia;
    retrato.odometro.erros_validacao = odometro.erros_validacao;
    retrato.odometro.divergencias_detectadas = odometro.divergencias_detectadas;
    retrato.odometro.rodas_coerentes = odometro.rodas_coerentes;
    retrato.odometro.persistencia_disponivel = odometro.persistencia_disponivel;
    retrato.odometro.persistencia_pendente = odometro.persistencia_pendente;

    const ResumoWifi wifi = servico_wifi_obter_resumo();
    retrato.wifi.radio_ativo = wifi.radio_ativo;
    retrato.wifi.conectado = wifi.conectado;
    std::strncpy(retrato.wifi.rede_ativa, wifi.rede_ativa,
                 sizeof(retrato.wifi.rede_ativa) - 1);
    retrato.wifi.rssi_dbm = wifi.rssi_dbm;
    retrato.wifi.canal = wifi.canal;
    retrato.wifi.ultimo_motivo_desconexao = wifi.ultimo_motivo_desconexao;
    retrato.wifi.ultimo_erro = wifi.ultimo_erro;
    return retrato;
}

const char* servico_diagnostico_nome_estado(EstadoSaudeSistema estado) {
    switch (estado) {
        case EstadoSaudeSistema::Saudavel: return "saudável";
        case EstadoSaudeSistema::Recuperando: return "recuperando";
        case EstadoSaudeSistema::Atencao: return "atenção";
        case EstadoSaudeSistema::Falha: return "falha";
    }
    return "desconhecido";
}
