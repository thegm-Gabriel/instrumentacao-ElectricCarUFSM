#pragma once

#include <cstddef>
#include <cstdint>

#include "esp_err.h"
#include "nucleo/dados_telemetria_veiculo.h"
#include "protocolo_comandos.h"

namespace registro_autonomia {
resposta_registro_autonomia_t consultar();
esp_err_t reservar_inicio(const solicitacao_registro_autonomia_t& pedido, uint32_t& id);
void cancelar_inicio(uint32_t id);
esp_err_t solicitar_parada();

// Operações de arquivo chamadas pela tarefa de registro com o mutex do SD.
void executar_inicio(uint8_t operacao, uint32_t id, bool cartao_disponivel);
void gravar(const DadosTelemetriaVeiculo& dados);
void verificar_prazo();
bool consolidando();
bool avancar_consolidacao();
void interromper();
bool consumir_falha_sd();
bool arquivo_aberto(const char* nome);
bool em_andamento();
void limpar_estado();
size_t tamanho_cabecalho();
}  // namespace registro_autonomia
