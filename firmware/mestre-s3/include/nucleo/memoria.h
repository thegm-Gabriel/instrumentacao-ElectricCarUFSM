#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

namespace memoria {

inline void* alocar_dados(size_t quantidade, size_t tamanho) {
    return heap_caps_calloc_prefer(quantidade, tamanho, 2,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

// Filas de aplicação acessadas por tarefas. O controle do FreeRTOS fica na RAM interna.
inline QueueHandle_t criar_fila_dados(UBaseType_t quantidade, UBaseType_t tamanho) {
    auto* dados = static_cast<uint8_t*>(heap_caps_malloc(
        static_cast<size_t>(quantidade) * tamanho, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (dados == nullptr) return xQueueCreate(quantidade, tamanho);
    auto* controle = static_cast<StaticQueue_t*>(heap_caps_malloc(
        sizeof(StaticQueue_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (controle != nullptr) {
        const auto fila = xQueueCreateStatic(quantidade, tamanho, dados, controle);
        if (fila != nullptr) return fila;
    }
    heap_caps_free(controle);
    heap_caps_free(dados);
    return xQueueCreate(quantidade, tamanho);
}

inline void excluir_fila_dados(QueueHandle_t fila) {
    uint8_t* dados = nullptr;
    StaticQueue_t* controle = nullptr;
    const bool alocacao_separada = xQueueGetStaticBuffers(fila, &dados, &controle) == pdTRUE;
    vQueueDelete(fila);
    if (alocacao_separada) {
        heap_caps_free(controle);
        heap_caps_free(dados);
    }
}
}  // namespace memoria
