/*
 * Output to the two SK9822 strips (ADR 0003, 0018): SPI2 (left) and SPI3 (right)
 * with DMA, and the frame clock of the render loop (hardware timer).
 */
#ifndef CORE_STRIPS_H
#define CORE_STRIPS_H

#include <stddef.h>
#include <stdint.h>

#define STRIPS_SPI_HZ 10000000

#define STRIP_LEFT  0
#define STRIP_RIGHT 1

void strips_init(void);
/* Transmit buffer of one strip (SK9822_FRAME_MAX bytes, DMA capable) */
uint8_t *strips_buffer(int side);
/* Starts both transfers back to back; the buffers must not change until strips_wait() returns */
void strips_start(size_t bytes);
void strips_wait(void);

/* Frame clock: period in µs; strips_wait_tick() blocks the calling task until the next tick
   and returns the number of ticks missed since the last call (0 if on time). */
void strips_set_period(uint32_t period_us);
uint32_t strips_wait_tick(void);

#endif /* CORE_STRIPS_H */
