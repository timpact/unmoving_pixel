/* Unit test of core/app/odometer.c (ADR 0009, 0014, 0015). Run: sh common/test/run.sh */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "odometer.h"

#define NM 50000u   /* 0.05 mm per count: 20 counts per mm */

static uint32_t now;
static odometer_t o;

/* ride at mm_s for ms milliseconds, 1 kHz */
static void ride(int mm_s, uint32_t ms)
{
    int64_t acc = 0;
    for (uint32_t i = 0; i < ms; i++) {
        acc += (int64_t)mm_s * 20;          /* counts × 1000 per ms */
        int32_t c = (int32_t)(acc / 1000);
        acc -= (int64_t)c * 1000;
        odo_update(&o, c, ++now);
    }
}

static void test_distance_and_speed(void)
{
    odo_init(&o, NULL, NM, now);
    assert(odo_stopped(&o) && odo_speed_mm_s(&o) == 0);
    ride(4000, 1000);                       /* 4 m forward */
    assert(odo_speed_mm_s(&o) >= 3995 && odo_speed_mm_s(&o) <= 4005);
    assert(!odo_stopped(&o));
    assert(odo_position_mm(&o) == 4000 && odo_total_mm(&o) == 4000);
    ride(-1000, 1000);                      /* 1 m back: net 3 m, travelled 5 m */
    assert(odo_speed_mm_s(&o) <= -995 && odo_speed_mm_s(&o) >= -1005);
    assert(odo_position_mm(&o) == 3000 && odo_total_mm(&o) == 5000);
    ride(0, 900);
    assert(odo_speed_mm_s(&o) == 0 && !odo_stopped(&o));
    ride(0, 200);
    assert(odo_stopped(&o));
    ride(-4000, 1000);                      /* behind the start: position wraps, difference stays right */
    assert((int32_t)odo_position_mm(&o) == -1000 && odo_total_mm(&o) == 9000);
    assert(odo_trip_m(&o) == 9 && odo_total_m(&o) == 9);
}

static void test_hysteresis(void)
{
    odo_init(&o, NULL, NM, now);
    for (int i = 0; i < 10000; i++) {       /* jitter of ±2 mm while standing */
        odo_update(&o, (i & 1) ? -40 : 40, ++now);
    }
    assert(odo_total_mm(&o) == 0);
    odo_update(&o, 200, ++now);             /* 10 mm forward */
    assert(odo_total_mm(&o) == 10);
    odo_update(&o, -80, ++now);             /* 4 mm back: not yet a reversal */
    assert(odo_total_mm(&o) == 10);
    odo_update(&o, -40, ++now);             /* 6 mm back: reversal, all 6 mm are added */
    assert(odo_total_mm(&o) == 16);
    odo_update(&o, -20, ++now);
    assert(odo_total_mm(&o) == 17);
    odo_update(&o, 60, ++now);              /* 3 mm forward again: ignored until 5 mm */
    assert(odo_total_mm(&o) == 17);
    assert(odo_position_mm(&o) == 6);
}

