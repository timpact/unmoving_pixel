/* SK9822 frame encoding, see sk9822.h. */
#include "sk9822.h"

#include <string.h>

size_t sk9822_encode(uint8_t *buf, const sk9822_led_t *leds, unsigned n, bool reverse)
{
    size_t size = SK9822_FRAME_BYTES(n);
    uint8_t *p = buf;
    memset(p, 0, 4);
    p += 4;
    for (unsigned i = 0; i < n; i++) {
        const sk9822_led_t *l = &leds[reverse ? n - 1 - i : i];
        *p++ = (uint8_t)(0xE0 | (l->current > SK9822_CURRENT_MAX ? SK9822_CURRENT_MAX : l->current));
        *p++ = l->b;
        *p++ = l->g;
        *p++ = l->r;
    }
    memset(p, 0, (size_t)(buf + size - p));
    return size;
}
