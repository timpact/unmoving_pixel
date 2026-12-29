/*
 * core firmware for the ESP32-S3 (N16R8), ADR 0020.
 *
 * Step 1: encoder → distance, speed and calibration (core/app/odometer.c),
 * odometer in NVS (ADR 0009), end light logic (common/src/up_lights.c) and the
 * UART link to the dash (core/app/core_link.c).
 * Step 2: both strips on SPI2/SPI3 with a fixed frame clock (strips.c).
 * Step 3: pattern, overlay, brightness, current limit and end lights rendered
 * every frame (core/app/render.c).
 * Step 4: presets and LED settings in the NVS partition `cfg`
 * (core/app/preset_cfg.c); the link task writes them.
 *
 * Tasks:
 *   ride     frame clock, CPU 1: encoder, odometer, lights, strip output
 *   link     CPU 0: UART1, protocol, commands, scenes for the renderer, presets and settings
 *   storage  CPU 0, low priority: flash writes of odometer and calibration
 * The shared state is guarded by a spinlock that is only held for a few µs.
 */
#include <inttypes.h>
#include <string.h>

#include "core_link.h"
#include "driver/uart.h"
#include "encoder.h"
#include "esp_chip_info.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "odometer.h"
#include "pins.h"
#include "preset_cfg.h"
#include "render.h"
#include "sk9822.h"
#include "storage.h"
#include "strips.h"
#include "up_lights.h"
#include "up_strip.h"

static const char *TAG = "core";

#define LINK_PORT    UART_NUM_1
#define LINK_BAUD    115200
#define LINK_STEP_MS 5

static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
#define LOCK()   taskENTER_CRITICAL(&s_lock)
#define UNLOCK() taskEXIT_CRITICAL(&s_lock)

/* guarded by s_lock */
static odometer_t s_odo;
static up_lights_t s_lights;
static up_calib_history_t s_calib;
static bool s_calib_dirty;
static uint16_t s_errors;

/* Current limit of both strips together (ADR 0012). Low enough for a USB port on the
   bench; to be raised once the power supply on the scooter is decided. */
#define LIMIT_MA 400

/*
 * What the ride task renders: the link task fills the scene that is not in use
 * and hands it over (s_scene_next, s_scene_flags); the ride task takes it at the
 * start of a frame and reports it in s_scene_used. Pointers guarded by s_lock.
 */
static render_scene_t s_scenes[2];
static const render_scene_t *s_scene_next, *s_scene_used;
static uint8_t s_scene_flags;      /* layout_flags that belong to s_scene_next */
static bool s_scene_dirty = true;  /* link task only */

/* Frame timing of the ride task since the last log line, guarded by s_lock */
static struct {
    uint32_t frames, missed;
    uint32_t period_us;                   /* frame clock */
    uint32_t period_min, period_max;      /* measured between two frame starts, µs */
    uint32_t work_sum, work_max;          /* tick → both transfers started, µs */
    float current_max, limit_min;         /* estimated current (mA), strongest dimming by the limit */
    uint32_t busy_sum, busy_max;          /* tick → both transfers finished, µs */
} s_frame;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* ---- ride task ---------------------------------------------------------------- */

/* Frame period for a frame of this size: transfer time plus a margin for starting the
   transfers and for the render step, in steps of 50 µs */
#define FRAME_MARGIN_US 150u

static uint32_t frame_period_us(size_t bytes)
{
    uint32_t us = (uint32_t)((uint64_t)bytes * 8u * 1000000u / STRIPS_SPI_HZ) + FRAME_MARGIN_US;
    return (us + 49u) / 50u * 50u;
}

