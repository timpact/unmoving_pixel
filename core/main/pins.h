/*
 * Pins of core on the ESP32-S3 (N16R8), ADR 0006 and ADR 0020.
 * Not usable: GPIO35–37 (in-package PSRAM), GPIO19/20 (USB), GPIO0/3/45/46 (strapping).
 * Inputs are not 5 V tolerant: the open-collector encoder needs pull-ups to 3.3 V.
 */
#ifndef CORE_PINS_H
#define CORE_PINS_H

#define PIN_ENCODER_A   4
#define PIN_ENCODER_B   5
#define ENCODER_REVERSE 1      /* 1: swap the counting direction (forward must count up) */

#define PIN_UART_TX     17     /* UART1 → dash GPIO33 */
#define PIN_UART_RX     18     /* UART1 ← dash GPIO31 */

/* LED strips (next step, ADR 0020): SPI2 left, SPI3 right */
#define PIN_LEFT_DATA   11
#define PIN_LEFT_CLOCK  12
#define PIN_RIGHT_DATA  13
#define PIN_RIGHT_CLOCK 14

#endif /* CORE_PINS_H */
