#pragma once

#include <algorithm>
#include <cmath>

namespace calculos_veiculo {
constexpr double SEGUNDOS_POR_HORA = 3600.0;
constexpr float GRAVIDADE_PADRAO_MS2 = 9.80665f;

constexpr double integrar_trapezio(double anterior, double atual, double segundos) {
    return (anterior + atual) * 0.5 * segundos;
}

constexpr float potencia_w(float tensao_v, float corrente_a) {
    return tensao_v * corrente_a;
}

constexpr double consumo_wh_km(double energia_wh, double distancia_km) {
    return distancia_km > 0.0 ? energia_wh / distancia_km : NAN;
}

inline float carga_por_tensao(float tensao_mv, float vazio_mv, float cheio_mv) {
    if (!(tensao_mv > 0.0f && tensao_mv <= 65535.0f && cheio_mv > vazio_mv)) return NAN;
    return std::clamp((tensao_mv - vazio_mv) * 100.0f / (cheio_mv - vazio_mv), 0.0f, 100.0f);
}

constexpr float alcance_com_carga(float carga_percentual, float alcance_total_km) {
    return alcance_total_km * (carga_percentual / 100.0f);
}

constexpr float autonomia_km(float carga_percentual, float capacidade_wh, float consumo_wh_por_km) {
    if (!(carga_percentual >= 0.0f && carga_percentual <= 100.0f &&
          capacidade_wh > 0.0f && consumo_wh_por_km > 0.0f)) return NAN;
    return alcance_com_carga(carga_percentual, capacidade_wh / consumo_wh_por_km);
}
}