static void ride_task(void *arg)
{
    (void)arg;
    static sk9822_led_t leds[2][SK9822_MAX_LEDS];
    static up_lights_t lights;
    render_state_t state = {0};
    uint32_t layout = UINT32_MAX, period_us = 0;
    int64_t last = 0;
    while (true) {
        uint32_t missed = strips_wait_tick();
        int64_t t0 = esp_timer_get_time();
        int32_t counts = encoder_read();     /* fixed point of the frame: right after the tick */
        uint32_t now = (uint32_t)(t0 / 1000);
        LOCK();
        odo_update(&s_odo, counts, now);
        up_lights_update(&s_lights, now, odo_speed_mm_s(&s_odo), odo_total_mm(&s_odo));
        int64_t position_um = s_odo.pos_nm / 1000;
        lights = s_lights;
        const render_scene_t *scene = s_scene_next;
        unsigned flags = s_scene_flags;
        s_scene_used = scene;
        UNLOCK();

        up_lights_out_t ends;
        up_lights_output(&lights, &ends);
        render_frame(scene, &state, position_um, &ends, leds[UP_SIDE_LEFT], leds[UP_SIDE_RIGHT]);
        unsigned n = render_scene_leds(scene);
        size_t bytes = SK9822_FRAME_BYTES(n);
        /* the arrays run from the rear to the front */
        sk9822_encode(strips_buffer(STRIP_LEFT), leds[UP_SIDE_LEFT], n, (flags & UP_LAYOUT_LEFT_DATA_FRONT) != 0);
        sk9822_encode(strips_buffer(STRIP_RIGHT), leds[UP_SIDE_RIGHT], n, (flags & UP_LAYOUT_RIGHT_DATA_FRONT) != 0);
        strips_start(bytes);
        uint32_t work = (uint32_t)(esp_timer_get_time() - t0);
        strips_wait();
        uint32_t busy = (uint32_t)(esp_timer_get_time() - t0);

        bool new_layout = n != layout;
        LOCK();
        s_frame.frames++;
        s_frame.missed += missed;
        s_frame.period_us = period_us;
        if (last != 0 && !new_layout) {
            uint32_t period = (uint32_t)(t0 - last);
            if (s_frame.period_min == 0 || period < s_frame.period_min) {
                s_frame.period_min = period;
            }
            if (period > s_frame.period_max) {
                s_frame.period_max = period;
            }
        }
        s_frame.work_sum += work;
        if (work > s_frame.work_max) {
            s_frame.work_max = work;
        }
        s_frame.busy_sum += busy;
        if (busy > s_frame.busy_max) {
            s_frame.busy_max = busy;
        }
        if (state.current_ma > s_frame.current_max) {
            s_frame.current_max = state.current_ma;
        }
        if (s_frame.frames == 1 || state.limit_factor < s_frame.limit_min) {
            s_frame.limit_min = state.limit_factor;
        }
        UNLOCK();
        last = t0;
        if (new_layout) {    /* the frame clock follows the frame size */
            layout = n;
            period_us = frame_period_us(bytes);
            strips_set_period(period_us);
            last = 0;
        }
    }
}

/* ---- storage task ------------------------------------------------------------- */

static void storage_task(void *arg)
{
    (void)arg;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(100));
        odo_record_t rec;
        LOCK();
        bool due = odo_save_due(&s_odo, &rec);
        UNLOCK();
        if (due) {
            bool ok = storage_save_odometer(&rec);
            LOCK();
            odo_saved(&s_odo, &rec);     /* also after an error: no retry on every pass */
            s_errors = (uint16_t)(ok ? s_errors & ~UP_ERR_ODO_STORAGE : s_errors | UP_ERR_ODO_STORAGE);
            UNLOCK();
            ESP_LOGI(TAG, "odometer %s: %" PRIu64 " mm total, write %" PRIu32, ok ? "saved" : "NOT saved", rec.total_mm, rec.writes);
        }
        static up_calib_history_t calib;     /* 208 bytes, not on the stack */
        LOCK();
        bool dirty = s_calib_dirty;
        s_calib_dirty = false;
        calib = s_calib;
        UNLOCK();
        if (dirty) {
            bool ok = storage_save_calibration(&calib);
            LOCK();
            s_errors = (uint16_t)(ok ? s_errors & ~UP_ERR_CFG_STORAGE : s_errors | UP_ERR_CFG_STORAGE);
            UNLOCK();
            ESP_LOGI(TAG, "calibration %s: %" PRIu32 " nm per count", ok ? "saved" : "NOT saved", calib.nm_per_count);
        }
    }
}

/* ---- scene (link task) ---------------------------------------------------------- */

static void scene_build(render_scene_t *sc)
{
    static ps_preset_t pattern;   /* ~12 KB, not on the stack */
    if (!preset_cfg_pattern(&pattern)) {
        pattern.segment_count = 0;   /* dark */
    }
    render_scene_set_pattern(sc, pattern.segments, pattern.segment_count);
    const preset_cfg_settings_t *set = preset_cfg_settings();
    up_overlay_t overlay = preset_cfg_overlay();
    render_scene_set_strip(sc, set->main_leds, set->front_leds, set->rear_leds, &overlay, set->brightness, LIMIT_MA);
}

