/*
 * UART link to core, dash side (ADR 0004), platform-independent.
 *
 *   - frames from core: STATUS/SETTINGS → model, PRESET_LIST → preset lists
 *     (fetched again whenever preset_list_rev changes), CALIB_STATUS/HISTORY
 *   - link loss: no valid frame for 500 ms → link_ok false ("--"); after the
 *     link comes back, settings, lists and calibration history are requested
 *   - commands: one at a time, with seq; repeated after 100 ms without ACK, at
 *     most 3 attempts. Slider commands that are not sent yet are replaced by
 *     newer values (rate limit, ADR 0012)
 *   - preset transfers (one at a time) for the editor: get, put (also preview),
 *     delete; started here and finished by link_poll/link_rx, so the caller
 *     waits outside (preset_link.c)
 *
 * Not thread-safe: the caller serialises all calls (one lock).
 */
#ifndef LINK_H
#define LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "preset_store.h"
#include "ui.h"

#define LINK_TIMEOUT_MS     500
#define LINK_ACK_TIMEOUT_MS 100
#define LINK_ATTEMPTS       3
#define LINK_TRANSFER_MS    5000   /* a preset transfer fails after this time */

typedef struct {
    void *ctx;
    void (*write)(void *ctx, const uint8_t *data, size_t len);   /* UART TX */
    /* local time for CALIB_APPLY (ADR 0014); false if unknown */
    bool (*time_now)(void *ctx, uint32_t *local_time);
} link_io_t;

void link_init(const link_io_t *io);
void link_rx(const uint8_t *data, size_t len, uint32_t now_ms);
/* retries, timeouts, requests; call every few ms */
void link_poll(uint32_t now_ms);

bool link_up(void);
/* counters of the last STATUS (for the measurements, ADR 0008/0015) */
void link_counters(uint32_t *total_mm, uint32_t *position_mm);
/* fills the fields that come from core */
void link_fill_model(ui_model_t *m);

/* GUI actions that go to core */
extern const ui_actions_t link_actions;

/* Preset lists (all slots, empty ones included) and their revision */
int link_list(uint8_t cat, ps_entry_t *out, int max);
uint16_t link_list_rev(void);

/* Preset transfers: false if another one is running or the link is down.
 * get: *out must stay valid until link_transfer_done() returns true.
 * put: slot UP_SLOT_PREVIEW = try on the strip; *p is copied. */
bool link_transfer_get(uint8_t cat, uint8_t slot, ps_preset_t *out);
bool link_transfer_put(uint8_t cat, uint8_t slot, uint16_t base_rev, const ps_preset_t *p);
bool link_transfer_delete(uint8_t cat, uint8_t slot);
/* true when finished: result and (get, put) the revision of the slot */
bool link_transfer_done(ps_result_t *result, uint16_t *revision);

#endif /* LINK_H */
