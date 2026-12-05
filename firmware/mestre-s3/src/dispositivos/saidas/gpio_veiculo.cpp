#include "dispositivos/saidas/gpio_veiculo.h"
#include "dispositivos/saidas/mcp4725.h"

#include <atomic>

#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nucleo/configuracao/placa.h"
#include "nucleo/configuracao/tracao.h"
#include "servicos/historico/registro_sd.h"

namespace {
constexpr char ETIQUETA[] = "gpio_veiculo";
SemaphoreHandle_t mutex_saidas = nullptr;
bool bloqueio_ota = false;
bool bloqueio_falha = false;
bool reversao_permitida = configuracao::PERMITIR_REVERSAO_PADRAO;
uint32_t revisao_permissao_reversao = 0;
uint32_t revisao_minima_atuacao = 0;
std::atomic_bool rele_ligado{false};
std::atomic<uint32_t> ultimo_corte{0};
uint8_t ultima_marcha = FAIXA_MARCHA_INDEFINIDA;
uint8_t ultima_reversao = 0;
int64_t liberar_rele_em_us = 0;
constexpr int64_t TEMPO_ACOMODACAO_US = 100000;
constexpr uint32_t PRAZO_TESTE_RELE_MS = 350;
constexpr uint32_t PRAZO_TESTE_DAC_MS = 1200;
constexpr uint16_t TENSAO_TESTE_DAC_MV = 1000;
esp_timer_handle_t temporizador_teste_rele = nullptr;
bool teste_bancada_ativo = false;
bool teste_dac_ativo = false;
bool parada_bancada = false;

void encerrar_pulso_rele(void*) {
    (void)gpio_set_level(configuracao::PINO_RELE_HABILITADOR, 0);
}

esp_err_t abrir_rele(uint8_t causas) {
    const esp_err_t erro_rele = gpio_set_level(configuracao::PINO_RELE_HABILITADOR, 0);
    if (erro_rele != ESP_OK) return erro_rele;
    if (rele_ligado.exchange(false, std::memory_order_relaxed)) {
        liberar_rele_em_us = esp_timer_get_time() + TEMPO_ACOMODACAO_US;
        const uint32_t numero = (ultimo_corte.load(std::memory_order_relaxed) >> 8) + 1u;
        ultimo_corte.store((numero << 8) | causas, std::memory_order_relaxed);
        servico_registro_sd_evento(EventoLogMestre::ReleCorte, causas, numero);
        ESP_LOGW(ETIQUETA, "Relé de tração desligado: %s (causas=0x%02x)",
                 saidas_veiculo_descrever_corte(causas), static_cast<unsigned>(causas));
    }
    return ESP_OK;
}

esp_err_t desligar(uint8_t causas) {
    const esp_err_t erro_rele = abrir_rele(causas);
    esp_err_t erro_dac = ESP_OK;
    if (configuracao::MODO_TESTE_SAIDAS_BANCADA && teste_dac_ativo) {
        erro_dac = mcp4725_definir_milivolts(0);
        if (erro_dac != ESP_OK) erro_dac = mcp4725_iniciar();
        if (erro_dac == ESP_OK) teste_dac_ativo = false;
        else bloqueio_falha = true;
    }
    if (erro_rele != ESP_OK) return erro_rele;
    ultima_marcha = FAIXA_MARCHA_INDEFINIDA;
    ultima_reversao = 0;
    const esp_err_t erro_a = gpio_set_level(configuracao::PINO_MARCHA_A, 0);
    const esp_err_t erro_b = gpio_set_level(configuracao::PINO_MARCHA_B, 0);
    const esp_err_t erro_re = gpio_set_level(configuracao::PINO_REVERSAO, 0);
    if (erro_a != ESP_OK) return erro_a;
    if (erro_b != ESP_OK) return erro_b;
    if (erro_dac != ESP_OK) return erro_dac;
    return erro_re;
}
}

uint32_t saidas_veiculo_ultimo_corte() {
    return ultimo_corte.load(std::memory_order_relaxed);
}

bool saidas_veiculo_rele_ligado() {
    return rele_ligado.load(std::memory_order_relaxed);
}

const char* saidas_veiculo_descrever_corte(uint8_t causas) {
    switch (causas) {
        case RELE_CORTE_PEDAL: return "pedal/ADC indisponível";
        case RELE_CORTE_MPU: return "MPU6050 inválido";
        case RELE_CORTE_ODOMETRO: return "odômetro inválido ou encoders incoerentes";
        case RELE_CORTE_PARADA: return "parada de emergência";
        case RELE_CORTE_OTA: return "instalação ou validação OTA";
        case RELE_CORTE_DAC: return "falha no MCP4725";
        case RELE_CORTE_DAC_ADIADO: return "referência do DAC não atualizada por ocupação do I2C";
        case RELE_CORTE_SAIDAS: return "falha nas saídas de tração";
        case RELE_CORTE_INTERTRAVAMENTO: return "intertravamento do controle";
        default: return "falhas simultâneas de sensores";
    }
}

