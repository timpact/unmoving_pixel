/*
 * Flash storage of core: odometer record in the NVS partition `nvs` (ADR 0009),
 * calibration factor and history in the NVS partition `cfg` (ADR 0014).
 * Writing blocks for milliseconds: only call from the storage task.
 */
#ifndef CORE_STORAGE_H
#define CORE_STORAGE_H

#include <stdbool.h>

#include "odometer.h"
#include "up_proto.h"

/* returns UP_ERR_* bits for partitions that cannot be used */
uint16_t storage_init(void);

bool storage_load_odometer(odo_record_t *rec);          /* false: no record */
bool storage_save_odometer(const odo_record_t *rec);
bool storage_load_calibration(up_calib_history_t *h);   /* false: none stored */
bool storage_save_calibration(const up_calib_history_t *h);

#endif /* CORE_STORAGE_H */
