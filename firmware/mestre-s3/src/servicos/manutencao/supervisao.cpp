// Detecta tarefas sem atividade e executa recuperações localizadas.
#include "nucleo/configuracao/tarefas.h"
#include "nucleo/configuracao/diagnostico.h"
#include "servicos/manutencao/supervisao.h"

#include <array>
#include <cstddef>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"

namespace {
constexpr char ETIQUETA[] = "supervisao";


struct RegistroModulo {
    EstadoModuloSupervisionado estado;
    AcaoRecuperacaoModulo acao = nullptr;
    uint32_t instante_ultimo_pulso_ms = 0;
    TaskHandle_t tarefa_monitorada = nullptr;
    bool recuperacao_pendente = false;
    uint32_t geracao = 0;
};

std::array<RegistroModulo, static_cast<size_t>(ModuloSupervisionado::Quantidade)> modulos{};
portMUX_TYPE trava = portMUX_INITIALIZER_UNLOCKED;
TaskHandle_t tarefa_supervisao = nullptr;
QueueHandle_t fila_recuperacao = nullptr;
TaskHandle_t tarefa_recuperacao = nullptr;

struct RecuperacaoPendente {
    ModuloSupervisionado modulo;
    AcaoRecuperacaoModulo acao;
    const char* nome;
    uint32_t geracao;
};

void recuperar(void*) {
    RecuperacaoPendente pendente{};
    while (true) {
        if (xQueueReceive(fila_recuperacao, &pendente, portMAX_DELAY) != pdTRUE) continue;
        auto& registro = modulos[static_cast<size_t>(pendente.modulo)];
        portENTER_CRITICAL(&trava);
        const bool vigente = registro.geracao == pendente.geracao &&
            registro.recuperacao_pendente;
        const bool executar = vigente && registro.estado.em_recuperacao;
        if (vigente && !executar) registro.recuperacao_pendente = false;
        portEXIT_CRITICAL(&trava);
        if (!executar) continue;
        const esp_err_t resultado = pendente.acao();
        portENTER_CRITICAL(&trava);
        if (registro.geracao == pendente.geracao) {
            registro.recuperacao_pendente = false;
            if (registro.estado.em_recuperacao) {
                registro.estado.ultimo_resultado = resultado;
                if (resultado != ESP_OK) {
                    registro.estado.em_recuperacao = false;
                    registro.estado.recuperacoes_com_falha++;
                }
            }
        }
        portEXIT_CRITICAL(&trava);
        ESP_LOGI(ETIQUETA, "Recuperação de %s: %s", pendente.nome,
                 esp_err_to_name(resultado));
    }
}

RegistroModulo* localizar(ModuloSupervisionado modulo) {
    const size_t indice = static_cast<size_t>(modulo);
    return indice < modulos.size() ? &modulos[indice] : nullptr;
}

void tarefa(void*) {
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(configuracao::INTERVALO_SUPERVISAO_MS));
        for (auto& registro : modulos) {
            AcaoRecuperacaoModulo acao = nullptr;
            const char* nome = nullptr;
            uint32_t geracao = 0;
            portENTER_CRITICAL(&trava);
            const uint32_t agora_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
            const uint32_t idade = agora_ms - registro.instante_ultimo_pulso_ms;
            registro.estado.idade_ultimo_pulso_ms = idade;
            if (registro.estado.registrado && registro.acao == nullptr) {
                const bool atrasado = registro.estado.tempo_limite_ms != 0 &&
                                      idade > registro.estado.tempo_limite_ms;
                const bool avisar = atrasado && !registro.estado.atrasado;
                registro.estado.atrasado = atrasado;
                if (avisar) registro.estado.falhas_detectadas++;
                const char* fase = registro.estado.fase;
                nome = registro.estado.nome;
                portEXIT_CRITICAL(&trava);
                if (avisar) ESP_LOGE(ETIQUETA, "%s sem progresso na fase %s", nome, fase);
                continue;
            }
            if (registro.recuperacao_pendente) {
                portEXIT_CRITICAL(&trava);
                continue;
            }
            if (registro.estado.registrado && registro.estado.em_recuperacao &&
                registro.estado.tempo_limite_ms != 0 &&
                idade > registro.estado.tempo_limite_ms) {
                registro.estado.em_recuperacao = false;
                registro.estado.recuperacoes_com_falha++;
                registro.estado.ultimo_resultado = ESP_ERR_TIMEOUT;
                registro.instante_ultimo_pulso_ms = agora_ms;
            } else if (registro.estado.registrado &&
                       !registro.estado.em_recuperacao &&
                       registro.estado.tempo_limite_ms != 0 &&
                       idade > registro.estado.tempo_limite_ms) {
                registro.estado.em_recuperacao = true;
                registro.estado.falhas_detectadas++;
                registro.instante_ultimo_pulso_ms = agora_ms;
                acao = registro.acao;
                nome = registro.estado.nome;
                geracao = registro.geracao;
                registro.recuperacao_pendente = acao != nullptr;
            }
            portEXIT_CRITICAL(&trava);
            if (acao == nullptr) continue;

            ESP_LOGE(ETIQUETA, "%s sem atividade; iniciando recuperação localizada", nome);
            const RecuperacaoPendente pendente{
                static_cast<ModuloSupervisionado>(&registro - modulos.data()), acao, nome, geracao};
            const esp_err_t resultado = xQueueSend(fila_recuperacao, &pendente, 0) == pdTRUE
                                           ? ESP_OK : ESP_ERR_NO_MEM;
            if (resultado != ESP_OK) {
                portENTER_CRITICAL(&trava);
                if (registro.geracao == geracao) {
                    registro.recuperacao_pendente = false;
                    if (registro.estado.em_recuperacao) {
                        registro.estado.ultimo_resultado = resultado;
                        registro.estado.em_recuperacao = false;
                        registro.estado.recuperacoes_com_falha++;
                    }
                }
                portEXIT_CRITICAL(&trava);
            }
            if (resultado == ESP_OK) {
                ESP_LOGI(ETIQUETA,
                         "Recuperação de %s enfileirada; aguardando novo pulso",
                         nome);
            } else {
                ESP_LOGE(ETIQUETA, "Falha ao recuperar %s: %s", nome,
                         esp_err_to_name(resultado));
            }
        }
    }
}
}  // namespace

