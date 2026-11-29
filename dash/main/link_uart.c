/* UART link to core on the dash, see link_uart.h. */
#include "link_uart.h"

#include "dash_state.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "link.h"

static const char *TAG = "link";

#define PORT      UART_NUM_1
#define PIN_TX    31
#define PIN_RX    33
#define BAUD      115200
#define RX_BUF    4096    /* a full pattern arrives as ~13 KB in ~1.1 s: read often */
#define TX_BUF    2048    /* largest command frame is 261 bytes */
#define POLL_MS   5

static void (*s_lock)(void);
static void (*s_unlock)(void);

static void uart_tx(void *ctx, const uint8_t *data, size_t len)
{
    (void)ctx;
    uart_write_bytes(PORT, data, len);   /* copies into the TX buffer */
}

static bool clock_now(void *ctx, uint32_t *t)
{
    (void)ctx;
    return dash_state_time(t);
}

static const link_io_t k_io = {NULL, uart_tx, clock_now};

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void link_task(void *arg)
{
    (void)arg;
    static uint8_t buf[256];
    bool was_up = false;
    while (true) {
        int n = uart_read_bytes(PORT, buf, sizeof(buf), pdMS_TO_TICKS(POLL_MS));
        s_lock();
        if (n > 0) {
            link_rx(buf, (size_t)n, now_ms());
        }
        link_poll(now_ms());
        bool up = link_up();
        s_unlock();
        if (up != was_up) {
            ESP_LOGI(TAG, "core %s", up ? "connected" : "not connected (no valid frame for 500 ms)");
            was_up = up;
        }
    }
}

esp_err_t link_uart_start(void (*lock)(void), void (*unlock)(void))
{
    s_lock = lock;
    s_unlock = unlock;
    uart_config_t cfg = {
        .baud_rate = BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    esp_err_t err = uart_driver_install(PORT, RX_BUF, TX_BUF, 0, NULL, 0);
    if (err == ESP_OK) err = uart_param_config(PORT, &cfg);
    if (err == ESP_OK) err = uart_set_pin(PORT, PIN_TX, PIN_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART1 not started: %s", esp_err_to_name(err));
        return err;
    }
    s_lock();
    link_init(&k_io);
    s_unlock();
    xTaskCreateWithCaps(link_task, "link", 4096, NULL, 6, NULL, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "UART1 to core: TX GPIO%d, RX GPIO%d, %d baud", PIN_TX, PIN_RX, BAUD);
    return ESP_OK;
}