/* Builds the scene again after a change and waits until the ride task uses it (one frame) */
static void scene_update(void)
{
    if (!s_scene_dirty) {
        return;
    }
    s_scene_dirty = false;
    render_scene_t *sc = s_scene_next == &s_scenes[0] ? &s_scenes[1] : &s_scenes[0];
    scene_build(sc);
    LOCK();
    s_scene_next = sc;
    s_scene_flags = preset_cfg_settings()->layout_flags;
    UNLOCK();
    for (int i = 0; i < 50; i++) {
        LOCK();
        bool used = s_scene_used == sc;
        UNLOCK();
        if (used) {
            break;
        }
        vTaskDelay(1);
    }
}

/* The preset store, plus: every change reaches the strip */
static ps_result_t st_put(void *ctx, uint8_t cat, uint8_t slot, uint16_t base_rev, const ps_preset_t *p, uint16_t *new_rev)
{
    s_scene_dirty = true;
    return preset_cfg_store.put(ctx, cat, slot, base_rev, p, new_rev);
}

static ps_result_t st_del(void *ctx, uint8_t cat, uint8_t slot)
{
    s_scene_dirty = true;
    return preset_cfg_store.del(ctx, cat, slot);
}

static ps_result_t st_preview(void *ctx, uint8_t cat, const ps_preset_t *p)
{
    s_scene_dirty = true;
    return preset_cfg_store.preview(ctx, cat, p);
}

static preset_store_t s_store;

/* ---- link backend (link task) --------------------------------------------------- */

static void be_write(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    uart_write_bytes(LINK_PORT, data, len);
}

static void be_status(void *ctx, up_status_t *o)
{
    (void)ctx;
    memset(o, 0, sizeof(*o));
    o->active_pattern = preset_cfg_active(UP_CAT_PATTERN);
    bool cfg_failed = preset_cfg_failed();
    LOCK();
    o->speed_mm_s = odo_speed_mm_s(&s_odo);
    o->trip_m = odo_trip_m(&s_odo);
    o->total_m = odo_total_m(&s_odo);
    o->total_mm = odo_total_mm(&s_odo);
    o->position_mm = odo_position_mm(&s_odo);
    o->error_bits = (uint16_t)(s_errors | (cfg_failed ? UP_ERR_CFG_STORAGE : 0));
    o->nvs_writes = s_odo.writes;
    o->lights = up_lights_status(&s_lights);
    UNLOCK();
}

static void be_settings(void *ctx, up_settings_t *o)
{
    (void)ctx;
    memset(o, 0, sizeof(*o));
    const preset_cfg_settings_t *set = preset_cfg_settings();
    o->global_brightness = set->brightness;
    o->overlay = preset_cfg_overlay();
    o->active_pattern = preset_cfg_active(UP_CAT_PATTERN);
    o->active_overlay = preset_cfg_active(UP_CAT_OVERLAY);
    o->preset_list_rev = preset_cfg_store.list_rev(NULL);
    o->main_leds = set->main_leds;
    o->front_leds = set->front_leds;
    o->rear_leds = set->rear_leds;
    o->layout_flags = set->layout_flags;
    LOCK();
    o->light_on = s_lights.light_on ? 1 : 0;
    o->light_brightness = s_lights.light_brightness;
    o->brake_flags = s_lights.brake_enabled ? 1 : 0;
    o->brake_threshold = s_lights.brake_threshold;
    UNLOCK();
}

static uint8_t ack_of(ps_result_t r)
{
    switch (r) {
    case PS_OK:        return UP_ACK_OK;
    case PS_CONFLICT:  return UP_ACK_CONFLICT;
    case PS_READ_ONLY: return UP_ACK_READ_ONLY;
    case PS_FULL:      return UP_ACK_NO_FREE_SLOT;
    case PS_NO_SLOT:
    case PS_NOT_FOUND: return UP_ACK_NOT_FOUND;
    default:           return UP_ACK_INVALID;
    }
}

