/* Quadrature encoder on the hardware pulse counter, see encoder.h. */
#include "encoder.h"

#include "driver/gpio.h"
#include "driver/pulse_cnt.h"
#include "esp_err.h"
#include "pins.h"

/* The counter has 16 bits: the driver accumulates the overflows at these limits */
#define LIMIT 30000

static pcnt_unit_handle_t s_unit;
static int s_last;

void encoder_init(void)
{
    pcnt_unit_config_t unit = {.high_limit = LIMIT, .low_limit = -LIMIT, .flags.accum_count = true};
    ESP_ERROR_CHECK(pcnt_new_unit(&unit, &s_unit));
    pcnt_glitch_filter_config_t filter = {.max_glitch_ns = 1000};
    ESP_ERROR_CHECK(pcnt_unit_set_glitch_filter(s_unit, &filter));

    int a = ENCODER_REVERSE ? PIN_ENCODER_B : PIN_ENCODER_A;
    int b = ENCODER_REVERSE ? PIN_ENCODER_A : PIN_ENCODER_B;
    pcnt_chan_config_t cfg_a = {.edge_gpio_num = a, .level_gpio_num = b};
    pcnt_chan_config_t cfg_b = {.edge_gpio_num = b, .level_gpio_num = a};
    pcnt_channel_handle_t chan_a, chan_b;
    ESP_ERROR_CHECK(pcnt_new_channel(s_unit, &cfg_a, &chan_a));
    ESP_ERROR_CHECK(pcnt_new_channel(s_unit, &cfg_b, &chan_b));
    /* x4: both edges of both signals; A leads B when moving forward */
    ESP_ERROR_CHECK(pcnt_channel_set_edge_action(chan_a, PCNT_CHANNEL_EDGE_ACTION_INCREASE, PCNT_CHANNEL_EDGE_ACTION_DECREASE));
    ESP_ERROR_CHECK(pcnt_channel_set_level_action(chan_a, PCNT_CHANNEL_LEVEL_ACTION_INVERSE, PCNT_CHANNEL_LEVEL_ACTION_KEEP));
    ESP_ERROR_CHECK(pcnt_channel_set_edge_action(chan_b, PCNT_CHANNEL_EDGE_ACTION_DECREASE, PCNT_CHANNEL_EDGE_ACTION_INCREASE));
    ESP_ERROR_CHECK(pcnt_channel_set_level_action(chan_b, PCNT_CHANNEL_LEVEL_ACTION_INVERSE, PCNT_CHANNEL_LEVEL_ACTION_KEEP));
    ESP_ERROR_CHECK(pcnt_unit_add_watch_point(s_unit, LIMIT));
    ESP_ERROR_CHECK(pcnt_unit_add_watch_point(s_unit, -LIMIT));

    /* open-collector outputs: the internal pull-ups (~45 kΩ) only help the external 1–4.7 kΩ ones */
    gpio_set_pull_mode(PIN_ENCODER_A, GPIO_PULLUP_ONLY);
    gpio_set_pull_mode(PIN_ENCODER_B, GPIO_PULLUP_ONLY);

    ESP_ERROR_CHECK(pcnt_unit_enable(s_unit));
    ESP_ERROR_CHECK(pcnt_unit_clear_count(s_unit));
    ESP_ERROR_CHECK(pcnt_unit_start(s_unit));
}

int32_t encoder_read(void)
{
    int now = 0;
    pcnt_unit_get_count(s_unit, &now);
    int32_t delta = (int32_t)((uint32_t)now - (uint32_t)s_last);
    s_last = now;
    return delta;
}
