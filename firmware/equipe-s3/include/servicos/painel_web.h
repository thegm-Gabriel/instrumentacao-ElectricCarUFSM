// Declara a aplicação web unificada do módulo da equipe.
#pragma once

#include <stddef.h>

// HTML, CSS e JavaScript compartilhados por todas as áreas do painel. O
// transporte HTTP e a tradução do protocolo permanecem em servidor_web.c.
extern const char PAGINA_WEB[];
extern const char PAGINA_WEB_GZIP[];
extern const size_t PAGINA_WEB_GZIP_TAMANHO;
extern const char LOGO_WEB_PNG[];
extern const size_t LOGO_WEB_PNG_TAMANHO;
