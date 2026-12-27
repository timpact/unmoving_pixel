/*
 * Distance, speed and calibration on core (ADR 0009, 0014, 0015), platform-
 * independent. The caller feeds encoder counts at a fixed rate and writes the
 * odometer record to flash when odo_save_due() says so.
 *
 *   position_mm   net position (forward +, backward −), raw counts, not stored
 *   total_mm      travelled distance (backward added, 5 mm direction hysteresis)
 *   trip / total  travelled distance, stored (ADR 0009)
 */
#ifndef ODOMETER_H
#define ODOMETER_H

#include <stdbool.h>
#include <stdint.h>

#include "up_proto.h"

/* 600 PPR encoder (2400 counts per turn) on a 40 mm friction wheel; replaced by the calibration */
#define ODO_NM_PER_COUNT_DEFAULT 52360u
#define ODO_NM_PER_COUNT_MIN     1000u       /* 0.001 mm */
#define ODO_NM_PER_COUNT_MAX     10000000u   /* 10 mm */

#define ODO_HYSTERESIS_NM   5000000          /* 5 mm (ADR 0015) */
#define ODO_SAVE_MM         100000u          /* save every 100 m (ADR 0009) */
#define ODO_SAVE_STOP_MM    10000u           /* on stop, if at least 10 m since the last save */
#define ODO_STOP_SPEED      30               /* mm/s: slower counts as standing ... */
#define ODO_STOP_MS         1000u            /* ... after this time */
#define ODO_SPEED_STEP_MS   5u               /* speed: position difference over the last ... */
#define ODO_SPEED_SAMPLES   10               /* ... 10 steps of 5 ms = 50 ms */

#define ODO_CALIB_MIN_REF_CM 500u            /* ADR 0014 */
#define ODO_CALIB_MIN_COUNTS 1000

#define ODO_CALIB_IDLE     0
#define ODO_CALIB_COUNTING 1
#define ODO_CALIB_STOPPED  2

/* Stored odometer record (ADR 0009) */
typedef struct {
    uint64_t total_mm;
    uint64_t trip_mm;
    uint32_t writes;      /* number of saves so far */
} odo_record_t;

typedef struct {
    uint32_t nm_per_count;
    int64_t  pos_nm;          /* net position */
    int64_t  peak_nm;         /* turning point candidate for the hysteresis */
    int8_t   dir;             /* 0 unknown, +1 forward, −1 backward */
    uint64_t total_nm;        /* travelled, stored value included */
    uint64_t trip_nm;
    uint64_t saved_total_nm;
    uint32_t writes;
    bool     force_save;      /* trip reset or "save now" with something to save */

    int64_t  ring_nm[ODO_SPEED_SAMPLES + 1];
    uint32_t ring_ms;         /* time of the newest sample */
    uint8_t  ring_n;
    uint8_t  ring_head;
    int16_t  speed_mm_s;
    uint32_t slow_since_ms;
    bool     slow;
    bool     stopped;

    uint8_t  calib_state;
    int32_t  calib_counts;    /* net (ADR 0015) */
} odometer_t;

/* stored: NULL if there is no record yet */
void odo_init(odometer_t *o, const odo_record_t *stored, uint32_t nm_per_count, uint32_t now_ms);
/* counts since the last call (signed), at a fixed rate of 1 kHz or faster */
void odo_update(odometer_t *o, int32_t counts, uint32_t now_ms);

int16_t  odo_speed_mm_s(const odometer_t *o);
uint32_t odo_position_mm(const odometer_t *o);   /* wraps; differences as int32 */
uint32_t odo_total_mm(const odometer_t *o);      /* wraps */
uint32_t odo_trip_m(const odometer_t *o);
uint32_t odo_total_m(const odometer_t *o);
bool     odo_stopped(const odometer_t *o);

void odo_reset_trip(odometer_t *o);
void odo_request_save(odometer_t *o);            /* ignored if nothing changed (ADR 0009) */
/* true: write *rec now, then call odo_saved() */
bool odo_save_due(const odometer_t *o, odo_record_t *rec);
void odo_saved(odometer_t *o, const odo_record_t *rec);

/* Calibration ride (ADR 0014): net raw counts, the odometer keeps running */
void odo_calib_start(odometer_t *o);
void odo_calib_stop(odometer_t *o);
void odo_calib_discard(odometer_t *o);
bool odo_calib_status(const odometer_t *o, up_calib_status_t *out);   /* false while idle */
/* New factor from the stopped ride; adds the newest entry at hist->entries[0].
   false: not stopped, reference too short, too few or negative counts, factor out of range */
bool odo_calib_apply(odometer_t *o, uint32_t ref_cm, uint32_t timestamp, up_calib_history_t *hist);

#endif /* ODOMETER_H */
