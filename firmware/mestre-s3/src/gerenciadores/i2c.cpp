// Implementa acesso mutuamente exclusivo e métricas do barramento I2C.
#include "gerenciadores/i2c.h"

#include <algorithm>
#include <climits>

#include "driver/i2c.h"
#include "esp_intr_alloc.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nucleo/configuracao/i2c.h"
#include "nucleo/configuracao/placa.h"
#include "nucleo/configuracao/tracao.h"

namespace {
constexpr char ETIQUETA[] = "gerenciador_i2c";
SemaphoreHandle_t mutex_barramento = nullptr;
portMUX_TYPE trava_estatisticas = portMUX_INITIALIZER_UNLOCKED;
EstatisticasI2c estatisticas{};
int64_t ultimo_log_erro_us = 0;
uint32_t logs_suprimidos = 0;
constexpr int64_t INTERVALO_LOG_ERRO_US = 5000000;
constexpr TickType_t PRAZO_TRANSFERENCIA_PERIFERICOS =
    pdMS_TO_TICKS(configuracao::PRAZO_TRANSFERENCIA_PERIFERICOS_I2C_MS);
static_assert(PRAZO_TRANSFERENCIA_PERIFERICOS > 0 &&
              PRAZO_TRANSFERENCIA_PERIFERICOS < pdMS_TO_TICKS(configuracao::PRAZO_I2C_MCP4725_MS));
uint8_t endereco_em_uso = 0;
int64_t ocupado_desde_us = 0;
unsigned profundidade_reserva = 0;

bool barramento_inicializado() {
    portENTER_CRITICAL(&trava_estatisticas);
    const bool pronto = estatisticas.inicializado;
    portEXIT_CRITICAL(&trava_estatisticas);
    return pronto;
}

SemaphoreHandle_t obter_mutex_barramento() {
    portENTER_CRITICAL(&trava_estatisticas);
    SemaphoreHandle_t mutex = mutex_barramento;
    portEXIT_CRITICAL(&trava_estatisticas);
    if (mutex != nullptr) return mutex;

    SemaphoreHandle_t candidato = xSemaphoreCreateRecursiveMutex();
    portENTER_CRITICAL(&trava_estatisticas);
    if (mutex_barramento == nullptr) {
        mutex_barramento = candidato;
        candidato = nullptr;
    }
    mutex = mutex_barramento;
    portEXIT_CRITICAL(&trava_estatisticas);
    if (candidato != nullptr) vSemaphoreDelete(candidato);
    return mutex;
}

bool argumentos_validos(uint8_t endereco, const void* dados, size_t tamanho) {
    return endereco <= 0x7F && dados != nullptr && tamanho > 0 && tamanho <= INT_MAX;
}

bool reservar_barramento(uint8_t endereco, TickType_t limite) {
    if (xSemaphoreTakeRecursive(mutex_barramento, limite) != pdTRUE) return false;
    portENTER_CRITICAL(&trava_estatisticas);
    if (profundidade_reserva++ == 0) {
        endereco_em_uso = endereco;
        ocupado_desde_us = esp_timer_get_time();
    }
    portEXIT_CRITICAL(&trava_estatisticas);
    return true;
}

void liberar_barramento() {
    portENTER_CRITICAL(&trava_estatisticas);
    if (--profundidade_reserva == 0) {
        ocupado_desde_us = 0;
        endereco_em_uso = 0;
    }
    portEXIT_CRITICAL(&trava_estatisticas);
    xSemaphoreGiveRecursive(mutex_barramento);
}

TickType_t tempo_restante(TickType_t inicio, TickType_t limite) {
    if (limite == portMAX_DELAY) return limite;
    const TickType_t decorrido = xTaskGetTickCount() - inicio;
    return decorrido < limite ? limite - decorrido : 0;
}

TickType_t prazo_transferencia(uint8_t endereco, TickType_t inicio, TickType_t limite) {
    const TickType_t restante = tempo_restante(inicio, limite);
    // Evita que uma operação de outro dispositivo use todo o prazo do DAC.
    return endereco == configuracao::ENDERECO_MCP4725 ? restante :
        std::min(restante, PRAZO_TRANSFERENCIA_PERIFERICOS);
}

void registrar_falha_dac(esp_err_t erro, int64_t espera_us) {
    portENTER_CRITICAL(&trava_estatisticas);
    estatisticas.ultima_falha_dac = {esp_timer_get_time(), espera_us, erro};
    portEXIT_CRITICAL(&trava_estatisticas);
}

struct ResultadoEscrita {
    esp_err_t erro;
    bool transferencia_iniciada;
};

ResultadoEscrita tentar_escrever(uint8_t endereco, const void* dados, size_t tamanho,
                                 TickType_t limite) {
    const bool escrita_dac = endereco == configuracao::ENDERECO_MCP4725;
    const int64_t inicio_us = escrita_dac ? esp_timer_get_time() : 0;
    const TickType_t inicio = xTaskGetTickCount();
    if (!reservar_barramento(endereco, limite)) {
        return {ESP_ERR_NOT_FINISHED, false};
    }
    const int64_t espera_us = escrita_dac ? esp_timer_get_time() - inicio_us : 0;
    const TickType_t restante = prazo_transferencia(endereco, inicio, limite);
    const esp_err_t erro = restante == 0 ? ESP_ERR_NOT_FINISHED : i2c_master_write_to_device(
        configuracao::PORTA_I2C, endereco, static_cast<const uint8_t*>(dados), tamanho,
        restante);
    if (escrita_dac && restante != 0 && erro != ESP_OK)
        registrar_falha_dac(erro, espera_us);
    liberar_barramento();
    return {erro, restante != 0};
}

void registrar_resultado(esp_err_t resultado, size_t escritos, size_t lidos,
                         bool transferencia = false) {
    portENTER_CRITICAL(&trava_estatisticas);
    if (resultado == ESP_OK) {
        estatisticas.operacoes_ok++;
        estatisticas.bytes_escritos += escritos;
        estatisticas.bytes_lidos += lidos;
        estatisticas.ultimo_erro = ESP_OK;
    } else if (resultado == ESP_ERR_NOT_FINISHED && !transferencia) {
        estatisticas.esperas_expiradas++;
    } else {
        estatisticas.erros++;
        estatisticas.ultimo_erro = resultado;
        if (resultado == ESP_ERR_TIMEOUT && transferencia) estatisticas.timeouts_transferencia++;
    }
    portEXIT_CRITICAL(&trava_estatisticas);
}

void registrar_sondagem(esp_err_t resultado, bool transferencia) {
    portENTER_CRITICAL(&trava_estatisticas);
    if (resultado == ESP_OK) {
        estatisticas.sondagens_ok++;
        estatisticas.ultimo_erro = ESP_OK;
    } else if (resultado == ESP_FAIL) {
        // O driver legado retorna ESP_FAIL quando o endereço não responde ao
        // ACK. Isso é resultado normal de uma sondagem, não falha do barramento.
        estatisticas.enderecos_ausentes++;
        estatisticas.ultimo_erro = ESP_OK;
    } else {
        estatisticas.erros++;
        estatisticas.ultimo_erro = resultado;
        if (resultado == ESP_ERR_TIMEOUT && transferencia) estatisticas.timeouts_transferencia++;
    }
    portEXIT_CRITICAL(&trava_estatisticas);
}

bool reservar_log_erro(uint32_t* suprimidos) {
    const int64_t agora_us = esp_timer_get_time();
    bool registrar = false;
    portENTER_CRITICAL(&trava_estatisticas);
    if (ultimo_log_erro_us == 0 ||
        agora_us - ultimo_log_erro_us >= INTERVALO_LOG_ERRO_US) {
        ultimo_log_erro_us = agora_us;
        *suprimidos = logs_suprimidos;
        logs_suprimidos = 0;
        registrar = true;
    } else {
        logs_suprimidos++;
    }
    portEXIT_CRITICAL(&trava_estatisticas);
    return registrar;
}

void registrar_falha_operacao(const char* operacao, uint8_t endereco,
                              esp_err_t erro) {
    uint32_t suprimidos = 0;
    if (!reservar_log_erro(&suprimidos)) return;
    ESP_LOGE(ETIQUETA,
             "Falha ao %s o endereco 0x%02X: %s (%lu mensagens repetidas suprimidas)",
             operacao, endereco, esp_err_to_name(erro),
             static_cast<unsigned long>(suprimidos));
}
}  // namespace

