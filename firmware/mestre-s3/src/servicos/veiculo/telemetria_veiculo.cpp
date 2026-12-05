#include "servicos/veiculo/telemetria_veiculo.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "nucleo/configuracao/bateria.h"
#include "nucleo/configuracao/historico.h"
#include "nucleo/calculos_veiculo.h"
#include "servicos/veiculo/aquisicao.h"
#include "servicos/veiculo/simulador.h"

namespace telemetria_veiculo {
namespace {
DadosTelemetriaVeiculo ultima_amostra{};
portMUX_TYPE trava_amostra = portMUX_INITIALIZER_UNLOCKED;

struct ConsumoPercurso {
    int64_t instante_us = 0;
    float percurso_km = 0.0f;
    float potencia_w = 0.0f;
    double energia_wh = 0.0;
    double distancia_km = 0.0;
    bool simulado = false;
} consumo;

void atualizar_consumo(DadosTelemetriaVeiculo& amostra) {
    if (amostra.simulado != consumo.simulado || amostra.percurso_km < consumo.percurso_km) {
        consumo = {};
        consumo.simulado = amostra.simulado;
    }
    const bool dados_validos = amostra.simulado || (amostra.eletrica_valida && amostra.velocidade_valida);
    const int64_t instante = amostra.simulado ? amostra.instante_amostra_us : amostra.instante_eletrica_us;
    if (!dados_validos || instante <= 0) {
        consumo.instante_us = 0;
        return;
    }
    if (instante != consumo.instante_us) {
        const int64_t delta_us = instante - consumo.instante_us;
        if (consumo.instante_us > 0 && delta_us > 0 &&
            delta_us <= configuracao::PRAZO_SENSORES_ELETRICOS_MS * 1000LL) {
            consumo.energia_wh += calculos_veiculo::integrar_trapezio(
                consumo.potencia_w, amostra.potencia_w,
                delta_us / 1000000.0) / calculos_veiculo::SEGUNDOS_POR_HORA;
            consumo.distancia_km += amostra.percurso_km - consumo.percurso_km;
        }
        consumo.instante_us = instante;
        consumo.percurso_km = amostra.percurso_km;
        consumo.potencia_w = amostra.potencia_w;
    }
    if (consumo.distancia_km >= 0.1) {
        amostra.consumo_medio_wh_km = calculos_veiculo::consumo_wh_km(consumo.energia_wh, consumo.distancia_km);
        amostra.consumo_medio_valido = std::isfinite(amostra.consumo_medio_wh_km);
    }
}
}

esp_err_t iniciar() {
    return servico_simulador_telemetria_iniciar();
}

DadosTelemetriaVeiculo atualizar() {
    DadosTelemetriaVeiculo amostra{};
    if (!servico_simulador_telemetria_esta_ativo() ||
        servico_simulador_telemetria_gerar(&amostra) != ESP_OK) {
        amostra = servico_aquisicao_obter_amostra_real();
    }
    atualizar_consumo(amostra);
    portENTER_CRITICAL(&trava_amostra);
    ultima_amostra = amostra;
    portEXIT_CRITICAL(&trava_amostra);
    return amostra;
}

bool obter_ultima(DadosTelemetriaVeiculo& dados) {
    portENTER_CRITICAL(&trava_amostra);
    dados = ultima_amostra;
    portEXIT_CRITICAL(&trava_amostra);
    const bool recente = dados.instante_amostra_us > 0 &&
        esp_timer_get_time() - dados.instante_amostra_us <=
            3 * configuracao::INTERVALO_REGISTRO_TELEMETRIA_MS * 1000LL;
    if (!recente) dados = {};
    return recente;
}
}
