#pragma once

#include "esp_err.h"
#include "nucleo/dados_telemetria_veiculo.h"

namespace telemetria_veiculo {
esp_err_t iniciar();
// O agendador chama uma vez por ciclo e distribui o mesmo retrato aos destinos.
DadosTelemetriaVeiculo atualizar();
bool obter_ultima(DadosTelemetriaVeiculo& dados);
}
