// Implementa filas, eventos, transmissão e recuperação das UARTs.
#include "nucleo/configuracao/placa.h"
#include "nucleo/configuracao/tarefas.h"
#include "nucleo/memoria.h"
#include "gerenciadores/uart.h"

#include <atomic>
#include <cstring>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nucleo/configuracao/comunicacao.h"

namespace {
constexpr char ETIQUETA[] = "gerenciador_uart";
constexpr int64_t INTERVALO_LOG_EVENTO_MS = 3000;

struct MensagemTx {
    size_t tamanho = 0;
    uint8_t dados[configuracao::TAMANHO_MAXIMO_MENSAGEM_UART_ASSINCRONA]{};
};

struct CanalUart {
    DestinoUart destino;
    const char* nome;
    uart_port_t porta;
    gpio_num_t pino_tx;
    gpio_num_t pino_rx;
    SemaphoreHandle_t mutex_rx;
    SemaphoreHandle_t mutex_tx;
    QueueHandle_t fila_eventos;
    QueueHandle_t fila_tx;
    TaskHandle_t tarefa_eventos;
    TaskHandle_t tarefa_tx;
    int64_t ultimo_log_evento_ms;
    uint32_t logs_eventos_suprimidos;
    EstatisticasUart estatisticas;
    MensagemTx ultima_telemetria{};
    std::atomic_bool fifo_perdeu_bytes{false};
    bool reiniciar_parser = false;  // Protegido por mutex_rx.
};

CanalUart canais[] = {
    {DestinoUart::Equipe, "equipe", configuracao::UART_EQUIPE,
     configuracao::PINO_UART_EQUIPE_TX, configuracao::PINO_UART_EQUIPE_RX,
     nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0, 0, {}},
    {DestinoUart::Visitantes, "visitantes", configuracao::UART_VISITANTES,
     configuracao::PINO_UART_VISITANTES_TX, configuracao::PINO_UART_VISITANTES_RX,
     nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, 0, 0, {}},
};

portMUX_TYPE trava_estatisticas = portMUX_INITIALIZER_UNLOCKED;

CanalUart* encontrar_canal(DestinoUart destino) {
    for (auto& canal : canais) {
        if (canal.destino == destino) return &canal;
    }
    return nullptr;
}

void registrar_erro_tx(CanalUart& canal, esp_err_t erro) {
    portENTER_CRITICAL(&trava_estatisticas);
    canal.estatisticas.erros_envio++;
    canal.estatisticas.ultimo_erro_envio = erro;
    portEXIT_CRITICAL(&trava_estatisticas);
}

void registrar_erro_rx(CanalUart& canal, esp_err_t erro, bool timeout_mutex = false) {
    portENTER_CRITICAL(&trava_estatisticas);
    canal.estatisticas.erros_recepcao++;
    canal.estatisticas.ultimo_erro_recepcao = erro;
    if (timeout_mutex) canal.estatisticas.timeouts_mutex_rx++;
    else canal.estatisticas.erros_driver_rx++;
    portEXIT_CRITICAL(&trava_estatisticas);
}

esp_err_t liberar_canal(CanalUart& canal) {
    if (canal.tarefa_eventos != nullptr) {
        vTaskDelete(canal.tarefa_eventos);
        canal.tarefa_eventos = nullptr;
    }
    if (canal.tarefa_tx != nullptr) {
        vTaskDelete(canal.tarefa_tx);
        canal.tarefa_tx = nullptr;
    }

    esp_err_t resultado = ESP_OK;
    if (canal.estatisticas.inicializado || canal.fila_eventos != nullptr) {
        const esp_err_t erro = uart_driver_delete(canal.porta);
        if (erro != ESP_OK && erro != ESP_ERR_INVALID_STATE) resultado = erro;
    }
    canal.fila_eventos = nullptr;  // Pertencia ao driver UART.
    canal.fifo_perdeu_bytes = false;
    canal.reiniciar_parser = false;
    if (canal.fila_tx != nullptr) {
        memoria::excluir_fila_dados(canal.fila_tx);
        canal.fila_tx = nullptr;
    }
    if (canal.mutex_rx != nullptr) {
        vSemaphoreDelete(canal.mutex_rx);
        canal.mutex_rx = nullptr;
    }
    if (canal.mutex_tx != nullptr) {
        vSemaphoreDelete(canal.mutex_tx);
        canal.mutex_tx = nullptr;
    }
    portENTER_CRITICAL(&trava_estatisticas);
    canal.estatisticas.inicializado = false;
    canal.estatisticas.ocupacao_fila_tx = 0;
    canal.ultima_telemetria.tamanho = 0;
    if (resultado != ESP_OK) canal.estatisticas.ultimo_erro_envio = resultado;
    portEXIT_CRITICAL(&trava_estatisticas);
    return resultado;
}

void tarefa_eventos_uart(void* argumento) {
    auto& canal = *static_cast<CanalUart*>(argumento);
    uart_event_t evento{};
    while (true) {
        if (xQueueReceive(canal.fila_eventos, &evento, portMAX_DELAY) != pdTRUE) continue;
        if (evento.type == UART_DATA) continue;

        bool evento_erro = true;
        portENTER_CRITICAL(&trava_estatisticas);
        switch (evento.type) {
            case UART_FIFO_OVF: canal.estatisticas.estouros_fifo++; break;
            case UART_BUFFER_FULL:
                canal.estatisticas.buffers_cheios++;
                evento_erro = false;
                break;
            case UART_FRAME_ERR: canal.estatisticas.erros_quadro++; break;
            case UART_PARITY_ERR: canal.estatisticas.erros_paridade++; break;
            case UART_BREAK:
                canal.estatisticas.sinais_break++;
                evento_erro = false;
                break;
            default: evento_erro = false; break;
        }
        if (evento_erro) {
            canal.estatisticas.erros_recepcao++;
            canal.estatisticas.ultimo_erro_recepcao = ESP_FAIL;
        }
        portEXIT_CRITICAL(&trava_estatisticas);

        // O driver mantém os bytes da fila cheia e os devolve quando o leitor
        // abre espaço. Só o transbordamento do FIFO indica perda de bytes.
        if (evento.type == UART_FIFO_OVF) canal.fifo_perdeu_bytes = true;

        const int64_t agora_ms = esp_timer_get_time() / 1000;
        if (canal.ultimo_log_evento_ms != 0 &&
            agora_ms - canal.ultimo_log_evento_ms < INTERVALO_LOG_EVENTO_MS) {
            canal.logs_eventos_suprimidos++;
            continue;
        }
        const uint32_t suprimidos = canal.logs_eventos_suprimidos;
        canal.logs_eventos_suprimidos = 0;
        canal.ultimo_log_evento_ms = agora_ms;
        if (evento.type == UART_FIFO_OVF) {
            ESP_LOGW(ETIQUETA, "%s: perda de bytes no FIFO; eventos suprimidos=%lu",
                     canal.nome, static_cast<unsigned long>(suprimidos));
        } else if (evento.type == UART_BUFFER_FULL) {
            ESP_LOGW(ETIQUETA, "%s: fila RX chegou à capacidade; eventos suprimidos=%lu",
                     canal.nome, static_cast<unsigned long>(suprimidos));
        } else if (evento.type == UART_FRAME_ERR) {
            ESP_LOGE(ETIQUETA,
                     "%s: erro de quadro; verifique baud rate e sinal; eventos suprimidos=%lu",
                     canal.nome, static_cast<unsigned long>(suprimidos));
        } else if (evento.type == UART_PARITY_ERR) {
            ESP_LOGE(ETIQUETA, "%s: erro de paridade; eventos suprimidos=%lu",
                     canal.nome, static_cast<unsigned long>(suprimidos));
        } else if (evento.type == UART_BREAK) {
            ESP_LOGW(ETIQUETA, "%s: sinal de break detectado; eventos suprimidos=%lu",
                     canal.nome, static_cast<unsigned long>(suprimidos));
        } else {
            ESP_LOGW(ETIQUETA, "%s: evento UART não tratado (%d); eventos suprimidos=%lu",
                     canal.nome, evento.type, static_cast<unsigned long>(suprimidos));
        }
    }
}

bool resincronizar_recepcao(CanalUart& canal) {
    const bool fifo_perdeu_bytes = canal.fifo_perdeu_bytes.exchange(false);
    if (fifo_perdeu_bytes) {
        const esp_err_t erro = uart_flush_input(canal.porta);
        if (erro != ESP_OK) registrar_erro_rx(canal, erro);
    }
    const bool reiniciar = canal.reiniciar_parser || fifo_perdeu_bytes;
    canal.reiniciar_parser = false;
    return reiniciar;
}

esp_err_t transmitir_canal(CanalUart& canal, const void* dados, size_t tamanho,
                           TickType_t tempo_limite) {
    if (!canal.estatisticas.inicializado) {
        registrar_erro_tx(canal, ESP_ERR_INVALID_STATE);
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(canal.mutex_tx, tempo_limite) != pdTRUE) {
        registrar_erro_tx(canal, ESP_ERR_TIMEOUT);
        return ESP_ERR_TIMEOUT;
    }
    const int escritos = uart_write_bytes(canal.porta, dados, tamanho);
    esp_err_t resultado = escritos == static_cast<int>(tamanho)
                              ? uart_wait_tx_done(canal.porta, tempo_limite)
                              : ESP_FAIL;
    xSemaphoreGive(canal.mutex_tx);

    portENTER_CRITICAL(&trava_estatisticas);
    if (resultado == ESP_OK) {
        canal.estatisticas.envios_ok++;
        canal.estatisticas.bytes_enviados += tamanho;
        canal.estatisticas.ultimo_erro_envio = ESP_OK;
    } else {
        canal.estatisticas.erros_envio++;
        canal.estatisticas.ultimo_erro_envio = resultado;
    }
    portEXIT_CRITICAL(&trava_estatisticas);
    if (resultado != ESP_OK) {
        ESP_LOGE(ETIQUETA, "%s: falha física ao transmitir %u bytes: %s",
                 canal.nome, static_cast<unsigned>(tamanho),
                 esp_err_to_name(resultado));
    }
    return resultado;
}

void tarefa_transmissao_uart(void* argumento) {
    auto& canal = *static_cast<CanalUart*>(argumento);
    MensagemTx mensagem{};
    while (true) {
        const bool comando = xQueueReceive(canal.fila_tx, &mensagem, 0) == pdTRUE;
        portENTER_CRITICAL(&trava_estatisticas);
        if (!comando) {
            mensagem = canal.ultima_telemetria;
            canal.ultima_telemetria.tamanho = 0;
        }
        portEXIT_CRITICAL(&trava_estatisticas);
        if (mensagem.tamanho == 0) {
            (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        (void)transmitir_canal(canal, mensagem.dados, mensagem.tamanho,
                              pdMS_TO_TICKS(250));
        const auto ocupacao = static_cast<uint16_t>(uxQueueMessagesWaiting(canal.fila_tx));
        portENTER_CRITICAL(&trava_estatisticas);
        canal.estatisticas.ocupacao_fila_tx = ocupacao;
        portEXIT_CRITICAL(&trava_estatisticas);
    }
}

esp_err_t configurar_canal(CanalUart& canal) {
    if (canal.estatisticas.inicializado) return ESP_OK;
    if (canal.mutex_rx == nullptr) canal.mutex_rx = xSemaphoreCreateMutex();
    if (canal.mutex_tx == nullptr) canal.mutex_tx = xSemaphoreCreateMutex();
    if (canal.fila_tx == nullptr) {
        canal.fila_tx = memoria::criar_fila_dados(configuracao::CAPACIDADE_FILA_UART_TX,
                                     sizeof(MensagemTx));
    }
    if (canal.mutex_rx == nullptr || canal.mutex_tx == nullptr || canal.fila_tx == nullptr) {
        ESP_LOGE(ETIQUETA, "%s: memoria insuficiente para recursos UART", canal.nome);
        registrar_erro_tx(canal, ESP_ERR_NO_MEM);
        liberar_canal(canal);
        return ESP_ERR_NO_MEM;
    }

    uart_config_t parametros{};
    parametros.baud_rate = configuracao::VELOCIDADE_UART;
    parametros.data_bits = UART_DATA_8_BITS;
    parametros.parity = UART_PARITY_DISABLE;
    parametros.stop_bits = UART_STOP_BITS_1;
    parametros.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    parametros.source_clk = UART_SCLK_DEFAULT;

    esp_err_t erro = uart_driver_install(canal.porta, configuracao::TAMANHO_BUFFER_UART_RX,
                                         configuracao::TAMANHO_BUFFER_UART_TX, 20,
                                         &canal.fila_eventos, 0);
    if (erro == ESP_OK) erro = uart_param_config(canal.porta, &parametros);
    if (erro == ESP_OK) {
        erro = uart_set_pin(canal.porta, canal.pino_tx, canal.pino_rx,
                            UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (erro == ESP_OK) erro = gpio_pullup_en(canal.pino_rx);
    if (erro == ESP_OK &&
        configuracao::criar_tarefa(tarefa_eventos_uart, canal.nome, &canal, &canal.tarefa_eventos) != pdPASS) {
        erro = ESP_ERR_NO_MEM;
    }
    if (erro == ESP_OK) {
        const char* nome_tarefa = canal.destino == DestinoUart::Equipe
                                      ? "uart_tx_equipe" : "uart_tx_visitantes";
        if (configuracao::criar_tarefa(tarefa_transmissao_uart, nome_tarefa, &canal, &canal.tarefa_tx) != pdPASS) {
            erro = ESP_ERR_NO_MEM;
        }
    }
    if (erro != ESP_OK) {
        ESP_LOGE(ETIQUETA, "%s: inicializacao falhou: %s", canal.nome,
                 esp_err_to_name(erro));
        if (canal.tarefa_eventos != nullptr) {
            vTaskDelete(canal.tarefa_eventos);
            canal.tarefa_eventos = nullptr;
        }
        if (canal.tarefa_tx != nullptr) {
            vTaskDelete(canal.tarefa_tx);
            canal.tarefa_tx = nullptr;
        }
        uart_driver_delete(canal.porta);
        canal.fila_eventos = nullptr;
        registrar_erro_tx(canal, erro);
        return erro;
    }

    portENTER_CRITICAL(&trava_estatisticas);
    canal.estatisticas.inicializado = true;
    portEXIT_CRITICAL(&trava_estatisticas);
    ESP_LOGI(ETIQUETA, "%s pronta: UART %d, TX=%d, RX=%d, %d baud 8N1",
             canal.nome, canal.porta, canal.pino_tx, canal.pino_rx,
             configuracao::VELOCIDADE_UART);
    return ESP_OK;
}

esp_err_t enviar_canal(CanalUart& canal, const void* dados, size_t tamanho,
                       TickType_t tempo_limite) {
    if (!canal.estatisticas.inicializado) {
        ESP_LOGE(ETIQUETA, "%s: envio antes da inicializacao", canal.nome);
        registrar_erro_tx(canal, ESP_ERR_INVALID_STATE);
        return ESP_ERR_INVALID_STATE;
    }
    MensagemTx mensagem{};
    mensagem.tamanho = tamanho;
    std::memcpy(mensagem.dados, dados, tamanho);
    const BaseType_t enviado = xQueueSend(canal.fila_tx, &mensagem, tempo_limite);
    const uint16_t ocupacao =
        static_cast<uint16_t>(uxQueueMessagesWaiting(canal.fila_tx));
    portENTER_CRITICAL(&trava_estatisticas);
    canal.estatisticas.ocupacao_fila_tx = ocupacao;
    if (canal.estatisticas.ocupacao_fila_tx > canal.estatisticas.maior_ocupacao_fila_tx) {
        canal.estatisticas.maior_ocupacao_fila_tx = canal.estatisticas.ocupacao_fila_tx;
    }
    if (enviado == pdTRUE) {
        canal.estatisticas.mensagens_enfileiradas++;
    } else {
        canal.estatisticas.mensagens_descartadas++;
        canal.estatisticas.erros_envio++;
        canal.estatisticas.ultimo_erro_envio = ESP_ERR_TIMEOUT;
    }
    portEXIT_CRITICAL(&trava_estatisticas);
    if (enviado == pdTRUE) xTaskNotifyGive(canal.tarefa_tx);
    if (enviado != pdTRUE) {
        ESP_LOGE(ETIQUETA, "%s: fila TX cheia; mensagem de %u bytes descartada",
                 canal.nome, static_cast<unsigned>(tamanho));
        return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}
}  // namespace

esp_err_t gerenciador_uart_iniciar() {
    for (auto& canal : canais) {
        const esp_err_t erro = configurar_canal(canal);
        if (erro != ESP_OK) {
            for (auto& configurado : canais) liberar_canal(configurado);
            return erro;
        }
    }
    ESP_LOGI(ETIQUETA, "Interfaces UART prontas");
    return ESP_OK;
}

esp_err_t gerenciador_uart_encerrar() {
    esp_err_t primeiro_erro = ESP_OK;
    for (auto& canal : canais) {
        const esp_err_t erro = liberar_canal(canal);
        if (primeiro_erro == ESP_OK && erro != ESP_OK) primeiro_erro = erro;
    }
    return primeiro_erro;
}

esp_err_t gerenciador_uart_enfileirar(DestinoUart destino, const void* dados,
                                      size_t tamanho, TickType_t tempo_limite) {
    if (dados == nullptr || tamanho == 0 ||
        tamanho > configuracao::TAMANHO_MAXIMO_MENSAGEM_UART_ASSINCRONA) {
        ESP_LOGE(ETIQUETA, "Envio rejeitado: argumento invalido");
        return ESP_ERR_INVALID_ARG;
    }
    if (destino == DestinoUart::Todos) {
        esp_err_t equipe = enviar_canal(canais[0], dados, tamanho, tempo_limite);
        esp_err_t visitantes = enviar_canal(canais[1], dados, tamanho, tempo_limite);
        return equipe != ESP_OK ? equipe : visitantes;
    }
    CanalUart* canal = encontrar_canal(destino);
    if (canal == nullptr) {
        ESP_LOGE(ETIQUETA, "Destino UART invalido");
        return ESP_ERR_INVALID_ARG;
    }
    return enviar_canal(*canal, dados, tamanho, tempo_limite);
}

esp_err_t gerenciador_uart_publicar_telemetria(DestinoUart destino,
                                               const void* dados, size_t tamanho) {
    auto* canal = encontrar_canal(destino);
    if (canal == nullptr || dados == nullptr || tamanho == 0 ||
        tamanho > sizeof(canal->ultima_telemetria.dados)) return ESP_ERR_INVALID_ARG;

    portENTER_CRITICAL(&trava_estatisticas);
    if (!canal->estatisticas.inicializado) {
        portEXIT_CRITICAL(&trava_estatisticas);
        return ESP_ERR_INVALID_STATE;
    }
    if (canal->ultima_telemetria.tamanho != 0) canal->estatisticas.telemetrias_substituidas++;
    std::memcpy(canal->ultima_telemetria.dados, dados, tamanho);
    canal->ultima_telemetria.tamanho = tamanho;
    canal->estatisticas.mensagens_enfileiradas++;
    portEXIT_CRITICAL(&trava_estatisticas);
    xTaskNotifyGive(canal->tarefa_tx);
    return ESP_OK;
}

esp_err_t gerenciador_uart_enviar(DestinoUart destino, const void* dados,
                                  size_t tamanho, TickType_t tempo_limite) {
    if (dados == nullptr || tamanho == 0 ||
        tamanho > configuracao::TAMANHO_MAXIMO_MENSAGEM_UART) {
        return ESP_ERR_INVALID_ARG;
    }
    if (destino == DestinoUart::Todos) {
        const esp_err_t equipe = transmitir_canal(
            canais[0], dados, tamanho, tempo_limite);
        const esp_err_t visitantes = transmitir_canal(
            canais[1], dados, tamanho, tempo_limite);
        return equipe != ESP_OK ? equipe : visitantes;
    }
    CanalUart* canal = encontrar_canal(destino);
    return canal == nullptr
               ? ESP_ERR_INVALID_ARG
               : transmitir_canal(*canal, dados, tamanho, tempo_limite);
}

int gerenciador_uart_receber(DestinoUart origem, void* buffer, size_t capacidade,
                             TickType_t tempo_limite) {
    CanalUart* canal = encontrar_canal(origem);
    if (canal == nullptr || buffer == nullptr || capacidade == 0 || capacidade > INT_MAX) {
        ESP_LOGE(ETIQUETA, "Recepcao rejeitada: argumento invalido");
        return -1;
    }
    if (!canal->estatisticas.inicializado) {
        ESP_LOGE(ETIQUETA, "%s: recepcao antes da inicializacao", canal->nome);
        registrar_erro_rx(*canal, ESP_ERR_INVALID_STATE);
        return -1;
    }
    if (xSemaphoreTake(canal->mutex_rx, tempo_limite) != pdTRUE) {
        registrar_erro_rx(*canal, ESP_ERR_TIMEOUT, true);
        return -1;
    }
    if (resincronizar_recepcao(*canal)) {
        xSemaphoreGive(canal->mutex_rx);
        return -1;
    }
    int recebidos = uart_read_bytes(canal->porta, buffer, 1, tempo_limite);
    if (recebidos == 1 && capacidade > 1) {
        // Processe também o final de um quadro curto sem esperar completar o lote.
        const int disponiveis = uart_read_bytes(
            canal->porta, static_cast<uint8_t*>(buffer) + 1, capacidade - 1, 0);
        recebidos = disponiveis < 0 ? disponiveis : recebidos + disponiveis;
    }
    if (resincronizar_recepcao(*canal)) {
        xSemaphoreGive(canal->mutex_rx);
        return -1;
    }
    xSemaphoreGive(canal->mutex_rx);

    if (recebidos > 0) {
        portENTER_CRITICAL(&trava_estatisticas);
        canal->estatisticas.recepcoes_ok++;
        canal->estatisticas.ultimo_erro_recepcao = ESP_OK;
        canal->estatisticas.bytes_recebidos += recebidos;
        portEXIT_CRITICAL(&trava_estatisticas);
    } else if (recebidos < 0) {
        registrar_erro_rx(*canal, ESP_FAIL);
        ESP_LOGE(ETIQUETA, "%s: leitura falhou", canal->nome);
    }
    return recebidos;
}

esp_err_t gerenciador_uart_recuperar(DestinoUart destino) {
    CanalUart* canal = encontrar_canal(destino);
    if (canal == nullptr || destino == DestinoUart::Todos) return ESP_ERR_INVALID_ARG;
    if (!canal->estatisticas.inicializado || canal->mutex_rx == nullptr ||
        canal->mutex_tx == nullptr || canal->fila_eventos == nullptr ||
        canal->fila_tx == nullptr) {
        return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGW(ETIQUETA, "%s: iniciando recuperação localizada do canal", canal->nome);
    if (xSemaphoreTake(canal->mutex_rx, pdMS_TO_TICKS(250)) != pdTRUE) {
        registrar_erro_rx(*canal, ESP_ERR_TIMEOUT, true);
        return ESP_ERR_TIMEOUT;
    }
    if (xSemaphoreTake(canal->mutex_tx, pdMS_TO_TICKS(250)) != pdTRUE) {
        xSemaphoreGive(canal->mutex_rx);
        registrar_erro_tx(*canal, ESP_ERR_TIMEOUT);
        return ESP_ERR_TIMEOUT;
    }
    canal->reiniciar_parser = true;
    esp_err_t erro = uart_flush_input(canal->porta);
    if (erro == ESP_OK) erro = uart_set_baudrate(canal->porta, configuracao::VELOCIDADE_UART);
    if (erro == ESP_OK) {
        erro = uart_set_pin(canal->porta, canal->pino_tx, canal->pino_rx,
                            UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (erro == ESP_OK) erro = gpio_pullup_en(canal->pino_rx);
    portENTER_CRITICAL(&trava_estatisticas);
    canal->estatisticas.recuperacoes++;
    if (erro == ESP_OK) {
        canal->estatisticas.ultimo_erro_envio = ESP_OK;
        canal->estatisticas.ultimo_erro_recepcao = ESP_OK;
    }
    portEXIT_CRITICAL(&trava_estatisticas);
    xSemaphoreGive(canal->mutex_tx);
    xSemaphoreGive(canal->mutex_rx);
    if (erro == ESP_OK) ESP_LOGI(ETIQUETA, "%s: recuperação concluída", canal->nome);
    else registrar_erro_rx(*canal, erro);
    return erro;
}

EstatisticasUart gerenciador_uart_obter_estatisticas(DestinoUart destino) {
    EstatisticasUart copia{};
    CanalUart* canal = encontrar_canal(destino);
    if (canal == nullptr) return copia;
    portENTER_CRITICAL(&trava_estatisticas);
    copia = canal->estatisticas;
    portEXIT_CRITICAL(&trava_estatisticas);
    return copia;
}