static uint8_t be_command(void *ctx, const up_msg_t *m)
{
    (void)ctx;
    uint8_t ack = UP_ACK_OK;
    uint32_t now = now_ms();
    preset_cfg_settings_t set = *preset_cfg_settings();
    switch (m->type) {
    case UP_CMD_SET_BRIGHTNESS:
        if (m->u.u8 > 100) {
            return UP_ACK_INVALID;
        }
        set.brightness = m->u.u8;
        preset_cfg_set_settings(&set);
        s_scene_dirty = true;
        break;
    case UP_CMD_SET_OVERLAY: {
        uint8_t slot;
        s_scene_dirty = true;
        return ack_of(preset_cfg_dash_set_overlay(&m->u.overlay, &slot));
    }
    case UP_CMD_SELECT_PRESET:
        s_scene_dirty = true;
        return ack_of(preset_cfg_select(m->u.preset_ref.category, m->u.preset_ref.slot));
    case UP_CMD_SET_STRIP_LAYOUT: {
        uint8_t n = m->u.strip_layout.main_leds, f = m->u.strip_layout.front_leds, r = m->u.strip_layout.rear_leds;
        if (n < UP_STRIP_MAIN_MIN || n > UP_STRIP_MAIN_MAX || f > UP_STRIP_END_MAX || r > UP_STRIP_END_MAX) {
            return UP_ACK_INVALID;
        }
        set.main_leds = n;
        set.front_leds = f;
        set.rear_leds = r;
        set.layout_flags = m->u.strip_layout.layout_flags;
        preset_cfg_set_settings(&set);
        s_scene_dirty = true;
        break;
    }
    case UP_CMD_SET_SIGNAL:
        if (m->u.u8 > UP_SIGNAL_HAZARD) {
            return UP_ACK_INVALID;
        }
        /* fall through */
    case UP_CMD_RESET_TRIP:
    case UP_CMD_SAVE_ODOMETER:
    case UP_CMD_CALIB_START:
    case UP_CMD_CALIB_STOP:
    case UP_CMD_CALIB_APPLY:
    case UP_CMD_CALIB_DISCARD:
    case UP_CMD_SET_LIGHT:
    case UP_CMD_SET_LIGHT_SETTINGS:
        LOCK();
        switch (m->type) {
        case UP_CMD_SET_SIGNAL:     up_lights_set_signal(&s_lights, m->u.u8, now, odo_total_mm(&s_odo)); break;
        case UP_CMD_RESET_TRIP:     odo_reset_trip(&s_odo); break;
        case UP_CMD_SAVE_ODOMETER:  odo_request_save(&s_odo); break;
        case UP_CMD_CALIB_START:    odo_calib_start(&s_odo); break;
        case UP_CMD_CALIB_STOP:     odo_calib_stop(&s_odo); break;
        case UP_CMD_CALIB_DISCARD:  odo_calib_discard(&s_odo); break;
        case UP_CMD_CALIB_APPLY:
            if (odo_calib_apply(&s_odo, m->u.calib_apply.ref_cm, m->u.calib_apply.timestamp, &s_calib)) {
                s_calib_dirty = true;
            } else {
                ack = UP_ACK_INVALID;
            }
            break;
        case UP_CMD_SET_LIGHT:      up_lights_set_light(&s_lights, m->u.u8 != 0, now); break;
        default:                    /* the light settings are clamped to their ranges */
            up_lights_set_settings(&s_lights, m->u.light_settings.brightness, m->u.light_settings.brake_flags & 1,
                                   m->u.light_settings.brake_threshold);
            set.light_brightness = s_lights.light_brightness;
            set.brake_enabled = s_lights.brake_enabled ? 1 : 0;
            set.brake_threshold = s_lights.brake_threshold;
            break;
        }
        UNLOCK();
        preset_cfg_set_settings(&set);   /* only the light settings can differ; switching states are not stored */
        break;
    default:
        return UP_ACK_UNKNOWN;
    }
    return ack;
}

static bool be_calib_status(void *ctx, up_calib_status_t *o)
{
    (void)ctx;
    LOCK();
    bool active = odo_calib_status(&s_odo, o);
    UNLOCK();
    return active;
}

static void be_calib_history(void *ctx, up_calib_history_t *o)
{
    (void)ctx;
    LOCK();
    *o = s_calib;
    UNLOCK();
}

static const core_link_backend_t k_backend = {
    .write = be_write,
    .get_status = be_status,
    .get_settings = be_settings,
    .store = &s_store,
    .command = be_command,
    .get_calib_status = be_calib_status,
    .get_calib_history = be_calib_history,
};

