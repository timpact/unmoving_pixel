/* Rendering of one frame, see render.h. */
#include "render.h"

#include <string.h>

static float s_lut[256];   /* sRGB byte → linear light */
static bool s_lut_ready;

static void lut_init(void)
{
    if (!s_lut_ready) {
        for (int i = 0; i < 256; i++) {
            s_lut[i] = up_srgb_to_linear((float)i / 255.0f);
        }
        s_lut_ready = true;
    }
}

void render_scene_set_pattern(render_scene_t *s, const up_segment_t *segments, uint16_t count)
{
    lut_init();
    if (count > UP_PATTERN_MAX_SEGMENTS) {
        count = UP_PATTERN_MAX_SEGMENTS;
    }
    float bright[101];
    bool have[101] = {false};
    uint64_t length = 0;
    uint16_t n = 0;
    for (uint16_t i = 0; i < count; i++) {
        const up_segment_t *in = &segments[i];
        if (in->length_cm == 0) {
            continue;
        }
        uint8_t pct = in->brightness > 100 ? 100 : in->brightness;
        if (!have[pct]) {   /* the segment brightness is perceptual (ADR 0011) */
            bright[pct] = up_srgb_to_linear((float)pct / 100.0f);
            have[pct] = true;
        }
        render_seg_t *o = &s->seg[n++];
        o->r = s_lut[in->r] * bright[pct];
        o->g = s_lut[in->g] * bright[pct];
        o->b = s_lut[in->b] * bright[pct];
        o->len_um = (uint32_t)in->length_cm * 10000u;
        length += o->len_um;
    }
    s->seg_count = n;
    s->length_um = length;
}

void render_scene_set_strip(render_scene_t *s, uint8_t main_leds, uint8_t front_leds, uint8_t rear_leds, const up_overlay_t *overlay,
                            uint8_t global_percent, uint16_t limit_ma)
{
    s->main_leds = main_leds > UP_STRIP_MAIN_MAX ? UP_STRIP_MAIN_MAX : main_leds;
    s->front_leds = front_leds > UP_STRIP_END_MAX ? UP_STRIP_END_MAX : front_leds;
    s->rear_leds = rear_leds > UP_STRIP_END_MAX ? UP_STRIP_END_MAX : rear_leds;
    s->limit_ma = limit_ma;
    float global = (float)(global_percent > 100 ? 100 : global_percent) / 100.0f;
    float pitch = (float)UP_STRIP_PITCH_UM / 1000.0f;
    float len = (float)s->main_leds * pitch;
    for (unsigned j = 0; j < s->main_leds; j++) {
        s->gain[j] = up_overlay_factor(overlay, ((float)j + 0.5f) * pitch, len) * global;
    }
}

void render_split(float r, float g, float b, sk9822_led_t *out)
{
    float m = r > g ? r : g;
    if (b > m) {
        m = b;
    }
    if (m <= 0.0f) {
        out->r = out->g = out->b = out->current = 0;
        return;
    }
    if (m > 1.0f) {
        m = 1.0f;
    }
    /* the lowest current that still reaches the brightest channel: highest PWM resolution */
    int c = (int)(m * (float)SK9822_CURRENT_MAX);
    if ((float)c < m * (float)SK9822_CURRENT_MAX) {
        c++;
    }
    float k = 255.0f * (float)SK9822_CURRENT_MAX / (float)c;
    int v[3] = {(int)(r * k + 0.5f), (int)(g * k + 0.5f), (int)(b * k + 0.5f)};
    out->r = (uint8_t)(v[0] > 255 ? 255 : v[0] < 0 ? 0 : v[0]);
    out->g = (uint8_t)(v[1] > 255 ? 255 : v[1] < 0 ? 0 : v[1]);
    out->b = (uint8_t)(v[2] > 255 ? 255 : v[2] < 0 ? 0 : v[2]);
    out->current = (uint8_t)c;
}

