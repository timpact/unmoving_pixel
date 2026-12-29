/*
 * Rendering of one frame for both strips (ADR 0011, 0012, 0018), platform-
 * independent. Same algorithm as the editor preview (tools/preset-editor/render.js).
 *
 *   main part   pattern (ground-fixed, box filter over the LED footprint, linear
 *               light) × overlay × global brightness, then the current limit
 *   ends        end lights from up_lights (not dimmed by the limit)
 *   output      linear light split into the 5-bit current and 8-bit PWM of the SK9822
 *
 * LED order of all arrays: from the rear to the front (rear end, main part, front
 * end). LED j of the main part covers the ground from position + j × pitch to
 * position + (j + 1) × pitch; the overlay starts at the rear end.
 *
 * A scene holds everything that only changes with the settings. It is prepared
 * outside of the render loop; render_frame() only reads it.
 */
#ifndef RENDER_H
#define RENDER_H

#include <stdbool.h>
#include <stdint.h>

#include "sk9822.h"
#include "up_lights.h"
#include "up_overlay.h"
#include "up_pattern.h"
#include "up_strip.h"

#define RENDER_LED_MA  20.0f   /* one colour channel at full current and 100 % PWM */
#define RENDER_IDLE_MA 1.0f    /* per LED, also when dark */

typedef struct {
    float r, g, b;        /* linear light, colour × segment brightness */
    uint32_t len_um;
} render_seg_t;

typedef struct {
    uint8_t  main_leds, front_leds, rear_leds;
    uint16_t limit_ma;                 /* both strips together; 0: no limit */
    uint16_t seg_count;
    uint64_t length_um;                /* pattern length */
    float    gain[UP_STRIP_MAIN_MAX];  /* overlay × global brightness per LED */
    render_seg_t seg[UP_PATTERN_MAX_SEGMENTS];
} render_scene_t;

/* State of the render loop between two frames */
typedef struct {
    const render_scene_t *scene;   /* the cursor below belongs to this scene */
    uint16_t seg;                  /* segment at the rear end of the main part ... */
    uint64_t seg_start_um;         /* ... and where it starts in the pattern */
    float    limit_factor;         /* last frame: 1 or less if the current limit dimmed the pattern */
    float    current_ma;           /* last frame: estimated current of both strips */
} render_state_t;

void render_scene_set_pattern(render_scene_t *s, const up_segment_t *segments, uint16_t count);
void render_scene_set_strip(render_scene_t *s, uint8_t main_leds, uint8_t front_leds, uint8_t rear_leds, const up_overlay_t *overlay,
                            uint8_t global_percent, uint16_t limit_ma);
static inline unsigned render_scene_leds(const render_scene_t *s)
{
    return (unsigned)s->rear_leds + s->main_leds + s->front_leds;
}

/* position_um: net position (ADR 0015). left/right: render_scene_leds() entries each. */
void render_frame(const render_scene_t *s, render_state_t *st, int64_t position_um, const up_lights_out_t *lights, sk9822_led_t *left,
                  sk9822_led_t *right);

/* Linear light 0 … 1 per channel → current and PWM (exported for tests) */
void render_split(float r, float g, float b, sk9822_led_t *out);

#endif /* RENDER_H */
