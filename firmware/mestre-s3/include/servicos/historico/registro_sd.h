// Registra telemetria no SD a 10 Hz e exporta uma amostra por segundo ao Google.
#pragma once

#include <cstdint>
#include <cstddef>

#include "nucleo/dados_telemetria_veiculo.h"
#include "esp_err.h"
#include "protocolo_comandos.h"

struct EstadoRegistroTelemetria {
    bool iniciado = false;
    bool cartao_disponivel = false;
    bool sincronizacao_em_andamento = false;
    bool aguardando_confirmacao_upload = false;
    uint32_t amostras_gravadas = 0;
    uint32_t amostras_descartadas = 0;
    uint32_t arquivos_pendentes = 0;
    uint32_t arquivos_enviados = 0;
    uint32_t arquivos_upload_total = 0;
    uint32_t arquivos_upload_concluidos = 0;
    uint32_t arquivo_atual_bytes_enviados = 0;
    uint32_t arquivo_atual_bytes_total = 0;
    uint32_t velocidade_upload_bytes_s = 0;
    uint32_t tempo_restante_upload_s = 0;
    uint32_t sincronizacoes_iniciadas = 0;
    uint32_t sincronizacoes_finalizadas = 0;
    uint32_t arquivos_ultima_sincronizacao = 0;
    uint32_t bytes_ultima_sincronizacao = 0;
    uint32_t duracao_ultima_sincronizacao_ms = 0;
    uint32_t fim_ultima_sincronizacao_ms = 0;
    char arquivo_em_upload[96] = {};
    esp_err_t ultimo_resultado_sincronizacao = ESP_OK;
    esp_err_t ultimo_erro = ESP_OK;
    int ultimo_erro_log = 0;
};

esp_err_t servico_registro_telemetria_iniciar();
// Enfileira a amostra do ciclo de registro local. A tarefa do SD cuida da montagem.
void servico_registro_telemetria_processar_amostra(
    const DadosTelemetriaVeiculo& dados);
esp_err_t servico_registro_telemetria_solicitar_sincronizacao();
EstadoRegistroTelemetria servico_registro_telemetria_obter_estado();

enum class EventoLogMestre : uint8_t {
    Sistema, PedidoParada, ResultadoParada, PedidoRearme, ResultadoRearme,
    ArmamentoAutomatico, ArmamentoExpirado, ReleCorte, ReleLiberado,
    DacFalha, DacCortePorEspera, AjusteControle, AjusteCalibracao, Configuracao
};

// Recebe eventos em RAM, sem alocar, acessar o SD ou esperar pela fila do gravador.
void servico_registro_sd_evento(EventoLogMestre tipo, int32_t codigo = 0,
                               int32_t valor = 0, esp_err_t resultado = ESP_OK);
esp_err_t servico_registro_sd_controlar_autonomia(const solicitacao_registro_autonomia_t& pedido);
esp_err_t servico_registro_sd_limpar(bool iniciar, resposta_limpeza_sd_t& resposta);
esp_err_t servico_registro_sd_listar_arquivos(uint8_t tipo, uint32_t indice,
                                             const char* busca, resposta_catalogo_arquivo_sd_t& catalogo,
                                             uint8_t ordem = ARQUIVOS_SD_ORDEM_CARTAO);
esp_err_t servico_registro_sd_ler_arquivo(uint8_t tipo, const char* nome, uint32_t posicao,
                                         uint8_t* dados, size_t capacidade, size_t& lidos,
                                         uint32_t& tamanho);
