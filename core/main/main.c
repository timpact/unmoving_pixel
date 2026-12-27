/*
 * core firmware for the ESP32-S3 (N16R8), ADR 0020.
 *
 * Step 1: encoder → distance, speed and calibration (core/app/odometer.c),
 * odometer in NVS (ADR 0009), end light logic (common/src/up_lights.c) and the
 * UART link to the dash (core/app/core_link.c). Presets and LED settings are
 * still kept in RAM, the strips are not driven yet.
 *
 * Tasks:
 *   ride     1 kHz, CPU 1: encoder, odometer, lights (later: render loop)
 *   link     CPU 0: UART1, protocol, commands
 *   storage  CPU 0, low priority: flash writes, so they never delay the others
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
#include "preset_ram.h"
#include "storage.h"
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

/* LED settings: only used by the link task until the strips are driven */
static struct {
    uint8_t brightness;
    uint8_t main_leds, front_leds, rear_leds, layout_flags;
} s_led = {50, UP_STRIP_MAIN_DEF, UP_STRIP_END_DEF, UP_STRIP_END_DEF, 0};

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* ---- ride task ---------------------------------------------------------------- */

static void ride_task(void *arg)
{
    (void)arg;
    TickType_t wake = xTaskGetTickCount();
    while (true) {
        vTaskDelayUntil(&wake, 1);
        int32_t counts = encoder_read();
        uint32_t now = now_ms();
        LOCK();
        odo_update(&s_odo, counts, now);
        up_lights_update(&s_lights, now, odo_speed_mm_s(&s_odo), odo_total_mm(&s_odo));
        UNLOCK();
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
    o->active_pattern = preset_ram_active(UP_CAT_PATTERN);
    LOCK();
    o->speed_mm_s = odo_speed_mm_s(&s_odo);
    o->trip_m = odo_trip_m(&s_odo);
    o->total_m = odo_total_m(&s_odo);
    o->total_mm = odo_total_mm(&s_odo);
    o->position_mm = odo_position_mm(&s_odo);
    o->error_bits = s_errors;
    o->nvs_writes = s_odo.writes;
    o->lights = up_lights_status(&s_lights);
    UNLOCK();
}

static void be_settings(void *ctx, up_settings_t *o)
{
    (void)ctx;
    memset(o, 0, sizeof(*o));
    o->global_brightness = s_led.brightness;
    o->overlay = preset_ram_overlay();
    o->active_pattern = preset_ram_active(UP_CAT_PATTERN);
    o->active_overlay = preset_ram_active(UP_CAT_OVERLAY);
    o->preset_list_rev = preset_ram_store.list_rev(NULL);
    o->main_leds = s_led.main_leds;
    o->front_leds = s_led.front_leds;
    o->rear_leds = s_led.rear_leds;
    o->layout_flags = s_led.layout_flags;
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
    switch (m->type) {
    case UP_CMD_SET_BRIGHTNESS:
        if (m->u.u8 > 100) {
            return UP_ACK_INVALID;
        }
        s_led.brightness = m->u.u8;
        break;
    case UP_CMD_SET_OVERLAY: {
        uint8_t slot;
        return ack_of(preset_ram_dash_set_overlay(&m->u.overlay, &slot));
    }
    case UP_CMD_SELECT_PRESET:
        return ack_of(preset_ram_select(m->u.preset_ref.category, m->u.preset_ref.slot));
    case UP_CMD_SET_STRIP_LAYOUT: {
        uint8_t n = m->u.strip_layout.main_leds, f = m->u.strip_layout.front_leds, r = m->u.strip_layout.rear_leds;
        if (n < UP_STRIP_MAIN_MIN || n > UP_STRIP_MAIN_MAX || f > UP_STRIP_END_MAX || r > UP_STRIP_END_MAX) {
            return UP_ACK_INVALID;
        }
        s_led.main_leds = n;
        s_led.front_leds = f;
        s_led.rear_leds = r;
        s_led.layout_flags = m->u.strip_layout.layout_flags & (UP_LAYOUT_LEFT_DATA_FRONT | UP_LAYOUT_RIGHT_DATA_FRONT);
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
            break;
        }
        UNLOCK();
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
    .store = &preset_ram_store,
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
        if ((int32_t)(now - next_log) >= 0) {
            next_log = now + 10000;
            up_status_t st;
            be_status(NULL, &st);
            ESP_LOGI(TAG, "%" PRIu32 " m total, trip %" PRIu32 " m, position %" PRId32 " mm, %d mm/s, errors 0x%04x", st.total_m,
                     st.trip_m, (int32_t)st.position_mm, st.speed_mm_s, st.error_bits);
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
    preset_ram_init();
    ESP_LOGI(TAG, "odometer: %" PRIu32 " m total, trip %" PRIu32 " m, %" PRIu32 " writes%s; %" PRIu32 " nm per count", odo_total_m(&s_odo),
             odo_trip_m(&s_odo), s_odo.writes, have_rec ? "" : " (no record yet)", s_calib.nm_per_count);

    encoder_init();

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

    xTaskCreatePinnedToCore(ride_task, "ride", 4096, NULL, 20, NULL, 1);
    xTaskCreatePinnedToCore(link_task, "link", 8192, NULL, 10, NULL, 0);
    xTaskCreatePinnedToCore(storage_task, "storage", 4096, NULL, 2, NULL, 0);
}