esp_err_t saidas_veiculo_iniciar() {
    if (!configuracao::HABILITAR_SAIDAS_VEICULO) return ESP_OK;
    if (mutex_saidas != nullptr) return ESP_OK;
    const gpio_num_t pinos[] = {configuracao::PINO_RELE_HABILITADOR,
        configuracao::PINO_MARCHA_A, configuracao::PINO_MARCHA_B,
        configuracao::PINO_REVERSAO};
    uint64_t mascara = 0;
    for (const auto pino : pinos) {
        if (!GPIO_IS_VALID_OUTPUT_GPIO(pino) || (mascara & (1ULL << pino)))
            return ESP_ERR_INVALID_ARG;
        if (configuracao::HABILITAR_LEITURA_CHAVE_MARCHA &&
            (pino == configuracao::PINO_CHAVE_MARCHA_L || pino == configuracao::PINO_CHAVE_MARCHA_H ||
             pino == configuracao::PINO_CHAVE_REVERSAO))
            return ESP_ERR_INVALID_ARG;
        mascara |= 1ULL << pino;
    }
    // Os níveis baixos são preparados antes de tornar os GPIOs saídas.
    for (const auto pino : pinos) {
        const esp_err_t erro = gpio_set_level(pino, 0);
        if (erro != ESP_OK) return erro;
    }
    gpio_config_t config{};
    config.pin_bit_mask = mascara;
    config.mode = GPIO_MODE_OUTPUT;
    config.pull_up_en = GPIO_PULLUP_DISABLE;
    config.pull_down_en = GPIO_PULLDOWN_DISABLE; // Pull-down físico externo.
    config.intr_type = GPIO_INTR_DISABLE;
    const esp_err_t erro = gpio_config(&config);
    if (erro != ESP_OK) return erro;
    if (configuracao::MODO_TESTE_SAIDAS_BANCADA && temporizador_teste_rele == nullptr) {
        esp_timer_create_args_t temporizador{};
        temporizador.callback = encerrar_pulso_rele;
        temporizador.name = "teste_rele";
        const esp_err_t erro_timer = esp_timer_create(&temporizador, &temporizador_teste_rele);
        if (erro_timer != ESP_OK) return erro_timer;
        ESP_LOGW(ETIQUETA, "Firmware de bancada: atuação normal da tração desabilitada");
    }
    mutex_saidas = xSemaphoreCreateMutex();
    return mutex_saidas != nullptr ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t saidas_veiculo_aplicar(const estado_controle_remoto_t& estado,
                                bool aguardando_seletor, bool dac_pronto_para_fechar,
                                bool confirmando_falha_sensor,
                                uint8_t causas_sensor, EstadoSaidasVeiculo& saida) {
    saida = {};
    if (!configuracao::HABILITAR_SAIDAS_VEICULO || configuracao::MODO_TESTE_SAIDAS_BANCADA)
        return ESP_OK;
    if (mutex_saidas == nullptr) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(mutex_saidas, portMAX_DELAY);
    if (static_cast<int32_t>(estado.revisao - revisao_permissao_reversao) < 0 ||
        static_cast<int32_t>(estado.revisao - revisao_minima_atuacao) < 0) {
        xSemaphoreGive(mutex_saidas);
        return ESP_OK;
    }
    const auto marcha = saidas_veiculo_marcha(estado.faixa_marcha_solicitada);
    const bool protecoes_ok = !bloqueio_ota && !bloqueio_falha &&
        estado.atuacao_habilitada && estado.partida_concluida &&
        !estado.ota_em_andamento && !estado.parada_solicitada &&
        !estado.armamento_inicial_pendente &&
        estado.dac_disponivel &&
        (!estado.reversao_acionar_solicitado ||
         (estado.reversao_permitida && reversao_permitida)) &&
        configuracao::HABILITAR_SAIDA_ACELERADOR_DAC && marcha.valida;
    const bool habilitar = protecoes_ok && !estado.corte_por_rele_solicitado && estado.bloqueios == 0;
    // Durante a confirmação, conserva um relé já ligado sem liberar o DAC.
    const bool manter_durante_falha = protecoes_ok && rele_ligado && confirmando_falha_sensor &&
        (estado.bloqueios & ~(CONTROLE_BLOQUEIO_SEM_SENSORES | CONTROLE_BLOQUEIO_PEDAL_INDISPONIVEL |
                             CONTROLE_BLOQUEIO_SEM_LIMITES)) == 0;
    const bool manter_sem_limites = protecoes_ok && rele_ligado &&
        !estado.corte_por_rele_solicitado && estado.bloqueios == CONTROLE_BLOQUEIO_SEM_LIMITES;
    const bool mudou = !rele_ligado ||
        ultima_marcha != estado.faixa_marcha_solicitada ||
        ultima_reversao != estado.reversao_acionar_solicitado;
    const uint8_t causa_corte = (estado.ota_em_andamento || bloqueio_ota) ? RELE_CORTE_OTA :
        estado.parada_solicitada ? RELE_CORTE_PARADA :
        bloqueio_falha ? RELE_CORTE_SAIDAS : !estado.dac_disponivel ? RELE_CORTE_DAC :
        causas_sensor != 0 ? causas_sensor : RELE_CORTE_INTERTRAVAMENTO;
    esp_err_t erro = habilitar || manter_durante_falha || manter_sem_limites
        ? ESP_OK : desligar(causa_corte);
    bool saidas_comutadas = false;
    // Confirma repouso antes de trocar os modos e zero antes de energizar o relé.
    const bool dac_em_repouso = rele_ligado
        ? estado.tensao_dac_mv == estado.tensao_minima_saida_mv
        : dac_pronto_para_fechar && estado.dac_zero_confirmado;
    if (habilitar && !aguardando_seletor && mudou && dac_em_repouso &&
        (rele_ligado || estado.acelerador_lido_decimos_percentual == 0) &&
        esp_timer_get_time() >= liberar_rele_em_us) {
        const auto pino_inativo = marcha.modo_a ? configuracao::PINO_MARCHA_B : configuracao::PINO_MARCHA_A;
        const auto pino_modo = marcha.modo_a ? configuracao::PINO_MARCHA_A : configuracao::PINO_MARCHA_B;
        erro = gpio_set_level(pino_inativo, 0);
        if (erro == ESP_OK) erro = gpio_set_level(pino_modo, marcha.modo_a || marcha.modo_b);
        if (erro == ESP_OK) erro = gpio_set_level(configuracao::PINO_REVERSAO,
                             estado.reversao_acionar_solicitado);
        if (erro == ESP_OK && !rele_ligado) erro = gpio_set_level(
            configuracao::PINO_RELE_HABILITADOR, 1);
        if (erro != ESP_OK) (void)desligar(RELE_CORTE_SAIDAS);
        else {
            saidas_comutadas = true;
            if (!rele_ligado.exchange(true, std::memory_order_relaxed))
                servico_registro_sd_evento(EventoLogMestre::ReleLiberado,
                    estado.faixa_marcha_solicitada, estado.reversao_acionar_solicitado);
            ultima_marcha = estado.faixa_marcha_solicitada;
            ultima_reversao = estado.reversao_acionar_solicitado;
        }
    }
    saida.rele_energizado = erro == ESP_OK && rele_ligado;
    saida.reversao = saida.rele_energizado && ultima_reversao != 0;
    // Deixa um ciclo com o DAC em repouso após a comutação física.
    saida.dac_liberado = habilitar && saida.rele_energizado && !aguardando_seletor && !mudou;
    xSemaphoreGive(mutex_saidas);
    if (saidas_comutadas) {
        ESP_LOGI(ETIQUETA, "Tração habilitada: marcha=%u, ré comandada no GPIO%d=%u",
                 static_cast<unsigned>(estado.faixa_marcha_solicitada),
                 static_cast<int>(configuracao::PINO_REVERSAO),
                 static_cast<unsigned>(estado.reversao_acionar_solicitado));
    }
    return erro;
}

esp_err_t saidas_veiculo_cortar_por_parada(uint32_t revisao, uint8_t causa) {
    if (!configuracao::HABILITAR_SAIDAS_VEICULO) return ESP_OK;
    if (mutex_saidas == nullptr) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(mutex_saidas, portMAX_DELAY);
    if (configuracao::MODO_TESTE_SAIDAS_BANCADA && causa == RELE_CORTE_PARADA)
        parada_bancada = true;
    if (static_cast<int32_t>(revisao - revisao_minima_atuacao) >= 0)
        revisao_minima_atuacao = revisao;
    const esp_err_t erro = desligar(causa);
    xSemaphoreGive(mutex_saidas);
    return erro;
}

esp_err_t saidas_veiculo_definir_permissao_reversao(bool permitir,
                                                  bool parar, uint32_t revisao) {
    if (!configuracao::HABILITAR_SAIDAS_VEICULO) return ESP_OK;
    if (mutex_saidas == nullptr) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(mutex_saidas, portMAX_DELAY);
    esp_err_t erro = ESP_OK;
    if (static_cast<int32_t>(revisao - revisao_permissao_reversao) >= 0) {
        // Impede aplicar um retrato do controle que antecede a troca de permissão.
        revisao_permissao_reversao = revisao;
        reversao_permitida = permitir;
        if (!permitir && (parar || ultima_reversao)) erro = desligar(RELE_CORTE_INTERTRAVAMENTO);
    }
    xSemaphoreGive(mutex_saidas);
    return erro;
}

esp_err_t saidas_veiculo_bloquear_ota() {
    if (!configuracao::HABILITAR_SAIDAS_VEICULO) return ESP_OK;
    if (mutex_saidas == nullptr) return ESP_ERR_INVALID_STATE;
    xSemaphoreTake(mutex_saidas, portMAX_DELAY);
    bloqueio_ota = true;
    const esp_err_t erro = desligar(RELE_CORTE_OTA);
    xSemaphoreGive(mutex_saidas);
    return erro;
}

void saidas_veiculo_encerrar_ota() {
    if (!configuracao::HABILITAR_SAIDAS_VEICULO || mutex_saidas == nullptr)
        return;
    xSemaphoreTake(mutex_saidas, portMAX_DELAY);
    bloqueio_ota = false;
    xSemaphoreGive(mutex_saidas);
}

void saidas_veiculo_bloquear_falha() {
    if (!configuracao::HABILITAR_SAIDAS_VEICULO || mutex_saidas == nullptr)
        return;
    xSemaphoreTake(mutex_saidas, portMAX_DELAY);
    bloqueio_falha = true;
    (void)desligar(RELE_CORTE_SAIDAS);
    xSemaphoreGive(mutex_saidas);
}

esp_err_t saidas_veiculo_testar_bancada(bool testar_rele) {
    if (!configuracao::MODO_TESTE_SAIDAS_BANCADA) return ESP_ERR_NOT_SUPPORTED;
    if (mutex_saidas == nullptr || temporizador_teste_rele == nullptr)
        return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(mutex_saidas, pdMS_TO_TICKS(100)) != pdTRUE) return ESP_ERR_TIMEOUT;
    if (teste_bancada_ativo || bloqueio_ota || bloqueio_falha || parada_bancada) {
        xSemaphoreGive(mutex_saidas);
        return ESP_ERR_INVALID_STATE;
    }

    teste_bancada_ativo = true;
    esp_err_t erro = desligar(RELE_CORTE_INTERTRAVAMENTO);
    if (erro == ESP_OK) erro = mcp4725_iniciar();
    if (erro == ESP_OK && testar_rele) {
        erro = gpio_set_level(configuracao::PINO_RELE_HABILITADOR, 1);
        rele_ligado = erro == ESP_OK;
        if (erro == ESP_OK)
            erro = esp_timer_start_once(temporizador_teste_rele, PRAZO_TESTE_RELE_MS * 1000ULL);
    } else if (erro == ESP_OK) {
        // O relé permanece aberto. Se a escrita falhar, tente zerar o DAC mesmo assim.
        teste_dac_ativo = true;
        erro = mcp4725_definir_milivolts(TENSAO_TESTE_DAC_MV);
    }
    xSemaphoreGive(mutex_saidas);
    if (erro == ESP_OK) {
        ESP_LOGI(ETIQUETA, "Bancada: %s", testar_rele ? "pulso do relé acionado"
                                                    : "DAC comandado a 1000 mV");
        vTaskDelay(pdMS_TO_TICKS(testar_rele ? PRAZO_TESTE_RELE_MS : PRAZO_TESTE_DAC_MS));
    }
    xSemaphoreTake(mutex_saidas, portMAX_DELAY);
    if (testar_rele) (void)esp_timer_stop(temporizador_teste_rele);
    const esp_err_t erro_desligar = desligar(RELE_CORTE_INTERTRAVAMENTO);
    if (erro_desligar != ESP_OK) bloqueio_falha = true;
    if (erro == ESP_OK && (bloqueio_ota || bloqueio_falha || parada_bancada))
        erro = ESP_ERR_INVALID_STATE;
    teste_bancada_ativo = false;
    xSemaphoreGive(mutex_saidas);
    return erro_desligar != ESP_OK ? erro_desligar : erro;
}
