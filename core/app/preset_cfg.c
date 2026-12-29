/* Presets and LED settings of core in flash, see preset_cfg.h. */
#include "preset_cfg.h"

#include <stdio.h>
#include <string.h>

#include "up_lights.h"
#include "up_presets_builtin.h"
#include "up_proto.h"
#include "up_strip.h"

#define BLOB_VERSION 1
#define BLOB_HEAD    4                                   /* version, present, revision */
#define OVERLAY_BLOB (BLOB_HEAD + UP_PRESET_NAME_BYTES + 8)
#define SET_VERSION  1
#define SET_BLOB     11

typedef struct {
    bool     present;
    bool     dirty;         /* overlay changed on the dash, not written yet */
    uint16_t revision;      /* 0 = empty */
    uint16_t last_rev;      /* never decreases */
    uint32_t length_cm;     /* patterns */
    up_overlay_t overlay;   /* overlays */
    char     name[UP_PRESET_NAME_BYTES + 1];
} slot_t;

typedef struct {
    slot_t *user;
    uint8_t builtin_count, builtin_slots, user_slots;
    uint8_t active;
    char    key;
} category_t;

static struct {
    const preset_cfg_kv_t *kv;
    slot_t pattern[PRESET_CFG_PATTERN_USER];
    slot_t overlay_slot[PRESET_CFG_OVERLAY_USER];
    category_t cat[2];
    up_overlay_t overlay;            /* values in effect */
    preset_cfg_settings_t set;
    bool set_dirty;
    bool changed;                    /* something became dirty since the last poll */
    uint32_t t_change;
    bool failed;
    bool preview_on;
    ps_preset_t preview;
    uint8_t blob[PRESET_CFG_BLOB_MAX];
} s;

