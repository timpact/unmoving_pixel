/*
 * Link responder (ADR 0004, 0006): runs the core side of the UART protocol
 * (core/app/core_link.c) on the S3 with the simulated ride of the PC simulator
 * (dash/sim/sim_core.c) and presets in RAM (dash/app/preset_ram.c). The dash
 * with DASH_DEMO_CORE off then talks to real hardware before the core firmware
 * exists.
 *
 * UART1: GPIO17 TX → dash GPIO33, GPIO18 RX ← dash GPIO31, GND to GND.
 */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "core_link.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "preset_ram.h"
#include "sim_core.h"
#include "up_lights.h"

static const char *TAG = "responder";

#define PORT    UART_NUM_1
#define PIN_TX  17
#define PIN_RX  18
#define BAUD    115200
#define STEP_MS 5

/* ---- calendar helpers used by sim_core (normally in dash/ui/ui.c, LVGL) ---- */

static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

uint32_t ui_make_time(int year, int month, int day, int hour, int minute)
{
    return (uint32_t)(days_from_civil(year, month, day) * 86400 + hour * 3600 + minute * 60);
}

void ui_fmt_datetime(char *buf, size_t len, uint32_t t)
{
    snprintf(buf, len, "%" PRIu32 " s", t);
}

/* ---- core backend on top of the simulated core ------------------------------ */

static ui_model_t s_m;

static void refresh(void)
{
    sim_core_fill_model(&s_m);
}

static void be_write(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    uart_write_bytes(PORT, data, len);
}

static void be_status(void *ctx, up_status_t *o)
{
    (void)ctx;
    refresh();
    memset(o, 0, sizeof(*o));
    o->speed_mm_s = s_m.speed_mm_s;
    o->trip_m = s_m.trip_m;
    o->total_m = s_m.total_m;
    sim_core_counters(&o->total_mm, &o->position_mm);
    o->active_pattern = s_m.active_pattern;
    o->battery_mv = s_m.battery_mv;
    o->lights = s_m.lights;
}

static void be_settings(void *ctx, up_settings_t *o)
{
    (void)ctx;
    refresh();
    memset(o, 0, sizeof(*o));
    o->global_brightness = s_m.global_brightness;
    o->overlay = s_m.overlay;
    o->active_pattern = s_m.active_pattern;
    o->active_overlay = s_m.active_overlay;
    o->preset_list_rev = preset_ram_store.list_rev(NULL);
    o->main_leds = s_m.main_leds;
    o->front_leds = s_m.front_leds;
    o->rear_leds = s_m.rear_leds;
    o->layout_flags = s_m.layout_flags;
    o->light_on = (s_m.lights & UP_LIGHTS_LIGHT_ON) ? 1 : 0;
    o->light_brightness = s_m.light_brightness;
    o->brake_flags = s_m.brake_enabled ? 1 : 0;
    o->brake_threshold = s_m.brake_threshold;
}

