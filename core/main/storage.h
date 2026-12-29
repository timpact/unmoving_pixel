/*
 * Flash storage of core: odometer record in the NVS partition `nvs` (ADR 0009),
 * calibration factor and history (ADR 0014) and the presets and LED settings
 * (namespace `preset`, core/app/preset_cfg.c) in the NVS partition `cfg`.
 * Writing blocks for milliseconds: never call from the ride task.
 */
#ifndef CORE_STORAGE_H
#define CORE_STORAGE_H

#include <stdbool.h>
#include <stddef.h>

#include "odometer.h"
#include "up_proto.h"

/* returns UP_ERR_* bits for partitions that cannot be used */
uint16_t storage_init(void);

bool storage_load_odometer(odo_record_t *rec);          /* false: no record */
bool storage_save_odometer(const odo_record_t *rec);
bool storage_load_calibration(up_calib_history_t *h);   /* false: none stored */
bool storage_save_calibration(const up_calib_history_t *h);

/* Key/blob access for preset_cfg (preset_cfg_kv_t) */
int storage_preset_read(void *ctx, const char *key, uint8_t *buf, size_t max);
bool storage_preset_write(void *ctx, const char *key, const uint8_t *buf, size_t len);

#endif /* CORE_STORAGE_H */
