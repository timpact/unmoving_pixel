/*
 * Link test (ADR 0004): dash side (link.c, preset_link.c, editor_api.c) and core
 * side (core/app/core_link.c with the RAM preset store) talk over a simulated
 * UART in one process. The wire loses and corrupts frames on purpose; time is
 * simulated in 1 ms steps at 115200 baud (~11 bytes per ms).
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "core_link.h"
#include "editor_api.h"
#include "link.h"
#include "preset_link.h"
#include "preset_ram.h"
#include "up_presets_builtin.h"

/* ---- simulated wire ----------------------------------------------------------- */

#define WIRE_CAP (64 * 1024)
#define BYTES_PER_MS 11

typedef struct {
    uint8_t buf[WIRE_CAP];
    size_t head, len;
    unsigned frames;        /* frames written */
    unsigned drop_every;    /* 0 = never: drop every n-th frame */
    unsigned corrupt_every; /* 0 = never: flip a byte in every n-th frame */
    unsigned dropped, corrupted;
} wire_t;

static wire_t s_to_core, s_to_dash;
static uint32_t s_now;
static bool s_core_silent;   /* core neither sends nor receives (cable pulled) */

static void wire_write(wire_t *w, const uint8_t *data, size_t len)
{
    w->frames++;
    if (w->drop_every && w->frames % w->drop_every == 0) {
        w->dropped++;
        return;
    }
    bool corrupt = w->corrupt_every && w->frames % w->corrupt_every == 0;
    for (size_t i = 0; i < len; i++) {
        assert(w->len < WIRE_CAP);
        uint8_t b = data[i];
        if (corrupt && i == len / 2) {
            b ^= 0x5A;
            w->corrupted++;
        }
        w->buf[(w->head + w->len++) % WIRE_CAP] = b;
    }
}

static size_t wire_read(wire_t *w, uint8_t *out, size_t max)
{
    size_t n = w->len < max ? w->len : max;
    for (size_t i = 0; i < n; i++) {
        out[i] = w->buf[(w->head + i) % WIRE_CAP];
    }
    w->head = (w->head + n) % WIRE_CAP;
    w->len -= n;
    return n;
}

static void dash_write(void *ctx, const uint8_t *d, size_t n)
{
    (void)ctx;
    wire_write(&s_to_core, d, n);
}

static void core_write(void *ctx, const uint8_t *d, size_t n)
{
    (void)ctx;
    if (!s_core_silent) {
        wire_write(&s_to_dash, d, n);
    }
}

static void step(uint32_t ms)
{
    uint8_t b[BYTES_PER_MS];
    for (uint32_t i = 0; i < ms; i++) {
        s_now++;
        size_t n = wire_read(&s_to_core, b, sizeof(b));
        if (!s_core_silent) {
            core_link_rx(b, n, s_now);
            core_link_poll(s_now);
        }
        n = wire_read(&s_to_dash, b, sizeof(b));
        link_rx(b, n, s_now);
        link_poll(s_now);
    }
}

/* ---- core backend (test double of the core firmware) -------------------------- */

static up_status_t s_status;
static uint8_t s_brightness = 80;
static int s_signals, s_brightness_cmds;
static uint8_t s_main_leds = 72;

static void core_status(void *ctx, up_status_t *o)
{
    (void)ctx;
    *o = s_status;
}

static void core_settings(void *ctx, up_settings_t *o)
{
    (void)ctx;
    memset(o, 0, sizeof(*o));
    o->global_brightness = s_brightness;
    o->overlay = preset_ram_overlay();
    o->active_pattern = preset_ram_active(UP_CAT_PATTERN);
    o->active_overlay = preset_ram_active(UP_CAT_OVERLAY);
    o->preset_list_rev = preset_ram_store.list_rev(NULL);
    o->main_leds = s_main_leds;
    o->front_leds = o->rear_leds = 4;
    o->light_brightness = 60;
    o->brake_flags = 1;
    o->brake_threshold = 12;
}