static void test_saving(void)
{
    odo_record_t rec, stored = {.total_mm = 1234567, .trip_mm = 4567, .writes = 7};
    odo_init(&o, &stored, NM, now);
    assert(odo_total_m(&o) == 1234 && odo_trip_m(&o) == 4 && odo_total_mm(&o) == 1234567);
    assert(!odo_save_due(&o, &rec));
    odo_request_save(&o);                   /* nothing changed: ignored */
    assert(!odo_save_due(&o, &rec));

    ride(3000, 3000);                       /* 9 m, then stop: below 10 m, no save */
    ride(0, 1500);
    assert(odo_stopped(&o) && !odo_save_due(&o, &rec));
    ride(3000, 1000);                       /* 12 m: not while riding ... */
    assert(!odo_save_due(&o, &rec));
    ride(0, 1500);                          /* ... but on the stop */
    assert(odo_save_due(&o, &rec));
    assert(rec.total_mm == 1234567 + 12000 && rec.trip_mm == 4567 + 12000 && rec.writes == 8);
    odo_saved(&o, &rec);
    assert(!odo_save_due(&o, &rec));

    ride(4000, 24900);                      /* 99.6 m without a stop */
    assert(!odo_save_due(&o, &rec));
    ride(4000, 200);                        /* 100 m reached while riding */
    assert(odo_save_due(&o, &rec) && rec.writes == 9);
    odo_saved(&o, &rec);

    ride(1000, 1000);                       /* 1 m, "save now" */
    odo_request_save(&o);
    assert(odo_save_due(&o, &rec) && rec.writes == 10);
    odo_saved(&o, &rec);

    odo_reset_trip(&o);                     /* stored at once */
    assert(odo_trip_m(&o) == 0 && odo_save_due(&o, &rec) && rec.trip_mm == 0 && rec.writes == 11);
    odo_saved(&o, &rec);
    odo_reset_trip(&o);                     /* already 0: no write */
    assert(!odo_save_due(&o, &rec));

    /* a restart continues from the record */
    odometer_t again;
    odo_init(&again, &rec, NM, now);
    assert(odo_total_mm(&again) == (uint32_t)rec.total_mm && again.writes == 11);
}

static void test_calibration(void)
{
    up_calib_history_t hist;
    up_calib_status_t st;
    memset(&hist, 0, sizeof(hist));
    odo_init(&o, NULL, NM, now);
    assert(!odo_calib_status(&o, &st));
    assert(!odo_calib_apply(&o, 1000, 0, &hist));       /* no ride */

    odo_calib_start(&o);
    ride(2000, 5500);                                   /* 11 m, past the mark ... */
    ride(-1000, 1000);                                  /* ... and 1 m back: net 10 m by the old factor */
    assert(odo_calib_status(&o, &st) && st.state == ODO_CALIB_COUNTING && st.counts == 200000 && st.distance_mm == 10000);
    assert(!odo_calib_apply(&o, 1000, 0, &hist));       /* not stopped */
    odo_calib_stop(&o);
    ride(1000, 1000);                                   /* after the stop nothing is counted */
    assert(odo_calib_status(&o, &st) && st.state == ODO_CALIB_STOPPED && st.counts == 200000);
    assert(!odo_calib_apply(&o, 400, 0, &hist));        /* reference below 5 m */
    uint32_t total_before = odo_total_mm(&o);
    assert(odo_calib_apply(&o, 1050, 1764000000u, &hist));   /* really 10.5 m */
    assert(o.nm_per_count == 52500 && hist.nm_per_count == 52500 && hist.count == 1);
    assert(hist.entries[0].ref_cm == 1050 && hist.entries[0].counts == 200000 && hist.entries[0].timestamp == 1764000000u);
    assert(hist.entries[0].total_m == 13);
    assert(odo_total_mm(&o) == total_before);           /* past distance unchanged */
    assert(!odo_calib_status(&o, &st));
    ride(1000, 1000);                                   /* 20,000 counts now give 1050 mm */
    assert(odo_total_mm(&o) == total_before + 1050);

    odo_calib_start(&o);                                /* too few counts */
    ride(10, 1000);
    odo_calib_stop(&o);
    assert(!odo_calib_apply(&o, 1000, 0, &hist));
    odo_calib_discard(&o);
    odo_calib_start(&o);                                /* more backward than forward */
    ride(-2000, 3000);
    odo_calib_stop(&o);
    assert(!odo_calib_apply(&o, 1000, 0, &hist));
    odo_calib_discard(&o);

    for (int i = 0; i < 12; i++) {                      /* the history keeps the last 10, newest first */
        odo_calib_start(&o);
        ride(2000, 3000);
        odo_calib_stop(&o);
        assert(odo_calib_apply(&o, 600 + (uint32_t)i, (uint32_t)i, &hist));
    }
    assert(hist.count == 10 && hist.entries[0].ref_cm == 611 && hist.entries[9].ref_cm == 602);
}

int main(void)
{
    test_distance_and_speed();
    test_hysteresis();
    test_saving();
    test_calibration();
    printf("test_odometer: ok\n");
    return 0;
}
