/* Flash storage of core, see storage.h. Blobs are little-endian with a version byte. */
#include "storage.h"

#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "storage";

#define ODO_VERSION   1
#define ODO_SIZE      21
#define CALIB_VERSION 1
#define CALIB_SIZE    (6 + 20 * UP_CALIB_HISTORY_MAX)

static nvs_handle_t s_odo, s_calib, s_preset;
static bool s_odo_ok, s_calib_ok, s_preset_ok;

static void put(uint8_t **p, uint64_t v, int bytes)
{
    for (int i = 0; i < bytes; i++) {
        *(*p)++ = (uint8_t)(v >> (8 * i));
    }
}

static uint64_t get(const uint8_t **p, int bytes)
{
    uint64_t v = 0;
    for (int i = 0; i < bytes; i++) {
        v |= (uint64_t)*(*p)++ << (8 * i);
    }
    return v;
}

uint16_t storage_init(void)
{
    /* No automatic erase on errors: it would delete the odometer. */
    esp_err_t e = nvs_flash_init();
    if (e == ESP_OK) {
        e = nvs_open("odo", NVS_READWRITE, &s_odo);
    }
    s_odo_ok = e == ESP_OK;
    if (!s_odo_ok) {
        ESP_LOGE(TAG, "odometer storage (nvs): %s", esp_err_to_name(e));
    }
    e = nvs_flash_init_partition("cfg");
    if (e == ESP_OK) {
        e = nvs_open_from_partition("cfg", "calib", NVS_READWRITE, &s_calib);
    }
    s_calib_ok = e == ESP_OK;
    if (e == ESP_OK) {
        e = nvs_open_from_partition("cfg", "preset", NVS_READWRITE, &s_preset);
        s_preset_ok = e == ESP_OK;
    }
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "settings storage (cfg): %s", esp_err_to_name(e));
    }
    return (uint16_t)((s_odo_ok ? 0 : UP_ERR_ODO_STORAGE) | (s_calib_ok && s_preset_ok ? 0 : UP_ERR_CFG_STORAGE));
}

bool storage_load_odometer(odo_record_t *rec)
{
    uint8_t buf[ODO_SIZE];
    size_t len = sizeof(buf);
    if (!s_odo_ok || nvs_get_blob(s_odo, "rec", buf, &len) != ESP_OK || len != ODO_SIZE || buf[0] != ODO_VERSION) {
        return false;
    }
    const uint8_t *p = buf + 1;
    rec->total_mm = get(&p, 8);
    rec->trip_mm = get(&p, 8);
    rec->writes = (uint32_t)get(&p, 4);
    return true;
}

bool storage_save_odometer(const odo_record_t *rec)
{
    uint8_t buf[ODO_SIZE], *p = buf;
    put(&p, ODO_VERSION, 1);
    put(&p, rec->total_mm, 8);
    put(&p, rec->trip_mm, 8);
    put(&p, rec->writes, 4);
    return s_odo_ok && nvs_set_blob(s_odo, "rec", buf, sizeof(buf)) == ESP_OK && nvs_commit(s_odo) == ESP_OK;
}

bool storage_load_calibration(up_calib_history_t *h)
{
    uint8_t buf[CALIB_SIZE];
    size_t len = sizeof(buf);
    if (!s_calib_ok || nvs_get_blob(s_calib, "hist", buf, &len) != ESP_OK || len != CALIB_SIZE || buf[0] != CALIB_VERSION) {
        return false;
    }
    const uint8_t *p = buf + 1;
    memset(h, 0, sizeof(*h));
    h->nm_per_count = (uint32_t)get(&p, 4);
    h->count = (uint8_t)get(&p, 1);
    if (h->count > UP_CALIB_HISTORY_MAX || h->nm_per_count < ODO_NM_PER_COUNT_MIN || h->nm_per_count > ODO_NM_PER_COUNT_MAX) {
        return false;
    }
    for (int i = 0; i < UP_CALIB_HISTORY_MAX; i++) {
        up_calib_entry_t *e = &h->entries[i];
        e->timestamp = (uint32_t)get(&p, 4);
        e->total_m = (uint32_t)get(&p, 4);
        e->ref_cm = (uint32_t)get(&p, 4);
        e->counts = (uint32_t)get(&p, 4);
        e->nm_per_count = (uint32_t)get(&p, 4);
    }
    return true;
}

bool storage_save_calibration(const up_calib_history_t *h)
{
    uint8_t buf[CALIB_SIZE], *p = buf;
    put(&p, CALIB_VERSION, 1);
    put(&p, h->nm_per_count, 4);
    put(&p, h->count, 1);
    for (int i = 0; i < UP_CALIB_HISTORY_MAX; i++) {
        const up_calib_entry_t *e = &h->entries[i];
        put(&p, e->timestamp, 4);
        put(&p, e->total_m, 4);
        put(&p, e->ref_cm, 4);
        put(&p, e->counts, 4);
        put(&p, e->nm_per_count, 4);
    }
    return s_calib_ok && nvs_set_blob(s_calib, "hist", buf, sizeof(buf)) == ESP_OK && nvs_commit(s_calib) == ESP_OK;
}

int storage_preset_read(void *ctx, const char *key, uint8_t *buf, size_t max)
{
    (void)ctx;
    size_t len = max;
    if (!s_preset_ok || nvs_get_blob(s_preset, key, buf, &len) != ESP_OK) {
        return -1;
    }
    return (int)len;
}

bool storage_preset_write(void *ctx, const char *key, const uint8_t *buf, size_t len)
{
    (void)ctx;
    return s_preset_ok && nvs_set_blob(s_preset, key, buf, len) == ESP_OK && nvs_commit(s_preset) == ESP_OK;
}
