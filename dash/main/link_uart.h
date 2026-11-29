/*
 * UART link to core on the dash (ADR 0004, 0006): UART1, GPIO33 RX, GPIO31 TX,
 * 115200 baud. A task feeds received bytes into link.c and calls link_poll()
 * every 5 ms; all link calls are made under the lock passed in.
 */
#ifndef LINK_UART_H
#define LINK_UART_H

#include "esp_err.h"

/* lock/unlock: the lock shared with the GUI task and the HTTP server */
esp_err_t link_uart_start(void (*lock)(void), void (*unlock)(void));

#endif /* LINK_UART_H */