static uint8_t core_command(void *ctx, const up_msg_t *m)
{
    (void)ctx;
    uint8_t slot;
    switch (m->type) {
    case UP_CMD_SET_BRIGHTNESS:
        s_brightness = m->u.u8;
        s_brightness_cmds++;
        return UP_ACK_OK;
    case UP_CMD_SET_SIGNAL:
        s_signals++;
        return UP_ACK_OK;
    case UP_CMD_SELECT_PRESET:
        return preset_ram_select(m->u.preset_ref.category, m->u.preset_ref.slot) == PS_OK ? UP_ACK_OK
                                                                                            : UP_ACK_NOT_FOUND;
    case UP_CMD_SET_OVERLAY:
        return preset_ram_dash_set_overlay(&m->u.overlay, &slot) == PS_FULL ? UP_ACK_NO_FREE_SLOT : UP_ACK_OK;
    case UP_CMD_SET_STRIP_LAYOUT:
        s_main_leds = m->u.strip_layout.main_leds;
        return UP_ACK_OK;
    default:
        return UP_ACK_OK;
    }
}

static bool core_calib(void *ctx, up_calib_status_t *o)
{
    (void)ctx;
    (void)o;
    return false;
}

static void core_history(void *ctx, up_calib_history_t *o)
{
    (void)ctx;
    memset(o, 0, sizeof(*o));
    o->nm_per_count = 26500;
}

static const core_link_backend_t k_core = {
    NULL, core_write, core_status, core_settings, &preset_ram_store, core_command, core_calib, core_history,
};

/* ---- dash side ----------------------------------------------------------------- */

static bool dash_time(void *ctx, uint32_t *t)
{
    (void)ctx;
    *t = 1795000000u;
    return true;
}

static const link_io_t k_io = {NULL, dash_write, dash_time};
static void no_lock(void) {}
static const preset_link_os_t k_os = {no_lock, no_lock, step};

static ui_model_t s_model;

static void model(void)
{
    memset(&s_model, 0, sizeof(s_model));
    link_fill_model(&s_model);
}

static void pattern(ps_preset_t *p, const char *name, int segments)
{
    memset(p, 0, sizeof(*p) - sizeof(p->segments));
    p->category = UP_CAT_PATTERN;
    snprintf(p->name, sizeof(p->name), "%s", name);
    p->segment_count = (uint16_t)segments;
    for (int i = 0; i < segments; i++) {
        p->segments[i] = (up_segment_t){(uint16_t)(1 + i % 500), (uint8_t)(i % 101), (uint8_t)i, (uint8_t)(i >> 3),
                                        (uint8_t)(255 - i)};
    }
}

static void overlay(ps_preset_t *p, const char *name, uint8_t mid)
{
    memset(p, 0, sizeof(*p) - sizeof(p->segments));
    p->category = UP_CAT_OVERLAY;
    snprintf(p->name, sizeof(p->name), "%s", name);
    p->overlay = (up_overlay_t){UP_OVERLAY_TYPE_EDGE_FADE, 10, mid, 10, 100, 100};
}

static void get_settings(void *ctx, editor_settings_t *out)
{
    (void)ctx;
    memset(out, 0, sizeof(*out));
}

static bool available(void *ctx)
{
    (void)ctx;
    return link_up();
}

static const editor_api_t k_api = {&preset_link_store, NULL, get_settings, NULL, available};

