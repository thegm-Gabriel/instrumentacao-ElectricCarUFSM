// Centraliza os limites e parâmetros comuns do enlace UART.
#pragma once

/*
 * Camada física comum aos três firmwares.
 *
 * A taxa é compartilhada pelo Mestre e pelos dois satélites.
 * A 500 kbaud, um quadro OTA de 4224 bytes em 8N1 ocupa até 85 ms no fio.
 */
#define ENLACE_UART_BAUD_RATE 500000
