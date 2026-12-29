/* Host test of the renderer (ADR 0011, 0012, 0018). */
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "render.h"

static render_scene_t s_scene, s_other;
static const up_overlay_t k_flat = {UP_OVERLAY_TYPE_EDGE_FADE, 100, 100, 100, 0, 0};
static const up_lights_out_t k_dark;

/* linear light of an output LED */
static void light(const sk9822_led_t *l, float out[3])
{
    float c = (float)l->current / 31.0f / 255.0f;
    out[0] = (float)l->r * c;
    out[1] = (float)l->g * c;
    out[2] = (float)l->b * c;
}

/* reference: the pattern value at every µm would be slow; integrate segment by segment */
static void reference(const up_segment_t *segs, int n, double x0_um, double out[3])
{
    double total = 0;
    for (int i = 0; i < n; i++) {
        total += segs[i].length_cm * 10000.0;
    }
    double x = fmod(x0_um, total);
    if (x < 0) {
        x += total;
    }
    double need = UP_STRIP_PITCH_UM;
    out[0] = out[1] = out[2] = 0;
    double start = 0;
    int i = 0;
    while (x >= start + segs[i].length_cm * 10000.0) {
        start += segs[i].length_cm * 10000.0;
        i++;
    }
    while (need > 1e-9) {
        double end = start + segs[i].length_cm * 10000.0;
        double take = end - x < need ? end - x : need;
        double b = up_srgb_to_linear(segs[i].brightness / 100.0f);
        out[0] += up_srgb_to_linear(segs[i].r / 255.0f) * b * take;
        out[1] += up_srgb_to_linear(segs[i].g / 255.0f) * b * take;
        out[2] += up_srgb_to_linear(segs[i].b / 255.0f) * b * take;
        need -= take;
        x = end;
        start = end;
        if (++i == n) {
            i = 0;
            x = 0;
            start = 0;
        }
    }
    for (int k = 0; k < 3; k++) {
        out[k] /= UP_STRIP_PITCH_UM;
    }
}

static void test_split(void)
{
    sk9822_led_t l;
    render_split(0, 0, 0, &l);
    assert(l.current == 0 && l.r == 0 && l.g == 0 && l.b == 0);
    render_split(1, 1, 1, &l);
    assert(l.current == 31 && l.r == 255 && l.g == 255 && l.b == 255);
    render_split(2, -1, 0.5f, &l);   /* clamped */
    assert(l.current == 31 && l.r == 255 && l.g == 0 && l.b == 128);
    /* the brightest channel always uses the upper part of the PWM range */
    for (int i = 1; i <= 20000; i++) {
        float v = (float)i / 20000.0f, out[3];
        render_split(v, v / 2, v / 7, &l);
        assert(l.current >= 1 && l.current <= 31);
        if (v > 1.0f / 31.0f) {
            assert(l.r >= 127);
        }
        light(&l, out);
        float tol = (float)l.current / 31.0f / 255.0f * 0.51f;
        assert(fabsf(out[0] - v) <= tol && fabsf(out[1] - v / 2) <= tol && fabsf(out[2] - v / 7) <= tol);
    }
    /* far below the first step everything is off, the dimmest light is current 1, PWM 1 */
    render_split(1e-5f, 0, 0, &l);
    assert(l.current == 1 && l.r == 0);
    render_split(1.0f / 31 / 255, 0, 0, &l);
    assert(l.current == 1 && l.r == 1);
}

static void test_pattern(void)
{
    const up_segment_t segs[] = {
        {4, 100, 255, 0, 0}, {4, 0, 0, 0, 0}, {1, 60, 0, 64, 255}, {7, 100, 255, 255, 255}, {2, 30, 10, 200, 30},
    };
    const int n = (int)(sizeof(segs) / sizeof(segs[0]));   /* 18 cm */
    render_scene_set_pattern(&s_scene, segs, (uint16_t)n);
    render_scene_set_strip(&s_scene, 72, 4, 4, &k_flat, 100, 0);
    assert(s_scene.seg_count == n && s_scene.length_um == 180000 && render_scene_leds(&s_scene) == 80);

    static sk9822_led_t left[SK9822_MAX_LEDS], right[SK9822_MAX_LEDS], fresh[SK9822_MAX_LEDS], fr[SK9822_MAX_LEDS];
    render_state_t st = {0};
    srand(1);
    int64_t pos = -1000000;
    for (int step = 0; step < 4000; step++) {
        /* small steps forward and backward, and now and then a jump */
        pos += step % 500 == 499 ? (rand() % 2000001) - 1000000 : (rand() % 4001) - 1500;
        render_frame(&s_scene, &st, pos, &k_dark, left, right);
        assert(st.limit_factor == 1.0f);
        assert(memcmp(left, right, sizeof(left)) == 0);
        /* the walk from the previous frame gives the same result as a fresh search */
        render_state_t st2 = {0};
        render_frame(&s_scene, &st2, pos, &k_dark, fresh, fr);
        assert(memcmp(left, fresh, sizeof(left)) == 0);
        for (int j = 0; j < 72; j += 7) {
            double want[3];
            float got[3];
            reference(segs, n, (double)pos + (double)j * UP_STRIP_PITCH_UM, want);
            light(&left[4 + j], got);
            for (int k = 0; k < 3; k++) {
                assert(fabs(got[k] - want[k]) < 0.004);
            }
        }
        for (int i = 0; i < 4; i++) {   /* dark ends */
            assert(left[i].current == 0 && left[76 + i].current == 0);
        }
    }

    /* an edge moves smoothly from LED to LED: half an LED of red gives half the light */
    render_state_t st3 = {0};
    render_frame(&s_scene, &st3, 40000 - UP_STRIP_PITCH_UM / 2, &k_dark, left, right);
    float a[3];
    light(&left[4], a);
    assert(fabsf(a[0] - 0.5f) < 0.004f && a[1] == 0 && a[2] == 0);

    /* no pattern: dark, no crash */
    render_scene_set_pattern(&s_other, segs, 0);
    render_scene_set_strip(&s_other, 36, 0, 0, &k_flat, 100, 0);
    render_frame(&s_other, &st, 123456, &k_dark, left, right);
    for (int i = 0; i < 36; i++) {
        assert(left[i].current == 0);
    }
    /* one segment only, and a segment shorter than one LED */
    const up_segment_t one[] = {{1, 100, 255, 255, 255}};
    render_scene_set_pattern(&s_other, one, 1);
    render_frame(&s_other, &st, -7, &k_dark, left, right);
    assert(left[0].current == 31 && left[0].g == 255 && left[35].b == 255);
}

