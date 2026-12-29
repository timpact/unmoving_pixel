/*
 * Presets and LED settings of core, stored in flash (ADR 0011–0013, 0018, 0020).
 * Platform-independent: the flash is reached through a small key/blob interface
 * (NVS namespace in the partition `cfg` on the device, an array in the host test).
 *
 * Same rules and slot numbers as the RAM store of the demo core (preset_ram.c):
 *   patterns: 0 … 15 built-in, 16 … 47 user;  overlays: 0 … 7 built-in, 8 … 15 user
 *   - built-in presets (generated from presets/) are read-only
 *   - every write increments the revision of the slot, also after delete and
 *     re-create; PUT carries the base revision (conflict otherwise)
 *   - overlay changes on the dash write into the active preset; a built-in
 *     preset is copied to a free user slot first ("<name> (2)")
 *   - deleting the active preset selects slot 0
 *
 * In RAM: an index (names, revisions, overlay values), the settings and the
 * pattern being tried. Patterns are read from flash when they are needed.
 *
 * Flash writes:
 *   - saving or deleting a preset from the editor: at once (the answer carries the result)
 *   - settings, active slots, overlay sliders: PRESET_CFG_SAVE_DELAY_MS after the
 *     last change, in preset_cfg_poll()
 * All functions must be called from one task.
 */
#ifndef PRESET_CFG_H
#define PRESET_CFG_H

#include <stddef.h>

#include "preset_store.h"

#define PRESET_CFG_PATTERN_BUILTIN 16
#define PRESET_CFG_PATTERN_USER    32
#define PRESET_CFG_OVERLAY_BUILTIN 8
#define PRESET_CFG_OVERLAY_USER    8

#define PRESET_CFG_SAVE_DELAY_MS 2000u
/* largest blob: header, name, segment count, all segments */
#define PRESET_CFG_BLOB_MAX (4 + UP_PRESET_NAME_BYTES + 2 + 6 * UP_PATTERN_MAX_SEGMENTS)

typedef struct {
    void *ctx;
    /* returns the length, −1 if there is no entry or it does not fit */
    int (*read)(void *ctx, const char *key, uint8_t *buf, size_t max);
    bool (*write)(void *ctx, const char *key, const uint8_t *buf, size_t len);
} preset_cfg_kv_t;

typedef struct {
    uint8_t brightness;                                        /* global, 0 … 100 % */
    uint8_t main_leds, front_leds, rear_leds, layout_flags;    /* ADR 0018 */
    uint8_t light_brightness, brake_enabled, brake_threshold;  /* ADR 0018 */
} preset_cfg_settings_t;

/* Reads the index and the settings; missing or invalid entries give the defaults */
void preset_cfg_init(const preset_cfg_kv_t *kv);

extern const preset_store_t preset_cfg_store;

ps_result_t preset_cfg_select(uint8_t cat, uint8_t slot);
/* Overlay sliders. PS_FULL: no free user slot, nothing changed. *slot = slot written. */
ps_result_t preset_cfg_dash_set_overlay(const up_overlay_t *values, uint8_t *slot);
uint8_t preset_cfg_active(uint8_t cat);
/* Overlay values in effect (active preset or the overlay being tried) */
up_overlay_t preset_cfg_overlay(void);
/* Pattern to show: the one being tried, otherwise the active one. false: none. */
bool preset_cfg_pattern(ps_preset_t *out);

const preset_cfg_settings_t *preset_cfg_settings(void);
void preset_cfg_set_settings(const preset_cfg_settings_t *values);   /* clamped to the valid ranges */

/* Call regularly: writes what has been unchanged for the save delay. true: something was written. */
bool preset_cfg_poll(uint32_t now_ms);
/* true if the last flash write failed */
bool preset_cfg_failed(void);

#endif /* PRESET_CFG_H */
