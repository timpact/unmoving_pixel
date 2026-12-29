/* SPI output to the two strips and the frame clock, see strips.h. */
#include "strips.h"

#include "driver/gptimer.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pins.h"
#include "sk9822.h"

static spi_device_handle_t s_dev[2];
static spi_transaction_t s_trans[2];
static uint8_t *s_buf[2];
static gptimer_handle_t s_timer;
static TaskHandle_t s_task;

static bool IRAM_ATTR on_tick(gptimer_handle_t timer, const gptimer_alarm_event_data_t *edata, void *ctx)
{
    (void)timer;
    (void)edata;
    (void)ctx;
    BaseType_t woken = pdFALSE;
    if (s_task) {
        vTaskNotifyGiveFromISR(s_task, &woken);
    }
    return woken == pdTRUE;
}

static void bus_init(int side, spi_host_device_t host, int data, int clock)
{
    spi_bus_config_t bus = {
        .mosi_io_num = data,
        .miso_io_num = -1,
        .sclk_io_num = clock,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = SK9822_FRAME_MAX,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(host, &bus, SPI_DMA_CH_AUTO));
    /* SK9822 reads the data on the rising clock edge, clock idle low: mode 0 */
    spi_device_interface_config_t dev = {
        .clock_speed_hz = STRIPS_SPI_HZ,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 1,
    };
    ESP_ERROR_CHECK(spi_bus_add_device(host, &dev, &s_dev[side]));
    s_buf[side] = heap_caps_calloc(1, (SK9822_FRAME_MAX + 3) & ~3u, MALLOC_CAP_DMA);
    ESP_ERROR_CHECK(s_buf[side] ? ESP_OK : ESP_ERR_NO_MEM);
    s_trans[side].tx_buffer = s_buf[side];
}

void strips_init(void)
{
    bus_init(STRIP_LEFT, SPI2_HOST, PIN_LEFT_DATA, PIN_LEFT_CLOCK);
    bus_init(STRIP_RIGHT, SPI3_HOST, PIN_RIGHT_DATA, PIN_RIGHT_CLOCK);

    gptimer_config_t cfg = {.clk_src = GPTIMER_CLK_SRC_DEFAULT, .direction = GPTIMER_COUNT_UP, .resolution_hz = 1000000};
    ESP_ERROR_CHECK(gptimer_new_timer(&cfg, &s_timer));
    gptimer_event_callbacks_t cbs = {.on_alarm = on_tick};
    ESP_ERROR_CHECK(gptimer_register_event_callbacks(s_timer, &cbs, NULL));
    ESP_ERROR_CHECK(gptimer_enable(s_timer));
    strips_set_period(1000);
    ESP_ERROR_CHECK(gptimer_start(s_timer));
}

uint8_t *strips_buffer(int side)
{
    return s_buf[side];
}

void strips_start(size_t bytes)
{
    for (int i = 0; i < 2; i++) {
        s_trans[i].length = bytes * 8;
        ESP_ERROR_CHECK(spi_device_queue_trans(s_dev[i], &s_trans[i], portMAX_DELAY));
    }
}

void strips_wait(void)
{
    for (int i = 0; i < 2; i++) {
        spi_transaction_t *done;
        ESP_ERROR_CHECK(spi_device_get_trans_result(s_dev[i], &done, portMAX_DELAY));
    }
}

void strips_set_period(uint32_t period_us)
{
    gptimer_alarm_config_t alarm = {.alarm_count = period_us, .reload_count = 0, .flags.auto_reload_on_alarm = true};
    ESP_ERROR_CHECK(gptimer_set_raw_count(s_timer, 0));
    ESP_ERROR_CHECK(gptimer_set_alarm_action(s_timer, &alarm));
}

uint32_t strips_wait_tick(void)
{
    s_task = xTaskGetCurrentTaskHandle();
    return ulTaskNotifyTake(pdTRUE, portMAX_DELAY) - 1;
}