void servico_supervisao_informar_atividade(ModuloSupervisionado modulo,
    const char* nome, const char* fase, uint32_t limite_ms) {
    auto* registro = localizar(modulo);
    if (registro == nullptr || nome == nullptr || fase == nullptr) return;
    portENTER_CRITICAL(&trava);
    registro->estado.registrado = true;
    registro->estado.nome = nome;
    registro->estado.fase = fase;
    registro->estado.tempo_limite_ms = limite_ms;
    registro->estado.atrasado = false;
    registro->estado.idade_ultimo_pulso_ms = 0;
    registro->instante_ultimo_pulso_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    portEXIT_CRITICAL(&trava);
}

void servico_supervisao_atualizar_pilha(ModuloSupervisionado modulo, uint32_t bytes) {
    auto* registro = localizar(modulo);
    if (registro == nullptr) return;
    portENTER_CRITICAL(&trava);
    registro->estado.bytes_pilha_livres = bytes;
    portEXIT_CRITICAL(&trava);
}

esp_err_t servico_supervisao_iniciar() {
    if (tarefa_supervisao != nullptr) return ESP_OK;
    fila_recuperacao = xQueueCreate(modulos.size(), sizeof(RecuperacaoPendente));
    if (fila_recuperacao == nullptr) return ESP_ERR_NO_MEM;
    if (configuracao::criar_tarefa(recuperar, "recuperacao", nullptr,
                                  &tarefa_recuperacao) != pdPASS) {
        vQueueDelete(fila_recuperacao);
        fila_recuperacao = nullptr;
        return ESP_ERR_NO_MEM;
    }
    if (configuracao::criar_tarefa(tarefa, "supervisao", nullptr, &tarefa_supervisao) != pdPASS) {
        vTaskDelete(tarefa_recuperacao);
        tarefa_recuperacao = nullptr;
        vQueueDelete(fila_recuperacao);
        fila_recuperacao = nullptr;
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(ETIQUETA, "Supervisão localizada iniciada");
    return ESP_OK;
}

esp_err_t servico_supervisao_registrar(ModuloSupervisionado modulo, const char* nome,
                                       uint32_t tempo_limite_ms,
                                       AcaoRecuperacaoModulo acao_recuperacao) {
    RegistroModulo* registro = localizar(modulo);
    if (registro == nullptr || nome == nullptr || tempo_limite_ms < 1000 ||
        acao_recuperacao == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&trava);
    registro->estado = {};
    registro->estado.registrado = true;
    registro->estado.nome = nome;
    registro->estado.tempo_limite_ms = tempo_limite_ms;
    registro->acao = acao_recuperacao;
    registro->tarefa_monitorada = nullptr;
    registro->recuperacao_pendente = false;
    ++registro->geracao;
    registro->instante_ultimo_pulso_ms =
        static_cast<uint32_t>(esp_timer_get_time() / 1000);
    portEXIT_CRITICAL(&trava);
    return ESP_OK;
}

esp_err_t servico_supervisao_desregistrar(ModuloSupervisionado modulo) {
    RegistroModulo* registro = localizar(modulo);
    if (registro == nullptr) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&trava);
    const uint32_t geracao = registro->geracao + 1u;
    *registro = {};
    registro->geracao = geracao;
    portEXIT_CRITICAL(&trava);
    return ESP_OK;
}

esp_err_t servico_supervisao_alimentar(ModuloSupervisionado modulo) {
    RegistroModulo* registro = localizar(modulo);
    if (registro == nullptr) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&trava);
    const bool registrado = registro->estado.registrado;
    if (registrado) {
        registro->instante_ultimo_pulso_ms =
            static_cast<uint32_t>(esp_timer_get_time() / 1000);
        registro->estado.idade_ultimo_pulso_ms = 0;
        if (registro->estado.em_recuperacao) {
            registro->estado.em_recuperacao = false;
            registro->estado.recuperacoes_ok++;
        }
        registro->estado.ultimo_resultado = ESP_OK;
    }
    portEXIT_CRITICAL(&trava);
    return registrado ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t servico_supervisao_associar_tarefa(ModuloSupervisionado modulo,
                                             TaskHandle_t tarefa) {
    RegistroModulo* registro = localizar(modulo);
    if (registro == nullptr || tarefa == nullptr) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&trava);
    const bool registrado = registro->estado.registrado;
    if (registrado) {
        registro->tarefa_monitorada = tarefa;
        registro->estado.bytes_pilha_livres = 0;
    }
    portEXIT_CRITICAL(&trava);
    return registrado ? ESP_OK : ESP_ERR_INVALID_STATE;
}

EstadoModuloSupervisionado servico_supervisao_obter_estado(
    ModuloSupervisionado modulo) {
    EstadoModuloSupervisionado copia{};
    RegistroModulo* registro = localizar(modulo);
    if (registro == nullptr) return copia;
    portENTER_CRITICAL(&trava);
    const uint32_t agora_ms = static_cast<uint32_t>(esp_timer_get_time() / 1000);
    copia = registro->estado;
    copia.idade_ultimo_pulso_ms = agora_ms - registro->instante_ultimo_pulso_ms;
    portEXIT_CRITICAL(&trava);
    return copia;
}
