/*
 * SK9822 frame encoding (ADR 0003), platform-independent.
 *
 *   start frame   32 zero bits
 *   per LED       111ccccc (5-bit current), blue, green, red (8-bit PWM each)
 *   end frame     32 zero bits, then at least n/2 more clock edges: every LED
 *                 delays the data by half a clock, and the SK9822 only shows
 *                 the new values after the zero frame
 */
#ifndef SK9822_H
#define SK9822_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "up_strip.h"

#define SK9822_MAX_LEDS    (UP_STRIP_MAIN_MAX + 2 * UP_STRIP_END_MAX)
#define SK9822_CURRENT_MAX 31

/* 4 + 4 × n + 4 + ceil(n / 16) bytes */
#define SK9822_FRAME_BYTES(n) (8u + 4u * (unsigned)(n) + ((unsigned)(n) + 15u) / 16u)
#define SK9822_FRAME_MAX      SK9822_FRAME_BYTES(SK9822_MAX_LEDS)

typedef struct {
    uint8_t r, g, b;
    uint8_t current;   /* 0 … 31 */
} sk9822_led_t;

/* Writes one frame for n LEDs into buf (at least SK9822_FRAME_BYTES(n)) and returns its size.
   reverse: leds[0] is the LED farthest from the data input. */
size_t sk9822_encode(uint8_t *buf, const sk9822_led_t *leds, unsigned n, bool reverse);

#endif /* SK9822_H */
