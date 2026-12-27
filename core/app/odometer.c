/* Distance, speed and calibration on core, see odometer.h. */
#include "odometer.h"

#include <string.h>

#define NM_PER_MM 1000000

void odo_init(odometer_t *o, const odo_record_t *stored, uint32_t nm_per_count, uint32_t now_ms)
{
    memset(o, 0, sizeof(*o));
    o->nm_per_count = nm_per_count;
    if (stored != NULL) {
        o->total_nm = stored->total_mm * NM_PER_MM;
        o->trip_nm = stored->trip_mm * NM_PER_MM;
        o->writes = stored->writes;
    }
    o->saved_total_nm = o->total_nm;
    o->ring_ms = now_ms;
    o->ring_n = 1;            /* ring_nm[0] = 0: the start position */
    o->slow = true;
    o->slow_since_ms = now_ms;
    o->stopped = true;
}

static void travel(odometer_t *o, int64_t nm)
{
    o->total_nm += (uint64_t)nm;
    o->trip_nm += (uint64_t)nm;
}

static void update_speed(odometer_t *o, uint32_t now_ms)
{
    uint32_t dt = now_ms - o->ring_ms;
    if (dt < ODO_SPEED_STEP_MS) {
        return;
    }
    /* a late call counts as several steps, so the window stays 50 ms long */
    uint32_t steps = dt / ODO_SPEED_STEP_MS;
    if (steps > ODO_SPEED_SAMPLES) {
        steps = ODO_SPEED_SAMPLES;
        o->ring_ms = now_ms;
    } else {
        o->ring_ms += steps * ODO_SPEED_STEP_MS;
    }
    for (uint32_t i = 0; i < steps; i++) {
        o->ring_head = (uint8_t)((o->ring_head + 1) % (ODO_SPEED_SAMPLES + 1));
        o->ring_nm[o->ring_head] = o->pos_nm;
        if (o->ring_n < ODO_SPEED_SAMPLES + 1) {
            o->ring_n++;
        }
    }
    int span = o->ring_n - 1;
    int oldest = (o->ring_head + ODO_SPEED_SAMPLES + 1 - span) % (ODO_SPEED_SAMPLES + 1);
    int64_t v = (o->pos_nm - o->ring_nm[oldest]) / (int64_t)(span * ODO_SPEED_STEP_MS * 1000);   /* nm/ms = µm/s → mm/s */
    o->speed_mm_s = (int16_t)(v > INT16_MAX ? INT16_MAX : v < -INT16_MAX ? -INT16_MAX : v);

    bool slow = o->speed_mm_s <= ODO_STOP_SPEED && o->speed_mm_s >= -ODO_STOP_SPEED;
    if (slow && !o->slow) {
        o->slow_since_ms = now_ms;
    }
    o->slow = slow;
    o->stopped = slow && now_ms - o->slow_since_ms >= ODO_STOP_MS;
}

void odo_update(odometer_t *o, int32_t counts, uint32_t now_ms)
{
    if (counts != 0) {
        o->pos_nm += (int64_t)counts * o->nm_per_count;
        if (o->calib_state == ODO_CALIB_COUNTING) {
            o->calib_counts += counts;
        }
        /* travelled distance with direction hysteresis (ADR 0015) */
        int64_t d = o->pos_nm - o->peak_nm;
        if (o->dir == 0) {
            if (d >= ODO_HYSTERESIS_NM || d <= -ODO_HYSTERESIS_NM) {
                o->dir = d > 0 ? 1 : -1;
                travel(o, d > 0 ? d : -d);
                o->peak_nm = o->pos_nm;
            }
        } else if (d * o->dir > 0) {
            travel(o, d * o->dir);
            o->peak_nm = o->pos_nm;
        } else if (d * o->dir <= -ODO_HYSTERESIS_NM) {
            o->dir = (int8_t)-o->dir;
            travel(o, d * o->dir);
            o->peak_nm = o->pos_nm;
        }
    }
    update_speed(o, now_ms);
}

int16_t odo_speed_mm_s(const odometer_t *o)
{
    return o->speed_mm_s;
}

