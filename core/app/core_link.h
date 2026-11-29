/*
 * Protocol handler of core for the UART link to dash (ADR 0004), platform-
 * independent. Used by the core firmware and by the link responder test
 * firmware (core/test/link_responder).
 *
 * Sends STATUS every 50 ms, SETTINGS at start, on change and on request,
 * CALIB_STATUS every 200 ms while a calibration is active. Answers every
 * command with an ACK (same seq). A repeated command (same seq and type, after a
 * lost ACK) is not applied again: the stored ACK is sent once more; requests
 * (GET_*) are answered again.
 *
 * Presets: PRESET_LIST in frames of 10 entries, GET_PRESET as PRESET_HEADER
 * plus PRESET_CHUNKs, PRESET_BEGIN/CHUNK/COMMIT stop-and-wait with CRC32 check,
 * PRESET_DELETE; all through a preset_store_t.
 */
#ifndef CORE_LINK_H
#define CORE_LINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "preset_store.h"
#include "up_proto.h"

#define CORE_LINK_STATUS_MS 50
#define CORE_LINK_CALIB_MS  200

typedef struct {
    void *ctx;
    void (*write)(void *ctx, const uint8_t *data, size_t len);   /* UART TX */
    void (*get_status)(void *ctx, up_status_t *out);
    /* current settings; preset_list_rev, active slots and overlay included */
    void (*get_settings)(void *ctx, up_settings_t *out);
    const preset_store_t *store;
    /* all other commands (SET_*, SELECT_PRESET, RESET_TRIP, SAVE_ODOMETER,
       CALIB_*); returns UP_ACK_* */
    uint8_t (*command)(void *ctx, const up_msg_t *cmd);
    /* true while a calibration is counting or stopped (CALIB_STATUS is sent) */
    bool (*get_calib_status)(void *ctx, up_calib_status_t *out);
    void (*get_calib_history)(void *ctx, up_calib_history_t *out);
} core_link_backend_t;

void core_link_init(const core_link_backend_t *backend);
/* received bytes (any order of calls with core_link_poll, same task) */
void core_link_rx(const uint8_t *data, size_t len, uint32_t now_ms);
/* periodic frames; call at least every 10 ms */
void core_link_poll(uint32_t now_ms);

#endif /* CORE_LINK_H */