/* Moves the cursor to the segment that contains x (0 ≤ x < pattern length) */
static void seek(const render_scene_t *s, render_state_t *st, uint64_t x)
{
    if (st->scene != s || st->seg >= s->seg_count) {
        st->scene = s;
        st->seg = 0;
        st->seg_start_um = 0;
    }
    /* after a wrap of x start from the near end instead of walking through the whole pattern */
    if (x < st->seg_start_um && st->seg_start_um - x > s->length_um / 2) {
        st->seg = 0;
        st->seg_start_um = 0;
    } else if (x >= st->seg_start_um && x - st->seg_start_um > s->length_um / 2) {
        st->seg = (uint16_t)(s->seg_count - 1);
        st->seg_start_um = s->length_um - s->seg[st->seg].len_um;
    }
    while (x < st->seg_start_um) {
        st->seg--;
        st->seg_start_um -= s->seg[st->seg].len_um;
    }
    while (x >= st->seg_start_um + s->seg[st->seg].len_um) {
        st->seg_start_um += s->seg[st->seg].len_um;
        st->seg++;
    }
}

static float end_sum(const float c[3])
{
    return c[0] + c[1] + c[2];
}

void render_frame(const render_scene_t *s, render_state_t *st, int64_t position_um, const up_lights_out_t *lights, sk9822_led_t *left,
                  sk9822_led_t *right)
{
    unsigned main = s->main_leds, rear = s->rear_leds, front = s->front_leds;
    static float lin[UP_STRIP_MAIN_MAX][3];
    float sum = 0.0f;

    if (s->seg_count == 0 || s->length_um == 0) {
        memset(lin, 0, sizeof(lin));
    } else {
        int64_t len = (int64_t)s->length_um;
        int64_t m = position_um % len;
        uint64_t x = (uint64_t)(m < 0 ? m + len : m);
        seek(s, st, x);
        /* walk through the segments once: LED j + 1 starts where LED j ends */
        unsigned seg = st->seg;
        uint32_t left_um = (uint32_t)(st->seg_start_um + s->seg[seg].len_um - x);   /* rest of this segment */
        const float inv = 1.0f / (float)UP_STRIP_PITCH_UM;
        for (unsigned j = 0; j < main; j++) {
            float r = 0.0f, g = 0.0f, b = 0.0f;
            uint32_t need = UP_STRIP_PITCH_UM;
            while (true) {
                const render_seg_t *sg = &s->seg[seg];
                uint32_t take = left_um < need ? left_um : need;
                float w = (float)take;
                r += sg->r * w;
                g += sg->g * w;
                b += sg->b * w;
                need -= take;
                left_um -= take;
                if (left_um == 0) {
                    seg = seg + 1 < s->seg_count ? seg + 1 : 0;
                    left_um = s->seg[seg].len_um;
                }
                if (need == 0) {
                    break;
                }
            }
            float k = s->gain[j] * inv;
            lin[j][0] = r * k;
            lin[j][1] = g * k;
            lin[j][2] = b * k;
            sum += lin[j][0] + lin[j][1] + lin[j][2];
        }
    }

    /* current limit (ADR 0012): dims the pattern only; the end lights keep their level */
    float ends = (float)rear * (end_sum(lights->rear[UP_SIDE_LEFT]) + end_sum(lights->rear[UP_SIDE_RIGHT])) +
                 (float)front * (end_sum(lights->front[UP_SIDE_LEFT]) + end_sum(lights->front[UP_SIDE_RIGHT]));
    float fixed = RENDER_IDLE_MA * 2.0f * (float)(main + rear + front) + RENDER_LED_MA * ends;
    float pattern = RENDER_LED_MA * 2.0f * sum;
    float factor = 1.0f;
    if (s->limit_ma != 0 && fixed + pattern > (float)s->limit_ma) {
        float room = (float)s->limit_ma - fixed;
        factor = room > 0.0f ? room / pattern : 0.0f;
    }
    st->limit_factor = factor;
    st->current_ma = fixed + pattern * factor;

    sk9822_led_t e;
    for (int side = 0; side < 2; side++) {
        sk9822_led_t *out = side == UP_SIDE_LEFT ? left : right;
        render_split(lights->rear[side][0], lights->rear[side][1], lights->rear[side][2], &e);
        for (unsigned i = 0; i < rear; i++) {
            out[i] = e;
        }
        render_split(lights->front[side][0], lights->front[side][1], lights->front[side][2], &e);
        for (unsigned i = 0; i < front; i++) {
            out[rear + main + i] = e;
        }
    }
    for (unsigned j = 0; j < main; j++) {
        render_split(lin[j][0] * factor, lin[j][1] * factor, lin[j][2] * factor, &left[rear + j]);
    }
    memcpy(&right[rear], &left[rear], main * sizeof(sk9822_led_t));
}
