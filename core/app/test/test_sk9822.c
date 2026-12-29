/* Host test of the SK9822 frame encoding (ADR 0003). */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "sk9822.h"

int main(void)
{
    /* sizes: start 4, 4 per LED, zero frame 4, n/2 more clock edges */
    assert(SK9822_FRAME_BYTES(0) == 8);
    assert(SK9822_FRAME_BYTES(1) == 13);
    assert(SK9822_FRAME_BYTES(16) == 73);
    assert(SK9822_FRAME_BYTES(17) == 78);
    assert(SK9822_FRAME_BYTES(80) == 333);
    assert(SK9822_MAX_LEDS == 160);
    assert(SK9822_FRAME_MAX == 658);
    for (unsigned n = 0; n <= SK9822_MAX_LEDS; n++) {
        unsigned end_bits = (SK9822_FRAME_BYTES(n) - 4 - 4 * n) * 8;
        assert(end_bits >= 32 + (n + 1) / 2);
    }

    sk9822_led_t leds[3] = {{1, 2, 3, 4}, {10, 20, 30, 31}, {100, 200, 250, 200}};
    uint8_t buf[SK9822_FRAME_MAX + 4];
    memset(buf, 0xAA, sizeof(buf));
    size_t n = sk9822_encode(buf, leds, 3, false);
    assert(n == 21);
    const uint8_t want[21] = {0, 0, 0, 0, 0xE4, 3, 2, 1, 0xFF, 30, 20, 10, 0xFF, 250, 200, 100, 0, 0, 0, 0, 0};
    assert(memcmp(buf, want, sizeof(want)) == 0);
    assert(buf[21] == 0xAA);   /* nothing written behind the frame */

    memset(buf, 0xAA, sizeof(buf));
    n = sk9822_encode(buf, leds, 3, true);
    const uint8_t rev[21] = {0, 0, 0, 0, 0xFF, 250, 200, 100, 0xFF, 30, 20, 10, 0xE4, 3, 2, 1, 0, 0, 0, 0, 0};
    assert(n == 21 && memcmp(buf, rev, sizeof(rev)) == 0 && buf[21] == 0xAA);

    static sk9822_led_t all[SK9822_MAX_LEDS];
    memset(buf, 0xAA, sizeof(buf));
    n = sk9822_encode(buf, all, SK9822_MAX_LEDS, false);
    assert(n == SK9822_FRAME_MAX && buf[n] == 0xAA && buf[4] == 0xE0 && buf[n - 1] == 0);

    printf("test_sk9822: ok\n");
    return 0;
}