static void copy_name(char *dst, const char *src)
{
    size_t n = strnlen(src, UP_PRESET_NAME_BYTES);
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static category_t *category(uint8_t cat)
{
    return cat <= UP_CAT_OVERLAY ? &s.cat[cat] : NULL;
}

static bool is_user(const category_t *c, uint8_t slot)
{
    return slot >= c->builtin_slots && slot < c->builtin_slots + c->user_slots;
}

static bool is_builtin(const category_t *c, uint8_t slot)
{
    return slot < c->builtin_count;
}

static slot_t *user_slot(const category_t *c, uint8_t slot)
{
    return &c->user[slot - c->builtin_slots];
}

static const char *slot_name(uint8_t cat, uint8_t slot)
{
    const category_t *c = &s.cat[cat];
    if (is_builtin(c, slot)) {
        return cat == UP_CAT_PATTERN ? up_builtin_patterns[slot].name : up_builtin_overlays[slot].name;
    }
    if (is_user(c, slot) && user_slot(c, slot)->present) {
        return user_slot(c, slot)->name;
    }
    return NULL;
}

static bool overlay_values(uint8_t slot, up_overlay_t *out)
{
    const category_t *c = &s.cat[UP_CAT_OVERLAY];
    if (is_builtin(c, slot)) {
        *out = up_builtin_overlays[slot].overlay;
        return true;
    }
    if (is_user(c, slot) && user_slot(c, slot)->present) {
        *out = user_slot(c, slot)->overlay;
        return true;
    }
    return false;
}

static void mark(void)
{
    s.changed = true;
}

/* ---- blobs ---------------------------------------------------------------------- */

static void key_of(const category_t *c, uint8_t slot, char key[8])
{
    snprintf(key, 8, "%c%u", c->key, (unsigned)slot);
}

static bool write_blob(const category_t *c, uint8_t slot, size_t len)
{
    char key[8];
    key_of(c, slot, key);
    bool ok = s.kv->write(s.kv->ctx, key, s.blob, len);
    s.failed = !ok;
    return ok;
}

static size_t head(bool present, uint16_t revision, const char *name)
{
    s.blob[0] = BLOB_VERSION;
    s.blob[1] = present ? 1 : 0;
    s.blob[2] = (uint8_t)revision;
    s.blob[3] = (uint8_t)(revision >> 8);
    if (!present) {
        return BLOB_HEAD;
    }
    memset(&s.blob[BLOB_HEAD], 0, UP_PRESET_NAME_BYTES);
    memcpy(&s.blob[BLOB_HEAD], name, strnlen(name, UP_PRESET_NAME_BYTES));
    return BLOB_HEAD + UP_PRESET_NAME_BYTES;
}

static bool write_overlay(const category_t *c, uint8_t slot, uint16_t revision, const char *name, const up_overlay_t *o)
{
    uint8_t *p = &s.blob[head(true, revision, name)];
    p[0] = o->type;
    p[1] = o->level_start;
    p[2] = o->level_mid;
    p[3] = o->level_end;
    p[4] = (uint8_t)o->fade_start_mm;
    p[5] = (uint8_t)(o->fade_start_mm >> 8);
    p[6] = (uint8_t)o->fade_end_mm;
    p[7] = (uint8_t)(o->fade_end_mm >> 8);
    return write_blob(c, slot, OVERLAY_BLOB);
}

static bool write_pattern(const category_t *c, uint8_t slot, uint16_t revision, const ps_preset_t *p)
{
    size_t n = head(true, revision, p->name);
    s.blob[n++] = (uint8_t)p->segment_count;
    s.blob[n++] = (uint8_t)(p->segment_count >> 8);
    for (unsigned i = 0; i < p->segment_count; i++) {
        up_segment_pack(&p->segments[i], &s.blob[n]);
        n += 6;
    }
    return write_blob(c, slot, n);
}

/* Reads the blob of a user slot into s.blob. Returns the length of the data after
   the name (≥ 0) for a preset, −1 for an empty slot; *revision is set for both. */
static int read_blob(const category_t *c, uint8_t slot, uint16_t *revision)
{
    char key[8];
    key_of(c, slot, key);
    *revision = 0;
    int len = s.kv->read(s.kv->ctx, key, s.blob, sizeof(s.blob));
    if (len < BLOB_HEAD || s.blob[0] != BLOB_VERSION) {
        return -1;
    }
    *revision = (uint16_t)(s.blob[2] | s.blob[3] << 8);
    if (s.blob[1] != 1 || len < BLOB_HEAD + UP_PRESET_NAME_BYTES) {
        return -1;
    }
    return len - BLOB_HEAD - UP_PRESET_NAME_BYTES;
}

/* Pattern from s.blob (after read_blob) into out; false if the blob is damaged */
static bool parse_pattern(int rest, ps_preset_t *out, uint32_t *length_cm)
{
    const uint8_t *p = &s.blob[BLOB_HEAD + UP_PRESET_NAME_BYTES];
    if (rest < 2) {
        return false;
    }
    unsigned count = (unsigned)(p[0] | p[1] << 8);
    if (count < 1 || count > UP_PATTERN_MAX_SEGMENTS || rest != (int)(2 + 6 * count)) {
        return false;
    }
    uint32_t total = 0;
    for (unsigned i = 0; i < count; i++) {
        up_segment_t seg;
        up_segment_unpack(&p[2 + 6 * i], &seg);
        total += seg.length_cm;
        if (out != NULL) {
            out->segments[i] = seg;
        }
    }
    if (out != NULL) {
        memset(out, 0, sizeof(*out) - sizeof(out->segments));
        out->category = UP_CAT_PATTERN;
        copy_name(out->name, (const char *)&s.blob[BLOB_HEAD]);
        out->segment_count = (uint16_t)count;
    }
    *length_cm = total;
    return true;
}

static void load_slot(uint8_t cat, uint8_t slot)
{
    const category_t *c = &s.cat[cat];
    slot_t *u = user_slot(c, slot);
    memset(u, 0, sizeof(*u));
    uint16_t rev;
    int rest = read_blob(c, slot, &rev);
    u->last_rev = rev;
    if (rest < 0 || rev == 0) {
        return;
    }
    if (cat == UP_CAT_PATTERN) {
        if (!parse_pattern(rest, NULL, &u->length_cm)) {
            return;
        }
    } else {
        const uint8_t *p = &s.blob[BLOB_HEAD + UP_PRESET_NAME_BYTES];
        if (rest != 8) {
            return;
        }
        u->overlay.type = p[0];
        u->overlay.level_start = p[1];
        u->overlay.level_mid = p[2];
        u->overlay.level_end = p[3];
        u->overlay.fade_start_mm = (uint16_t)(p[4] | p[5] << 8);
        u->overlay.fade_end_mm = (uint16_t)(p[6] | p[7] << 8);
    }
    copy_name(u->name, (const char *)&s.blob[BLOB_HEAD]);
    u->revision = rev;
    u->present = true;
}

/* ---- settings ------------------------------------------------------------------- */

static uint8_t clamp(uint8_t v, uint8_t lo, uint8_t hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static void settings_clamp(preset_cfg_settings_t *v)
{
    v->brightness = clamp(v->brightness, 0, 100);
    v->main_leds = clamp(v->main_leds, UP_STRIP_MAIN_MIN, UP_STRIP_MAIN_MAX);
    v->front_leds = clamp(v->front_leds, 0, UP_STRIP_END_MAX);
    v->rear_leds = clamp(v->rear_leds, 0, UP_STRIP_END_MAX);
    v->layout_flags &= UP_LAYOUT_LEFT_DATA_FRONT | UP_LAYOUT_RIGHT_DATA_FRONT;
    v->light_brightness = clamp(v->light_brightness, 10, 100);
    v->brake_enabled = v->brake_enabled ? 1 : 0;
    v->brake_threshold = clamp(v->brake_threshold, 5, 30);
}

static void settings_load(void)
{
    /* defaults: ADR 0018 (data input at the rear end), up_lights_init() */
    s.set = (preset_cfg_settings_t){50, UP_STRIP_MAIN_DEF, UP_STRIP_END_DEF, UP_STRIP_END_DEF, 0, 60, 1, 10};
    uint8_t active[2] = {0, 0};
    int len = s.kv->read(s.kv->ctx, "set", s.blob, sizeof(s.blob));
    if (len == SET_BLOB && s.blob[0] == SET_VERSION) {
        const uint8_t *p = s.blob;
        s.set = (preset_cfg_settings_t){p[1], p[4], p[5], p[6], p[7], p[8], p[9], p[10]};
        settings_clamp(&s.set);
        active[UP_CAT_PATTERN] = p[2];
        active[UP_CAT_OVERLAY] = p[3];
    }
    for (int cat = 0; cat < 2; cat++) {   /* a stored slot that no longer exists: slot 0 */
        s.cat[cat].active = slot_name((uint8_t)cat, active[cat]) != NULL ? active[cat] : 0;
    }
    overlay_values(s.cat[UP_CAT_OVERLAY].active, &s.overlay);
}

static bool settings_write(void)
{
    uint8_t b[SET_BLOB] = {SET_VERSION, s.set.brightness, s.cat[UP_CAT_PATTERN].active, s.cat[UP_CAT_OVERLAY].active,
                           s.set.main_leds, s.set.front_leds, s.set.rear_leds, s.set.layout_flags,
                           s.set.light_brightness, s.set.brake_enabled, s.set.brake_threshold};
    bool ok = s.kv->write(s.kv->ctx, "set", b, sizeof(b));
    s.failed = !ok;
    return ok;
}

/* ---- public ----------------------------------------------------------------------- */

void preset_cfg_init(const preset_cfg_kv_t *kv)
{
    memset(&s, 0, sizeof(s));
    s.kv = kv;
    category_t *p = &s.cat[UP_CAT_PATTERN];
    category_t *o = &s.cat[UP_CAT_OVERLAY];
    p->user = s.pattern;
    p->key = 'p';
    p->builtin_slots = PRESET_CFG_PATTERN_BUILTIN;
    p->user_slots = PRESET_CFG_PATTERN_USER;
    p->builtin_count = (uint8_t)(up_builtin_pattern_count < PRESET_CFG_PATTERN_BUILTIN ? up_builtin_pattern_count
                                                                                      : PRESET_CFG_PATTERN_BUILTIN);
    o->user = s.overlay_slot;
    o->key = 'o';
    o->builtin_slots = PRESET_CFG_OVERLAY_BUILTIN;
    o->user_slots = PRESET_CFG_OVERLAY_USER;
    o->builtin_count = (uint8_t)(up_builtin_overlay_count < PRESET_CFG_OVERLAY_BUILTIN ? up_builtin_overlay_count
                                                                                      : PRESET_CFG_OVERLAY_BUILTIN);
    for (uint8_t cat = 0; cat < 2; cat++) {
        const category_t *c = &s.cat[cat];
        for (uint8_t i = 0; i < c->user_slots; i++) {
            load_slot(cat, (uint8_t)(c->builtin_slots + i));
        }
    }
    settings_load();
}

static int cfg_list(void *ctx, uint8_t cat, ps_entry_t *out, int max)
{
    (void)ctx;
    const category_t *c = category(cat);
    int n = 0;
    if (c == NULL) {
        return 0;
    }
    for (int slot = 0; slot < c->builtin_slots + c->user_slots && n < max; slot++) {
        const char *name = slot_name(cat, (uint8_t)slot);
        if (name == NULL && !is_user(c, (uint8_t)slot)) {
            continue;
        }
        ps_entry_t *e = &out[n++];
        memset(e, 0, sizeof(*e));
        e->slot = (uint8_t)slot;
        e->kind = (uint8_t)(name == NULL ? PS_EMPTY : is_builtin(c, (uint8_t)slot) ? PS_BUILTIN : PS_USER);
        if (name == NULL) {
            continue;
        }
        copy_name(e->name, name);
        if (is_builtin(c, (uint8_t)slot)) {
            e->revision = 1;
            if (cat == UP_CAT_PATTERN) {
                for (int i = 0; i < up_builtin_patterns[slot].segment_count; i++) {
                    e->length_cm += up_builtin_patterns[slot].segments[i].length_cm;
                }
            }
        } else {
            e->revision = user_slot(c, (uint8_t)slot)->revision;
            e->length_cm = user_slot(c, (uint8_t)slot)->length_cm;
        }
    }
    return n;
}

/* Changes with every write and survives a restart: derived from the stored revisions */
static uint16_t cfg_list_rev(void *ctx)
{
    (void)ctx;
    uint16_t rev = 1;
    for (int i = 0; i < PRESET_CFG_PATTERN_USER; i++) {
        rev = (uint16_t)(rev + s.pattern[i].last_rev);
    }
    for (int i = 0; i < PRESET_CFG_OVERLAY_USER; i++) {
        rev = (uint16_t)(rev + s.overlay_slot[i].last_rev);
    }
    return rev;
}

static ps_result_t cfg_get(void *ctx, uint8_t cat, uint8_t slot, ps_preset_t *out, uint16_t *revision)
{
    (void)ctx;
    const category_t *c = category(cat);
    if (c == NULL || slot_name(cat, slot) == NULL) {
        return PS_NOT_FOUND;
    }
    if (is_builtin(c, slot)) {
        memset(out, 0, sizeof(*out) - sizeof(out->segments));
        out->category = cat;
        if (cat == UP_CAT_PATTERN) {
            const up_builtin_pattern_t *b = &up_builtin_patterns[slot];
            copy_name(out->name, b->name);
            out->segment_count = b->segment_count;
            memcpy(out->segments, b->segments, sizeof(up_segment_t) * b->segment_count);
        } else {
            copy_name(out->name, up_builtin_overlays[slot].name);
            out->overlay = up_builtin_overlays[slot].overlay;
        }
        *revision = 1;
        return PS_OK;
    }
    const slot_t *u = user_slot(c, slot);
    if (cat == UP_CAT_OVERLAY) {
        memset(out, 0, sizeof(*out) - sizeof(out->segments));
        out->category = cat;
        copy_name(out->name, u->name);
        out->overlay = u->overlay;
    } else {
        uint16_t rev;
        uint32_t length;
        int rest = read_blob(c, slot, &rev);
        if (rest < 0 || !parse_pattern(rest, out, &length)) {
            return PS_FAIL;
        }
    }
    *revision = u->revision;
    return PS_OK;
}

static ps_result_t cfg_put(void *ctx, uint8_t cat, uint8_t slot, uint16_t base_rev, const ps_preset_t *p, uint16_t *new_rev)
{
    (void)ctx;
    category_t *c = category(cat);
    if (c == NULL) {
        return PS_NO_SLOT;
    }
    if (is_builtin(c, slot)) {
        return PS_READ_ONLY;
    }
    if (!is_user(c, slot)) {
        return PS_NO_SLOT;
    }
    slot_t *u = user_slot(c, slot);
    if (base_rev != (u->present ? u->revision : PS_REV_NEW)) {
        return PS_CONFLICT;
    }
    uint16_t rev = (uint16_t)(u->last_rev + 1);
    uint32_t length = 0;
    bool ok;
    if (cat == UP_CAT_PATTERN) {
        if (p->segment_count < 1 || p->segment_count > UP_PATTERN_MAX_SEGMENTS) {
            return PS_FAIL;
        }
        for (unsigned i = 0; i < p->segment_count; i++) {
            length += p->segments[i].length_cm;
        }
        ok = write_pattern(c, slot, rev, p);
    } else {
        ok = write_overlay(c, slot, rev, p->name, &p->overlay);
    }
    if (!ok) {
        return PS_FAIL;   /* the slot keeps what it had */
    }
    u->present = true;
    u->dirty = false;
    u->revision = u->last_rev = rev;
    u->length_cm = length;
    u->overlay = p->overlay;
    copy_name(u->name, p->name);
    if (cat == UP_CAT_OVERLAY && c->active == slot) {
        s.overlay = p->overlay;
    }
    *new_rev = rev;
    return PS_OK;
}

static ps_result_t cfg_del(void *ctx, uint8_t cat, uint8_t slot)
{
    (void)ctx;
    category_t *c = category(cat);
    if (c == NULL || slot_name(cat, slot) == NULL) {
        return PS_NOT_FOUND;
    }
    if (is_builtin(c, slot)) {
        return PS_READ_ONLY;
    }
    slot_t *u = user_slot(c, slot);
    /* the empty slot keeps its revision counter, so a new preset in it gets a new revision */
    uint16_t rev = (uint16_t)(u->last_rev + 1);
    if (!write_blob(c, slot, head(false, rev, NULL))) {
        return PS_FAIL;
    }
    memset(u, 0, sizeof(*u));
    u->last_rev = rev;
    if (c->active == slot) {
        preset_cfg_select(cat, 0);
    }
    return PS_OK;
}

static ps_result_t cfg_preview(void *ctx, uint8_t cat, const ps_preset_t *p)
{
    (void)ctx;
    if (category(cat) == NULL) {
        return PS_NO_SLOT;
    }
    if (cat == UP_CAT_OVERLAY) {
        s.overlay = p->overlay;
    } else {
        memcpy(&s.preview, p, sizeof(s.preview));
        s.preview_on = true;
    }
    return PS_OK;
}

const preset_store_t preset_cfg_store = {
    .ctx = NULL,
    .list = cfg_list,
    .list_rev = cfg_list_rev,
    .get = cfg_get,
    .put = cfg_put,
    .del = cfg_del,
    .preview = cfg_preview,
};

ps_result_t preset_cfg_select(uint8_t cat, uint8_t slot)
{
    category_t *c = category(cat);
    if (c == NULL || slot_name(cat, slot) == NULL) {
        return PS_NOT_FOUND;
    }
    if (c->active != slot) {
        c->active = slot;
        s.set_dirty = true;
        mark();
    }
    if (cat == UP_CAT_OVERLAY) {
        overlay_values(slot, &s.overlay);   /* also ends an overlay being tried */
    } else {
        s.preview_on = false;               /* selecting a pattern ends "try on strip" */
    }
    return PS_OK;
}

ps_result_t preset_cfg_dash_set_overlay(const up_overlay_t *values, uint8_t *slot_out)
{
    category_t *c = &s.cat[UP_CAT_OVERLAY];
    uint8_t slot = c->active;
    const char *name = slot_name(UP_CAT_OVERLAY, slot);
    if (name == NULL) {
        return PS_NOT_FOUND;
    }
    slot_t *u;
    if (is_builtin(c, slot)) {
        int free_slot = -1;
        const char *names[PRESET_CFG_OVERLAY_BUILTIN + PRESET_CFG_OVERLAY_USER];
        size_t n = 0;
        for (int i = 0; i < c->builtin_slots + c->user_slots; i++) {
            const char *nm = slot_name(UP_CAT_OVERLAY, (uint8_t)i);
            if (nm != NULL) {
                names[n++] = nm;
            } else if (is_user(c, (uint8_t)i) && free_slot < 0) {
                free_slot = i;
            }
        }
        if (free_slot < 0) {
            return PS_FULL;
        }
        u = user_slot(c, (uint8_t)free_slot);
        up_preset_copy_name(name, names, n, u->name);
        slot = (uint8_t)free_slot;
        c->active = slot;
        s.set_dirty = true;
    } else {
        u = user_slot(c, slot);
    }
    u->present = true;
    u->dirty = true;
    u->overlay = *values;
    u->revision = ++u->last_rev;
    s.overlay = *values;
    mark();
    *slot_out = slot;
    return PS_OK;
}

uint8_t preset_cfg_active(uint8_t cat)
{
    const category_t *c = category(cat);
    return c != NULL ? c->active : 0;
}

up_overlay_t preset_cfg_overlay(void)
{
    return s.overlay;
}

bool preset_cfg_pattern(ps_preset_t *out)
{
    if (s.preview_on) {
        memcpy(out, &s.preview, sizeof(*out));
        return true;
    }
    uint16_t rev;
    return cfg_get(NULL, UP_CAT_PATTERN, s.cat[UP_CAT_PATTERN].active, out, &rev) == PS_OK;
}

const preset_cfg_settings_t *preset_cfg_settings(void)
{
    return &s.set;
}

void preset_cfg_set_settings(const preset_cfg_settings_t *values)
{
    preset_cfg_settings_t v = *values;
    settings_clamp(&v);
    if (memcmp(&v, &s.set, sizeof(v)) != 0) {
        s.set = v;
        s.set_dirty = true;
        mark();
    }
}

bool preset_cfg_poll(uint32_t now_ms)
{
    if (s.changed) {
        s.changed = false;
        s.t_change = now_ms;
        return false;
    }
    bool wrote = false;
    if (now_ms - s.t_change < PRESET_CFG_SAVE_DELAY_MS) {
        return false;
    }
    /* cleared also after an error: no retry on every poll */
    category_t *c = &s.cat[UP_CAT_OVERLAY];
    for (uint8_t i = 0; i < c->user_slots; i++) {
        slot_t *u = &c->user[i];
        if (u->dirty) {
            u->dirty = false;
            write_overlay(c, (uint8_t)(c->builtin_slots + i), u->revision, u->name, &u->overlay);
            wrote = true;
        }
    }
    if (s.set_dirty) {
        s.set_dirty = false;
        settings_write();
        wrote = true;
    }
    return wrote;
}

bool preset_cfg_failed(void)
{
    return s.failed;
}