static void test_overlay_brightness_ends_limit(void)
{
    const up_segment_t white[] = {{100, 100, 255, 255, 255}};
    const up_overlay_t fade = {UP_OVERLAY_TYPE_EDGE_FADE, 0, 100, 50, 100, 200};
    static sk9822_led_t left[SK9822_MAX_LEDS], right[SK9822_MAX_LEDS];
    render_state_t st = {0};
    float v[3];

    render_scene_set_pattern(&s_scene, white, 1);
    render_scene_set_strip(&s_scene, 72, 2, 3, &fade, 50, 0);
    render_frame(&s_scene, &st, 0, &k_dark, left, right);
    float pitch = UP_STRIP_PITCH_UM / 1000.0f;
    for (int j = 0; j < 72; j++) {
        float want = up_overlay_factor(&fade, (j + 0.5f) * pitch, 72 * pitch) * 0.5f;
        light(&left[3 + j], v);
        assert(fabsf(v[0] - want) < 0.003f && fabsf(v[2] - want) < 0.003f);
    }
    light(&left[3], v);
    assert(v[0] < 0.01f);                     /* the overlay starts at the rear end */
    light(&left[3 + 36], v);
    assert(fabsf(v[0] - 0.5f) < 0.003f);

    /* ends: rear first, then the main part, then the front; per side */
    up_lights_out_t lo = {0};
    lo.rear[UP_SIDE_LEFT][0] = 1.0f;
    lo.rear[UP_SIDE_RIGHT][0] = 0.25f;
    lo.front[UP_SIDE_LEFT][0] = lo.front[UP_SIDE_LEFT][1] = lo.front[UP_SIDE_LEFT][2] = 1.0f;
    render_frame(&s_scene, &st, 0, &lo, left, right);
    for (int i = 0; i < 3; i++) {
        assert(left[i].current == 31 && left[i].r == 255 && left[i].g == 0);
        light(&right[i], v);
        assert(fabsf(v[0] - 0.25f) < 0.003f);
    }
    for (int i = 0; i < 2; i++) {
        assert(left[75 + i].current == 31 && left[75 + i].b == 255 && right[75 + i].current == 0);
    }
    assert(memcmp(&left[3], &right[3], 72 * sizeof(sk9822_led_t)) == 0);

    /* current limit: full white on 2 × 72 LEDs would be 8.6 A */
    render_scene_set_strip(&s_scene, 72, 2, 3, &k_flat, 100, 0);
    render_frame(&s_scene, &st, 0, &k_dark, left, right);
    assert(st.limit_factor == 1.0f && fabsf(st.current_ma - (2 * 77 * 1.0f + 2 * 72 * 60.0f)) < 1.0f);
    render_scene_set_strip(&s_scene, 72, 2, 3, &k_flat, 100, 1000);
    render_frame(&s_scene, &st, 0, &k_dark, left, right);
    assert(st.limit_factor < 0.11f && st.limit_factor > 0.09f && fabsf(st.current_ma - 1000.0f) < 1.0f);
    float est = 2 * 77 * RENDER_IDLE_MA;
    for (int j = 0; j < 72; j++) {
        light(&left[3 + j], v);
        est += 2 * RENDER_LED_MA * (v[0] + v[1] + v[2]);
    }
    assert(est < 1010.0f && est > 970.0f);
    /* the end lights are not dimmed; they reduce what is left for the pattern */
    render_frame(&s_scene, &st, 0, &lo, left, right);
    assert(left[0].current == 31 && left[0].r == 255 && left[76].r == 255);
    assert(fabsf(st.current_ma - 1000.0f) < 1.0f);
    /* a dark pattern is not touched by the limit */
    render_scene_set_strip(&s_scene, 72, 2, 3, &k_flat, 5, 1000);
    render_frame(&s_scene, &st, 0, &k_dark, left, right);
    assert(st.limit_factor == 1.0f);
}

int main(void)
{
    test_split();
    test_pattern();
    test_overlay_brightness_ends_limit();
    printf("test_render: ok\n");
    return 0;
}