int main(void)
{
    ps_preset_t *a = malloc(sizeof(*a));
    ps_preset_t *b = malloc(sizeof(*b));
    ps_result_t r;
    uint16_t rev;
    const uint8_t PU = PRESET_RAM_PATTERN_BUILTIN, OU = PRESET_RAM_OVERLAY_BUILTIN;

    preset_ram_init();
    core_link_init(&k_core);
    link_init(&k_io);
    preset_link_init(&k_os);
    s_status = (up_status_t){.speed_mm_s = 3500, .trip_m = 12340, .total_m = 1234567, .total_mm = 1234567890u,
                             .position_mm = 1000, .battery_mv = 7420};

    /* link comes up; settings, lists and model follow */
    model();
    assert(!s_model.link_ok);
    step(300);
    assert(link_up());
    model();
    assert(s_model.link_ok && s_model.total_m == 1234567 && s_model.battery_mv == 7420);
    assert(s_model.speed_mm_s == 3500 && s_model.global_brightness == 80 && s_model.main_leds == 72);
    assert(s_model.brake_enabled && s_model.brake_threshold == 12 && s_model.nm_per_count == 26500);
    assert(s_model.patterns.count == up_builtin_pattern_count && s_model.overlays.count == up_builtin_overlay_count);
    assert(strcmp(s_model.overlays.entries[1].name, up_builtin_overlays[1].name) == 0);
    uint32_t tot, pos;
    link_counters(&tot, &pos);
    assert(tot == 1234567890u && pos == 1000);

    /* the wire loses and corrupts frames from now on: ~4 % per direction, far more
       than a real UART link, so retries happen dozens of times */
    s_to_core.drop_every = 41;
    s_to_core.corrupt_every = 53;
    s_to_dash.drop_every = 47;
    s_to_dash.corrupt_every = 59;

    /* every command is applied exactly once, also when an ACK is lost */
    for (int i = 0; i < 40; i++) {
        link_actions.set_signal(NULL, (uint8_t)(i & 3));
        step(30);
    }
    step(500);
    assert(s_signals == 40);

    /* slider: values not sent yet are replaced by newer ones (rate limit) */
    for (int i = 0; i < 50; i++) {
        link_actions.set_brightness(NULL, (uint8_t)(i + 1));
    }
    step(500);
    assert(s_brightness == 50 && s_brightness_cmds < 10);
    model();
    assert(s_model.global_brightness == 50);

    /* other actions reach core and come back in SETTINGS */
    link_actions.set_strip_layout(NULL, 101, 4, 4, 3);
    link_actions.select_preset(NULL, UP_CAT_OVERLAY, 2);
    step(300);
    model();
    assert(s_model.main_leds == 101 && s_model.active_overlay == 2);

    /* presets: a full pattern (2048 segments) through the lossy wire */
    pattern(a, "Lang", UP_PATTERN_MAX_SEGMENTS);
    r = preset_link_store.put(NULL, UP_CAT_PATTERN, PU, PS_REV_NEW, a, &rev);
    assert(r == PS_OK && rev == 1);
    printf("2048 segments stored, %u frames lost, %u corrupted so far\n",
           s_to_core.dropped + s_to_dash.dropped, s_to_core.corrupted + s_to_dash.corrupted);
    /* reading: core sends header and all chunks in one burst (ADR 0004); a lost
       chunk repeats the whole request, so the 53 frames are read without loss
       on the way back here, and the repetition is tested with a smaller one */
    unsigned drop = s_to_dash.drop_every, corrupt = s_to_dash.corrupt_every;
    s_to_dash.drop_every = s_to_dash.corrupt_every = 0;
    r = preset_link_store.get(NULL, UP_CAT_PATTERN, PU, b, &rev);
    assert(r == PS_OK && rev == 1 && strcmp(b->name, "Lang") == 0 && b->segment_count == UP_PATTERN_MAX_SEGMENTS);
    assert(memcmp(a->segments, b->segments, sizeof(up_segment_t) * UP_PATTERN_MAX_SEGMENTS) == 0);
    s_to_dash.drop_every = drop;
    s_to_dash.corrupt_every = corrupt;
    pattern(a, "Mittel", 120);   /* 3 chunks */
    assert(preset_link_store.put(NULL, UP_CAT_PATTERN, PU + 2, PS_REV_NEW, a, &rev) == PS_OK);
    for (int i = 0; i < 20; i++) {   /* some of these lose a chunk and repeat */
        assert(preset_link_store.get(NULL, UP_CAT_PATTERN, PU + 2, b, &rev) == PS_OK);
        assert(b->segment_count == 120 && memcmp(a->segments, b->segments, sizeof(up_segment_t) * 120) == 0);
    }
    step(300);
    model();
    assert(s_model.patterns.count == up_builtin_pattern_count + 2);

    /* revisions, conflict, read-only, delete */
    pattern(a, "Kurz", 3);
    assert(preset_link_store.put(NULL, UP_CAT_PATTERN, PU, 1, a, &rev) == PS_OK && rev == 2);
    assert(preset_link_store.put(NULL, UP_CAT_PATTERN, PU, 1, a, &rev) == PS_CONFLICT);
    assert(preset_link_store.put(NULL, UP_CAT_PATTERN, PU, PS_REV_NEW, a, &rev) == PS_CONFLICT);
    assert(preset_link_store.put(NULL, UP_CAT_PATTERN, 0, 1, a, &rev) == PS_READ_ONLY);
    assert(preset_link_store.get(NULL, UP_CAT_PATTERN, PU, b, &rev) == PS_OK && b->segment_count == 3 && rev == 2);
    assert(preset_link_store.del(NULL, UP_CAT_PATTERN, PU) == PS_OK);
    assert(preset_link_store.get(NULL, UP_CAT_PATTERN, PU, b, &rev) == PS_NOT_FOUND);
    assert(preset_link_store.del(NULL, UP_CAT_PATTERN, 0) == PS_READ_ONLY);

    /* overlay: store and preview */
    overlay(a, "Mein", 70);
    assert(preset_link_store.put(NULL, UP_CAT_OVERLAY, OU, PS_REV_NEW, a, &rev) == PS_OK && rev == 1);
    assert(preset_link_store.get(NULL, UP_CAT_OVERLAY, OU, b, &rev) == PS_OK && b->overlay.level_mid == 70);
    overlay(a, "Probe", 33);
    assert(preset_link_store.preview(NULL, UP_CAT_OVERLAY, a) == PS_OK);
    assert(preset_ram_overlay().level_mid == 33);
    step(200);
    model();
    assert(s_model.overlay.level_mid == 33);

    /* the editor API on top of the link */
    editor_response_t resp;
    editor_api_handle(&k_api, "GET", "/api/overlays/8", NULL, 0, &resp);
    assert(resp.status == 200 && strstr(resp.body, "\"name\":\"Mein\"") != NULL);
    editor_api_free(&resp);
    const char *body = "{\"base_revision\":1,\"preset\":{\"type\":\"overlay\",\"name\":\"Neu\",\"level_start\":0,"
                       "\"level_mid\":50,\"level_end\":0,\"fade_start_mm\":0,\"fade_end_mm\":0}}";
    editor_api_handle(&k_api, "PUT", "/api/overlays/8", body, strlen(body), &resp);
    assert(resp.status == 200 && strstr(resp.body, "\"revision\":2") != NULL);
    editor_api_free(&resp);
    editor_api_handle(&k_api, "PUT", "/api/overlays/8", body, strlen(body), &resp);
    assert(resp.status == 409 && strstr(resp.body, "\"name\":\"Neu\"") != NULL);
    editor_api_free(&resp);

    /* dash slider on a built-in overlay without a free user slot: notice */
    for (uint8_t i = 1; i < PRESET_RAM_OVERLAY_USER; i++) {
        overlay(a, "Voll", 50);
        assert(preset_link_store.put(NULL, UP_CAT_OVERLAY, (uint8_t)(OU + i), PS_REV_NEW, a, &rev) == PS_OK);
    }
    link_actions.select_preset(NULL, UP_CAT_OVERLAY, 0);
    step(100);
    up_overlay_t o = {UP_OVERLAY_TYPE_EDGE_FADE, 0, 40, 0, 0, 0};
    link_actions.set_overlay(NULL, &o);
    step(200);
    model();
    assert(s_model.led_notice == UI_LED_NOTICE_NO_FREE_SLOT);
    step(5200);
    model();
    assert(s_model.led_notice == UI_LED_NOTICE_NONE);

    /* link loss: "--" after 500 ms, a transfer fails, recovery afterwards */
    s_core_silent = true;
    step(400);
    model();
    assert(s_model.link_ok);
    step(200);
    model();
    assert(!s_model.link_ok && !link_up());
    editor_api_handle(&k_api, "GET", "/api/overlays/8", NULL, 0, &resp);
    assert(resp.status == 503 && strstr(resp.body, "Keine Verbindung zum core") != NULL);
    editor_api_free(&resp);
    editor_api_handle(&k_api, "GET", "/api/state", NULL, 0, &resp);
    assert(resp.status == 200);
    editor_api_free(&resp);
    assert(preset_link_store.get(NULL, UP_CAT_OVERLAY, OU, b, &rev) == PS_FAIL);
    link_actions.set_signal(NULL, 1);   /* dropped while the link is down */
    s_core_silent = false;
    int signals = s_signals;
    step(400);
    model();
    assert(s_model.link_ok && s_model.overlays.count == up_builtin_overlay_count + PRESET_RAM_OVERLAY_USER);
    assert(s_signals == signals);

    /* core stops answering during a transfer: it fails after the timeout */
    pattern(a, "Abbruch", 500);
    s_to_core.drop_every = 1;   /* nothing reaches core any more */
    assert(preset_link_store.put(NULL, UP_CAT_PATTERN, PU + 1, PS_REV_NEW, a, &rev) == PS_FAIL);
    s_to_core.drop_every = 41;
    step(300);
    assert(preset_link_store.put(NULL, UP_CAT_PATTERN, PU + 1, PS_REV_NEW, a, &rev) == PS_OK);

    printf("test_link: OK (%u frames lost, %u corrupted)\n", s_to_core.dropped + s_to_dash.dropped,
           s_to_core.corrupted + s_to_dash.corrupted);
    preset_ram_init();
    core_link_init(&k_core);
    free(a);
    free(b);
    return 0;
}