static uint8_t be_command(void *ctx, const up_msg_t *m)
{
    (void)ctx;
    const ui_actions_t *a = &sim_core_actions;
    switch (m->type) {
    case UP_CMD_SET_BRIGHTNESS:
        a->set_brightness(NULL, m->u.u8);
        return UP_ACK_OK;
    case UP_CMD_SET_OVERLAY:
        a->set_overlay(NULL, &m->u.overlay);
        refresh();
        return s_m.led_notice == UI_LED_NOTICE_NO_FREE_SLOT ? UP_ACK_NO_FREE_SLOT : UP_ACK_OK;
    case UP_CMD_SELECT_PRESET:
        a->select_preset(NULL, m->u.preset_ref.category, m->u.preset_ref.slot);
        return UP_ACK_OK;
    case UP_CMD_RESET_TRIP:
    case UP_CMD_SAVE_ODOMETER:
        return UP_ACK_OK;   /* not simulated */
    case UP_CMD_CALIB_START:
        a->calib_start(NULL);
        return UP_ACK_OK;
    case UP_CMD_CALIB_STOP:
        a->calib_stop(NULL);
        return UP_ACK_OK;
    case UP_CMD_CALIB_APPLY:
        if (m->u.calib_apply.timestamp != 0) {
            a->set_time(NULL, m->u.calib_apply.timestamp);
        }
        a->calib_apply(NULL, m->u.calib_apply.ref_cm);
        return UP_ACK_OK;
    case UP_CMD_CALIB_DISCARD:
        a->calib_discard(NULL);
        return UP_ACK_OK;
    case UP_CMD_SET_SIGNAL:
        a->set_signal(NULL, m->u.u8);
        return UP_ACK_OK;
    case UP_CMD_SET_LIGHT:
        a->set_light(NULL, m->u.u8 != 0);
        return UP_ACK_OK;
    case UP_CMD_SET_STRIP_LAYOUT:
        a->set_strip_layout(NULL, m->u.strip_layout.main_leds, m->u.strip_layout.front_leds,
                            m->u.strip_layout.rear_leds, m->u.strip_layout.layout_flags);
        return UP_ACK_OK;
    case UP_CMD_SET_LIGHT_SETTINGS:
        a->set_light_settings(NULL, m->u.light_settings.brightness, m->u.light_settings.brake_flags & 1,
                              m->u.light_settings.brake_threshold);
        return UP_ACK_OK;
    default:
        return UP_ACK_UNKNOWN;
    }
}

static bool be_calib_status(void *ctx, up_calib_status_t *o)
{
    (void)ctx;
    refresh();
    if (s_m.calib_state == UI_CALIB_IDLE) {
        return false;
    }
    o->state = s_m.calib_state;
    o->counts = s_m.calib_counts;
    o->distance_mm = s_m.calib_distance_mm;
    return true;
}

static void be_calib_history(void *ctx, up_calib_history_t *o)
{
    (void)ctx;
    refresh();
    memset(o, 0, sizeof(*o));
    o->nm_per_count = s_m.nm_per_count;
    o->count = s_m.calib_history_count;
    for (int i = 0; i < o->count; i++) {
        const ui_calib_entry_t *e = &s_m.calib_history[i];
        o->entries[i] = (up_calib_entry_t){e->timestamp, e->total_m, e->ref_cm, e->counts, e->nm_per_count};
    }
}

static const core_link_backend_t k_backend = {
    .ctx = NULL,
    .write = be_write,
    .get_status = be_status,
    .get_settings = be_settings,
    .store = &preset_ram_store,
    .command = be_command,
    .get_calib_status = be_calib_status,
    .get_calib_history = be_calib_history,
};

void app_main(void)
{
    uart_config_t cfg = {
        .baud_rate = BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    /* TX buffer for a whole preset burst (~13 KB), so writing never blocks long */
    ESP_ERROR_CHECK(uart_driver_install(PORT, 2048, 16384, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(PORT, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(PORT, PIN_TX, PIN_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    sim_options_t opt = {0};
    sim_core_init(&opt);
    core_link_init(&k_backend);
    ESP_LOGI(TAG, "core side of the link on UART1 (TX GPIO%d, RX GPIO%d), simulated ride", PIN_TX, PIN_RX);

    static uint8_t buf[256];
    uint32_t last = (uint32_t)(esp_timer_get_time() / 1000);
    uint32_t next_log = last + 10000;
    while (true) {
        int n = uart_read_bytes(PORT, buf, sizeof(buf), pdMS_TO_TICKS(STEP_MS));
        uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
        if (now != last) {
            sim_core_step(now - last);
            last = now;
        }
        if (n > 0) {
            core_link_rx(buf, (size_t)n, now);
        }
        core_link_poll(now);
        if ((int32_t)(now - next_log) >= 0) {
            next_log = now + 10000;
            refresh();
            ESP_LOGI(TAG, "running: %" PRIu32 " m total, %d mm/s", s_m.total_m, s_m.speed_mm_s);
        }
    }
}