static void link_task(void *arg)
{
    (void)arg;
    static uint8_t buf[256];
    uint32_t next_log = now_ms() + 10000;
    while (true) {
        int n = uart_read_bytes(LINK_PORT, buf, sizeof(buf), pdMS_TO_TICKS(LINK_STEP_MS));
        uint32_t now = now_ms();
        if (n > 0) {
            core_link_rx(buf, (size_t)n, now);
        }
        core_link_poll(now);
        scene_update();
        if (preset_cfg_poll(now)) {     /* 2 s after the last change (ADR 0012) */
            ESP_LOGI(TAG, "settings %s", preset_cfg_failed() ? "NOT saved" : "saved");
        }
        if ((int32_t)(now - next_log) >= 0) {
            next_log = now + 10000;
            up_status_t st;
            be_status(NULL, &st);
            ESP_LOGI(TAG, "%" PRIu32 " m total, trip %" PRIu32 " m, position %" PRId32 " mm, %d mm/s, errors 0x%04x", st.total_m,
                     st.trip_m, (int32_t)st.position_mm, st.speed_mm_s, st.error_bits);
            LOCK();
            __typeof__(s_frame) f = s_frame;
            memset(&s_frame, 0, sizeof(s_frame));
            UNLOCK();
            if (f.frames) {
                ESP_LOGI(TAG, "frames: %" PRIu32 " in 10 s, clock %" PRIu32 " us, period %" PRIu32 "-%" PRIu32 " us, start after avg %" PRIu32
                              " max %" PRIu32 " us, done after avg %" PRIu32 " max %" PRIu32 " us, %" PRIu32 " ticks missed",
                         f.frames, f.period_us, f.period_min, f.period_max, f.work_sum / f.frames, f.work_max, f.busy_sum / f.frames,
                         f.busy_max, f.missed);
                ESP_LOGI(TAG, "strips: up to %d mA estimated, limit %d mA, pattern dimmed to %d %% at most", (int)f.current_max, LIMIT_MA,
                         (int)(f.limit_min * 100.0f + 0.5f));
            }
        }
    }
}

void app_main(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    ESP_LOGI(TAG, "core on ESP32-S3 v%d.%d", chip.revision / 100, chip.revision % 100);

    s_errors = storage_init();
    odo_record_t rec;
    bool have_rec = storage_load_odometer(&rec);
    if (!storage_load_calibration(&s_calib)) {
        memset(&s_calib, 0, sizeof(s_calib));
        s_calib.nm_per_count = ODO_NM_PER_COUNT_DEFAULT;
    }
    uint32_t now = now_ms();
    odo_init(&s_odo, have_rec ? &rec : NULL, s_calib.nm_per_count, now);
    up_lights_init(&s_lights, now);
    static const preset_cfg_kv_t kv = {NULL, storage_preset_read, storage_preset_write};
    preset_cfg_init(&kv);
    const preset_cfg_settings_t *set = preset_cfg_settings();
    up_lights_set_settings(&s_lights, set->light_brightness, set->brake_enabled != 0, set->brake_threshold);
    ESP_LOGI(TAG, "odometer: %" PRIu32 " m total, trip %" PRIu32 " m, %" PRIu32 " writes%s; %" PRIu32 " nm per count", odo_total_m(&s_odo),
             odo_trip_m(&s_odo), s_odo.writes, have_rec ? "" : " (no record yet)", s_calib.nm_per_count);

    ESP_LOGI(TAG, "settings: brightness %d %%, pattern slot %d, overlay slot %d, %d + %d + %d LEDs", set->brightness,
             preset_cfg_active(UP_CAT_PATTERN), preset_cfg_active(UP_CAT_OVERLAY), set->rear_leds, set->main_leds, set->front_leds);
    s_store = preset_cfg_store;
    s_store.put = st_put;
    s_store.del = st_del;
    s_store.preview = st_preview;
    scene_build(&s_scenes[0]);
    s_scene_next = &s_scenes[0];
    s_scene_flags = set->layout_flags;
    s_scene_dirty = false;

    encoder_init();
    strips_init();

    uart_config_t cfg = {
        .baud_rate = LINK_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    /* TX buffer for a whole preset burst (~13 KB), so writing never blocks long */
    ESP_ERROR_CHECK(uart_driver_install(LINK_PORT, 2048, 16384, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(LINK_PORT, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(LINK_PORT, PIN_UART_TX, PIN_UART_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    core_link_init(&k_backend);
    ESP_LOGI(TAG, "encoder on GPIO%d/%d, link on UART1 (TX GPIO%d, RX GPIO%d)", PIN_ENCODER_A, PIN_ENCODER_B, PIN_UART_TX, PIN_UART_RX);
    ESP_LOGI(TAG, "strips: left data/clock GPIO%d/%d, right GPIO%d/%d, %d MHz", PIN_LEFT_DATA, PIN_LEFT_CLOCK, PIN_RIGHT_DATA,
             PIN_RIGHT_CLOCK, STRIPS_SPI_HZ / 1000000);

    xTaskCreatePinnedToCore(ride_task, "ride", 4096, NULL, 20, NULL, 1);
    xTaskCreatePinnedToCore(link_task, "link", 8192, NULL, 10, NULL, 0);
    xTaskCreatePinnedToCore(storage_task, "storage", 4096, NULL, 2, NULL, 0);
}