uint32_t odo_position_mm(const odometer_t *o)
{
    /* floor division, so the value has no jump at 0 */
    int64_t mm = o->pos_nm / NM_PER_MM - (o->pos_nm % NM_PER_MM < 0 ? 1 : 0);
    return (uint32_t)mm;
}

uint32_t odo_total_mm(const odometer_t *o)
{
    return (uint32_t)(o->total_nm / NM_PER_MM);
}

uint32_t odo_trip_m(const odometer_t *o)
{
    return (uint32_t)(o->trip_nm / (1000ull * NM_PER_MM));
}

uint32_t odo_total_m(const odometer_t *o)
{
    return (uint32_t)(o->total_nm / (1000ull * NM_PER_MM));
}

bool odo_stopped(const odometer_t *o)
{
    return o->stopped;
}

void odo_reset_trip(odometer_t *o)
{
    if (o->trip_nm != 0) {
        o->trip_nm = 0;
        o->force_save = true;
    }
}

void odo_request_save(odometer_t *o)
{
    if (o->total_nm != o->saved_total_nm) {
        o->force_save = true;
    }
}

bool odo_save_due(const odometer_t *o, odo_record_t *rec)
{
    uint64_t since_mm = (o->total_nm - o->saved_total_nm) / NM_PER_MM;
    if (!o->force_save && since_mm < ODO_SAVE_MM && !(o->stopped && since_mm >= ODO_SAVE_STOP_MM)) {
        return false;
    }
    rec->total_mm = o->total_nm / NM_PER_MM;
    rec->trip_mm = o->trip_nm / NM_PER_MM;
    rec->writes = o->writes + 1;
    return true;
}

void odo_saved(odometer_t *o, const odo_record_t *rec)
{
    o->saved_total_nm = rec->total_mm * NM_PER_MM;
    o->writes = rec->writes;
    o->force_save = false;
}

void odo_calib_start(odometer_t *o)
{
    o->calib_state = ODO_CALIB_COUNTING;
    o->calib_counts = 0;
}

void odo_calib_stop(odometer_t *o)
{
    if (o->calib_state == ODO_CALIB_COUNTING) {
        o->calib_state = ODO_CALIB_STOPPED;
    }
}

void odo_calib_discard(odometer_t *o)
{
    o->calib_state = ODO_CALIB_IDLE;
    o->calib_counts = 0;
}

bool odo_calib_status(const odometer_t *o, up_calib_status_t *out)
{
    if (o->calib_state == ODO_CALIB_IDLE) {
        return false;
    }
    out->state = o->calib_state;
    out->counts = o->calib_counts;
    out->distance_mm = (int32_t)((int64_t)o->calib_counts * o->nm_per_count / NM_PER_MM);
    return true;
}

bool odo_calib_apply(odometer_t *o, uint32_t ref_cm, uint32_t timestamp, up_calib_history_t *hist)
{
    if (o->calib_state != ODO_CALIB_STOPPED || ref_cm < ODO_CALIB_MIN_REF_CM || o->calib_counts < ODO_CALIB_MIN_COUNTS) {
        return false;
    }
    uint64_t nm = (uint64_t)ref_cm * 10000000u / (uint32_t)o->calib_counts;
    if (nm < ODO_NM_PER_COUNT_MIN || nm > ODO_NM_PER_COUNT_MAX) {
        return false;
    }
    if (hist->count > UP_CALIB_HISTORY_MAX) {
        hist->count = UP_CALIB_HISTORY_MAX;
    }
    int keep = hist->count < UP_CALIB_HISTORY_MAX ? hist->count : UP_CALIB_HISTORY_MAX - 1;
    memmove(&hist->entries[1], &hist->entries[0], sizeof(hist->entries[0]) * (size_t)keep);
    hist->entries[0] = (up_calib_entry_t){timestamp, odo_total_m(o), ref_cm, (uint32_t)o->calib_counts, (uint32_t)nm};
    hist->count = (uint8_t)(keep + 1);
    hist->nm_per_count = (uint32_t)nm;
    o->nm_per_count = (uint32_t)nm;     /* past distances stay as they are */
    o->calib_state = ODO_CALIB_IDLE;
    o->calib_counts = 0;
    return true;
}