esp_err_t gerenciador_i2c_iniciar() {
    if (barramento_inicializado()) return ESP_OK;
    const SemaphoreHandle_t mutex = obter_mutex_barramento();
    if (mutex == nullptr) return ESP_ERR_NO_MEM;
    if (xSemaphoreTakeRecursive(mutex, pdMS_TO_TICKS(configuracao::TEMPO_LIMITE_I2C_MS)) != pdTRUE)
        return ESP_ERR_TIMEOUT;
    if (barramento_inicializado()) {
        xSemaphoreGiveRecursive(mutex);
        return ESP_OK;
    }

    i2c_config_t parametros{};
    parametros.mode = I2C_MODE_MASTER;
    parametros.sda_io_num = configuracao::PINO_I2C_SDA;
    parametros.scl_io_num = configuracao::PINO_I2C_SCL;
    parametros.sda_pullup_en = GPIO_PULLUP_ENABLE;
    parametros.scl_pullup_en = GPIO_PULLUP_ENABLE;
    parametros.master.clk_speed = configuracao::FREQUENCIA_I2C_HZ;

    esp_err_t erro = i2c_param_config(configuracao::PORTA_I2C, &parametros);
    // As transferências usam buffers em RAM interna. A interrupção pode rodar com a cache suspensa.
    if (erro == ESP_OK) erro = i2c_driver_install(configuracao::PORTA_I2C, I2C_MODE_MASTER, 0, 0,
                                                ESP_INTR_FLAG_IRAM);
    if (erro != ESP_OK) {
        xSemaphoreGiveRecursive(mutex);
        ESP_LOGE(ETIQUETA, "Inicializacao falhou: %s", esp_err_to_name(erro));
        registrar_resultado(erro, 0, 0);
        return erro;
    }

    portENTER_CRITICAL(&trava_estatisticas);
    estatisticas.inicializado = true;
    portEXIT_CRITICAL(&trava_estatisticas);
    xSemaphoreGiveRecursive(mutex);
    ESP_LOGI(ETIQUETA, "I2C pronto: porta=%d SDA=%d SCL=%d frequencia=%lu Hz",
             configuracao::PORTA_I2C, configuracao::PINO_I2C_SDA,
             configuracao::PINO_I2C_SCL,
             static_cast<unsigned long>(configuracao::FREQUENCIA_I2C_HZ));
    return ESP_OK;
}

