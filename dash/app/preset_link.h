/*
 * Presets on core over the UART link (ADR 0004, 0013): preset_store_t for the
 * editor API. Lists come from the link (fetched on every preset_list_rev
 * change); get, put, preview and delete are link transfers. The calling task
 * (HTTP server) waits; the link task keeps running. Platform-independent: the
 * caller passes lock and sleep.
 */
#ifndef PRESET_LINK_H
#define PRESET_LINK_H

#include <stdint.h>

#include "preset_store.h"

typedef struct {
    void (*lock)(void);              /* the lock that also guards link.c */
    void (*unlock)(void);
    void (*sleep_ms)(uint32_t ms);   /* lets the link task run */
} preset_link_os_t;

void preset_link_init(const preset_link_os_t *os);

extern const preset_store_t preset_link_store;

#endif /* PRESET_LINK_H */
