#pragma once

#include <ctime>
#include <cstddef>

// Retorna zero enquanto o relógio civil estiver sem UTC válida.
std::time_t relogio_utc_obter();
void relogio_configurar_brasilia();
bool relogio_formatar_brasilia(std::time_t instante, char* texto, std::size_t capacidade);

// Aceita Date de uma resposta HTTPS autenticada para o acerto inicial.
void relogio_http_processar_cabecalho(const char* chave, const char* valor);