bool gerenciador_i2c_tentar_reservar_dac(TickType_t limite_espera) {
    if (!barramento_inicializado()) return false;
    if (reservar_barramento(configuracao::ENDERECO_MCP4725, limite_espera)) return true;
    portENTER_CRITICAL(&trava_estatisticas);
    const int64_t agora_us = esp_timer_get_time();
    estatisticas.adiamentos_dac++;
    estatisticas.ultimo_adiamento_dac = {
        agora_us, ocupado_desde_us == 0 ? 0 : agora_us - ocupado_desde_us, endereco_em_uso,
    };
    portEXIT_CRITICAL(&trava_estatisticas);
    return false;
}

void gerenciador_i2c_liberar_dac() {
    liberar_barramento();
}

esp_err_t gerenciador_i2c_sondar(uint8_t endereco, TickType_t tempo_limite) {
    if (endereco > 0x7F || endereco == 0) return ESP_ERR_INVALID_ARG;
    if (!barramento_inicializado()) {
        return ESP_ERR_INVALID_STATE;
    }
    const TickType_t inicio = xTaskGetTickCount();
    if (!reservar_barramento(endereco, tempo_limite)) {
        registrar_resultado(ESP_ERR_NOT_FINISHED, 0, 0);
        return ESP_ERR_NOT_FINISHED;
    }

    i2c_cmd_handle_t comandos = i2c_cmd_link_create();
    if (comandos == nullptr) {
        liberar_barramento();
        registrar_resultado(ESP_ERR_NO_MEM, 0, 0);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t erro = i2c_master_start(comandos);
    if (erro == ESP_OK) {
        erro = i2c_master_write_byte(
            comandos, static_cast<uint8_t>((endereco << 1) | I2C_MASTER_WRITE), true);
    }
    if (erro == ESP_OK) erro = i2c_master_stop(comandos);
    bool transferencia = false;
    if (erro == ESP_OK) {
        const TickType_t restante = prazo_transferencia(endereco, inicio, tempo_limite);
        transferencia = restante != 0;
        erro = restante == 0 ? ESP_ERR_NOT_FINISHED
            : i2c_master_cmd_begin(configuracao::PORTA_I2C, comandos, restante);
    }
    i2c_cmd_link_delete(comandos);
    liberar_barramento();

    if (erro == ESP_ERR_NOT_FINISHED && !transferencia)
        registrar_resultado(erro, 0, 0);
    else registrar_sondagem(erro, transferencia);
    return erro;
}

esp_err_t gerenciador_i2c_escrever(uint8_t endereco, const void* dados, size_t tamanho,
                                   TickType_t tempo_limite, TickType_t prazo_por_tentativa) {
    if (!argumentos_validos(endereco, dados, tamanho)) {
        ESP_LOGE(ETIQUETA, "Escrita rejeitada: argumento invalido");
        return ESP_ERR_INVALID_ARG;
    }
    if (!barramento_inicializado()) {
        ESP_LOGE(ETIQUETA, "Escrita solicitada antes da inicializacao");
        return ESP_ERR_INVALID_STATE;
    }
    const TickType_t inicio = xTaskGetTickCount();
    TickType_t restante = tempo_limite;
    ResultadoEscrita resultado;
    do {
        const TickType_t prazo = prazo_por_tentativa == 0 ? restante :
            std::min(restante, prazo_por_tentativa);
        resultado = tentar_escrever(endereco, dados, tamanho, prazo);
        if (prazo_por_tentativa == 0 ||
            (resultado.erro != ESP_ERR_TIMEOUT && resultado.erro != ESP_FAIL &&
             resultado.erro != ESP_ERR_NOT_FINISHED)) break;
        restante = tempo_restante(inicio, tempo_limite);
        // Cede um tick entre respostas sem ACK, que podem chegar imediatamente.
        if (resultado.erro == ESP_FAIL && restante != 0) {
            vTaskDelay(1);
            restante = tempo_restante(inicio, tempo_limite);
        }
    } while (restante != 0);
    // O diagnóstico de saúde contabiliza a operação inteira, após as tentativas.
    registrar_resultado(resultado.erro, resultado.erro == ESP_OK ? tamanho : 0, 0,
                        resultado.transferencia_iniciada);
    if (resultado.erro != ESP_OK && resultado.erro != ESP_ERR_NOT_FINISHED)
        registrar_falha_operacao("escrever", endereco, resultado.erro);
    return resultado.erro;
}

esp_err_t gerenciador_i2c_escrever_ler(uint8_t endereco, const void* comando,
                                       size_t tamanho_comando, void* resposta,
                                       size_t tamanho_resposta, TickType_t tempo_limite) {
    if (!argumentos_validos(endereco, comando, tamanho_comando) || resposta == nullptr ||
        tamanho_resposta == 0 || tamanho_resposta > INT_MAX) {
        ESP_LOGE(ETIQUETA, "Leitura rejeitada: argumento invalido");
        return ESP_ERR_INVALID_ARG;
    }
    if (!barramento_inicializado()) {
        ESP_LOGE(ETIQUETA, "Leitura solicitada antes da inicializacao");
        return ESP_ERR_INVALID_STATE;
    }
    const TickType_t inicio = xTaskGetTickCount();
    if (!reservar_barramento(endereco, tempo_limite)) {
        registrar_resultado(ESP_ERR_NOT_FINISHED, 0, 0);
        return ESP_ERR_NOT_FINISHED;
    }
    const TickType_t restante = prazo_transferencia(endereco, inicio, tempo_limite);
    const esp_err_t erro = restante == 0 ? ESP_ERR_NOT_FINISHED : i2c_master_write_read_device(
        configuracao::PORTA_I2C, endereco, static_cast<const uint8_t*>(comando),
        tamanho_comando, static_cast<uint8_t*>(resposta), tamanho_resposta, restante);
    liberar_barramento();
    registrar_resultado(erro, erro == ESP_OK ? tamanho_comando : 0,
                        erro == ESP_OK ? tamanho_resposta : 0, restante != 0);
    if (erro != ESP_OK && erro != ESP_ERR_NOT_FINISHED)
        registrar_falha_operacao("ler", endereco, erro);
    return erro;
}

EstatisticasI2c gerenciador_i2c_obter_estatisticas() {
    portENTER_CRITICAL(&trava_estatisticas);
    EstatisticasI2c copia = estatisticas;
    portEXIT_CRITICAL(&trava_estatisticas);
    return copia;
}
