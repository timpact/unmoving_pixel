/* Host test of the preset and settings store of core (ADR 0011–0013, 0018, 0020). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "preset_cfg.h"
#include "up_presets_builtin.h"
#include "up_proto.h"
#include "up_strip.h"

/* ---- fake flash: a few keys with blobs ------------------------------------------- */

typedef struct {
    char key[8];
    uint8_t *data;
    size_t len;
} entry_t;
static entry_t s_flash[64];
static int s_writes;
static bool s_fail;

static entry_t *find(const char *key)
{
    for (int i = 0; i < 64; i++) {
        if (s_flash[i].data != NULL && strcmp(s_flash[i].key, key) == 0) {
            return &s_flash[i];
        }
    }
    return NULL;
}

static int kv_read(void *ctx, const char *key, uint8_t *buf, size_t max)
{
    (void)ctx;
    entry_t *e = find(key);
    if (e == NULL || e->len > max) {
        return -1;
    }
    memcpy(buf, e->data, e->len);
    return (int)e->len;
}

static bool kv_write(void *ctx, const char *key, const uint8_t *buf, size_t len)
{
    (void)ctx;
    if (s_fail) {
        return false;
    }
    entry_t *e = find(key);
    for (int i = 0; e == NULL && i < 64; i++) {
        if (s_flash[i].data == NULL) {
            e = &s_flash[i];
        }
    }
    assert(e != NULL && strlen(key) < 8);
    free(e->data);
    strcpy(e->key, key);
    e->data = malloc(len);
    memcpy(e->data, buf, len);
    e->len = len;
    s_writes++;
    return true;
}

static const preset_cfg_kv_t k_kv = {NULL, kv_read, kv_write};
static const preset_store_t *st = &preset_cfg_store;
static ps_preset_t a, b;

static void restart(void)
{
    preset_cfg_init(&k_kv);
}

static void make_pattern(ps_preset_t *p, const char *name, unsigned count, unsigned seed)
{
    memset(p, 0, sizeof(*p));
    p->category = UP_CAT_PATTERN;
    strcpy(p->name, name);
    p->segment_count = (uint16_t)count;
    for (unsigned i = 0; i < count; i++) {
        p->segments[i] = (up_segment_t){(uint16_t)(1 + (i * 7 + seed) % 300), (uint8_t)((i + seed) % 101), (uint8_t)(i * 3), (uint8_t)(seed + i),
                                        (uint8_t)(255 - i)};
    }
}

/* same preset: only the segments in use count */
static bool same(const ps_preset_t *x, const ps_preset_t *y)
{
    return x->category == y->category && strcmp(x->name, y->name) == 0 && x->segment_count == y->segment_count &&
           memcmp(&x->overlay, &y->overlay, sizeof(x->overlay)) == 0 &&
           memcmp(x->segments, y->segments, sizeof(up_segment_t) * x->segment_count) == 0;
}

static const ps_entry_t *entry(uint8_t cat, uint8_t slot)
{
    static ps_entry_t list[PS_MAX_SLOTS];
    int n = st->list(NULL, cat, list, PS_MAX_SLOTS);
    for (int i = 0; i < n; i++) {
        if (list[i].slot == slot) {
            return &list[i];
        }
    }
    return NULL;
}

static void test_defaults(void)
{
    restart();
    const preset_cfg_settings_t *s = preset_cfg_settings();
    assert(s->brightness == 50 && s->main_leds == UP_STRIP_MAIN_DEF && s->front_leds == UP_STRIP_END_DEF && s->layout_flags == 0);
    assert(s->light_brightness == 60 && s->brake_enabled == 1 && s->brake_threshold == 10);
    assert(preset_cfg_active(UP_CAT_PATTERN) == 0 && preset_cfg_active(UP_CAT_OVERLAY) == 0);
    assert(st->list_rev(NULL) == 1);
    static ps_entry_t list[PS_MAX_SLOTS];
    assert(st->list(NULL, UP_CAT_PATTERN, list, PS_MAX_SLOTS) == up_builtin_pattern_count + PRESET_CFG_PATTERN_USER);
    assert(st->list(NULL, UP_CAT_OVERLAY, list, PS_MAX_SLOTS) == up_builtin_overlay_count + PRESET_CFG_OVERLAY_USER);
    assert(entry(UP_CAT_PATTERN, 0)->kind == PS_BUILTIN && entry(UP_CAT_PATTERN, 0)->length_cm > 0);
    assert(entry(UP_CAT_PATTERN, 16)->kind == PS_EMPTY && entry(UP_CAT_PATTERN, 16)->revision == 0);
    assert(preset_cfg_pattern(&a) && a.segment_count == up_builtin_patterns[0].segment_count);
    up_overlay_t o = preset_cfg_overlay();
    assert(memcmp(&o, &up_builtin_overlays[0].overlay, sizeof(o)) == 0);
    assert(s_writes == 0 && !preset_cfg_poll(10000) && s_writes == 0);   /* nothing to write */
}

static void test_patterns(void)
{
    uint16_t rev = 0, r2;
    make_pattern(&a, "Voll", UP_PATTERN_MAX_SEGMENTS, 3);
    assert(st->put(NULL, UP_CAT_PATTERN, 0, PS_REV_NEW, &a, &rev) == PS_READ_ONLY);
    assert(st->put(NULL, UP_CAT_PATTERN, 48, PS_REV_NEW, &a, &rev) == PS_NO_SLOT);
    assert(st->put(NULL, UP_CAT_PATTERN, 16, 1, &a, &rev) == PS_CONFLICT);
    assert(s_writes == 0);
    assert(st->put(NULL, UP_CAT_PATTERN, 16, PS_REV_NEW, &a, &rev) == PS_OK && rev == 1 && s_writes == 1);
    assert(st->list_rev(NULL) == 2);
    assert(st->get(NULL, UP_CAT_PATTERN, 16, &b, &r2) == PS_OK && r2 == 1);
    assert(same(&a, &b));
    uint32_t length = 0;
    for (int i = 0; i < UP_PATTERN_MAX_SEGMENTS; i++) {
        length += a.segments[i].length_cm;
    }
    assert(entry(UP_CAT_PATTERN, 16)->kind == PS_USER && entry(UP_CAT_PATTERN, 16)->length_cm == length);
    assert(strcmp(entry(UP_CAT_PATTERN, 16)->name, "Voll") == 0);

    /* the same after a restart, read from flash */
    restart();
    assert(st->get(NULL, UP_CAT_PATTERN, 16, &b, &r2) == PS_OK && r2 == 1 && same(&a, &b));
    assert(entry(UP_CAT_PATTERN, 16)->length_cm == length && st->list_rev(NULL) == 2);

    /* overwrite: needs the current revision */
    make_pattern(&a, "Sechzehn Zeichen", 3, 9);
    assert(st->put(NULL, UP_CAT_PATTERN, 16, PS_REV_NEW, &a, &rev) == PS_CONFLICT);
    assert(st->put(NULL, UP_CAT_PATTERN, 16, 1, &a, &rev) == PS_OK && rev == 2);
    assert(st->get(NULL, UP_CAT_PATTERN, 16, &b, &r2) == PS_OK && r2 == 2 && same(&a, &b));

    /* select it, delete it: slot 0 becomes active; the revision goes on after delete and restart */
    assert(preset_cfg_select(UP_CAT_PATTERN, 17) == PS_NOT_FOUND);
    assert(preset_cfg_select(UP_CAT_PATTERN, 16) == PS_OK && preset_cfg_active(UP_CAT_PATTERN) == 16);
    assert(preset_cfg_pattern(&b) && same(&a, &b));
    uint16_t list_rev = st->list_rev(NULL);
    assert(st->del(NULL, UP_CAT_PATTERN, 0) == PS_READ_ONLY && st->del(NULL, UP_CAT_PATTERN, 20) == PS_NOT_FOUND);
    assert(st->del(NULL, UP_CAT_PATTERN, 16) == PS_OK && preset_cfg_active(UP_CAT_PATTERN) == 0);
    assert(st->list_rev(NULL) != list_rev);
    assert(st->get(NULL, UP_CAT_PATTERN, 16, &b, &r2) == PS_NOT_FOUND && entry(UP_CAT_PATTERN, 16)->kind == PS_EMPTY);
    list_rev = st->list_rev(NULL);
    restart();
    assert(entry(UP_CAT_PATTERN, 16)->kind == PS_EMPTY && st->list_rev(NULL) == list_rev);
    assert(st->put(NULL, UP_CAT_PATTERN, 16, PS_REV_NEW, &a, &rev) == PS_OK && rev == 4);

    /* a failed write changes nothing */
    make_pattern(&b, "Fehler", 5, 1);
    s_fail = true;
    assert(st->put(NULL, UP_CAT_PATTERN, 16, 4, &b, &rev) == PS_FAIL && preset_cfg_failed());
    assert(st->put(NULL, UP_CAT_PATTERN, 17, PS_REV_NEW, &b, &rev) == PS_FAIL && entry(UP_CAT_PATTERN, 17)->kind == PS_EMPTY);
    assert(st->del(NULL, UP_CAT_PATTERN, 16) == PS_FAIL);
    s_fail = false;
    assert(st->get(NULL, UP_CAT_PATTERN, 16, &b, &r2) == PS_OK && r2 == 4 && same(&a, &b));
    assert(st->put(NULL, UP_CAT_PATTERN, 17, PS_REV_NEW, &a, &rev) == PS_OK && !preset_cfg_failed());

    /* a pattern without segments is refused */
    a.segment_count = 0;
    assert(st->put(NULL, UP_CAT_PATTERN, 18, PS_REV_NEW, &a, &rev) == PS_FAIL);
}

static void test_preview(void)
{
    make_pattern(&a, "Probe", 4, 2);
    assert(st->preview(NULL, UP_CAT_PATTERN, &a) == PS_OK);
    assert(preset_cfg_pattern(&b) && same(&a, &b));
    assert(preset_cfg_active(UP_CAT_PATTERN) == 0);
    int w = s_writes;
    assert(preset_cfg_select(UP_CAT_PATTERN, 0) == PS_OK);   /* ends the preview */
    assert(preset_cfg_pattern(&b) && strcmp(b.name, up_builtin_patterns[0].name) == 0);

    memset(&a, 0, sizeof(a));
    a.category = UP_CAT_OVERLAY;
    a.overlay = (up_overlay_t){UP_OVERLAY_TYPE_EDGE_FADE, 1, 2, 3, 4, 5};
    assert(st->preview(NULL, UP_CAT_OVERLAY, &a) == PS_OK);
    up_overlay_t o = preset_cfg_overlay();
    assert(memcmp(&o, &a.overlay, sizeof(o)) == 0);
    assert(preset_cfg_select(UP_CAT_OVERLAY, 0) == PS_OK);
    o = preset_cfg_overlay();
    assert(memcmp(&o, &up_builtin_overlays[0].overlay, sizeof(o)) == 0);
    assert(!preset_cfg_poll(50000) && !preset_cfg_poll(60000) && s_writes == w);   /* a preview never writes */
}

static void test_overlay_sliders_and_settings(void)
{
    uint8_t slot = 0;
    uint16_t rev;
    int w = s_writes;
    uint16_t list_rev = st->list_rev(NULL);
    /* slider on a built-in overlay: a copy in the first free user slot becomes active */
    up_overlay_t v = {UP_OVERLAY_TYPE_EDGE_FADE, 10, 90, 20, 100, 150};
    assert(preset_cfg_select(UP_CAT_OVERLAY, 1) == PS_OK);
    assert(preset_cfg_dash_set_overlay(&v, &slot) == PS_OK && slot == 8 && preset_cfg_active(UP_CAT_OVERLAY) == 8);
    char want[UP_PRESET_NAME_BYTES + 1];
    const char *names[] = {up_builtin_overlays[0].name, up_builtin_overlays[1].name, up_builtin_overlays[2].name, up_builtin_overlays[3].name};
    up_preset_copy_name(up_builtin_overlays[1].name, names, 4, want);
    assert(strcmp(entry(UP_CAT_OVERLAY, 8)->name, want) == 0 && entry(UP_CAT_OVERLAY, 8)->revision == 1);
    assert(st->list_rev(NULL) != list_rev);
    /* many slider steps: revisions go up, nothing is written until 2 s after the last one */
    for (uint32_t t = 1000; t < 4000; t += 50) {
        v.level_mid = (uint8_t)(t / 50);
        assert(preset_cfg_dash_set_overlay(&v, &slot) == PS_OK && slot == 8);
        assert(!preset_cfg_poll(t) && s_writes == w);
    }
    up_overlay_t o = preset_cfg_overlay();
    assert(memcmp(&o, &v, sizeof(o)) == 0);
    assert(!preset_cfg_poll(3950 + 1999) && s_writes == w);
    assert(preset_cfg_poll(3950 + 2000) && s_writes == w + 2);   /* the overlay and the active slot */
    assert(!preset_cfg_poll(3950 + 2050) && s_writes == w + 2);
    uint16_t slider_rev = entry(UP_CAT_OVERLAY, 8)->revision;
    assert(slider_rev == 61);
    list_rev = st->list_rev(NULL);

    restart();
    assert(preset_cfg_active(UP_CAT_OVERLAY) == 8 && entry(UP_CAT_OVERLAY, 8)->revision == slider_rev && st->list_rev(NULL) == list_rev);
    o = preset_cfg_overlay();
    assert(memcmp(&o, &v, sizeof(o)) == 0);
    assert(st->get(NULL, UP_CAT_OVERLAY, 8, &a, &rev) == PS_OK && rev == slider_rev && memcmp(&a.overlay, &v, sizeof(v)) == 0);
    assert(strcmp(a.name, want) == 0);

    /* the editor saves the overlay: at once, and the values take effect because it is active */
    a.overlay.level_mid = 77;
    w = s_writes;
    assert(st->put(NULL, UP_CAT_OVERLAY, 8, slider_rev, &a, &rev) == PS_OK && rev == slider_rev + 1 && s_writes == w + 1);
    assert(preset_cfg_overlay().level_mid == 77);

    /* all user slots taken: a slider on a built-in overlay changes nothing */
    for (uint8_t i = 9; i < 16; i++) {
        assert(st->put(NULL, UP_CAT_OVERLAY, i, PS_REV_NEW, &a, &rev) == PS_OK);
    }
    assert(preset_cfg_select(UP_CAT_OVERLAY, 2) == PS_OK);
    assert(preset_cfg_dash_set_overlay(&v, &slot) == PS_FULL && preset_cfg_active(UP_CAT_OVERLAY) == 2);
    o = preset_cfg_overlay();
    assert(memcmp(&o, &up_builtin_overlays[2].overlay, sizeof(o)) == 0);
    /* deleting the active user overlay selects slot 0 */
    assert(preset_cfg_select(UP_CAT_OVERLAY, 9) == PS_OK && st->del(NULL, UP_CAT_OVERLAY, 9) == PS_OK);
    assert(preset_cfg_active(UP_CAT_OVERLAY) == 0);
    preset_cfg_poll(100000);
    preset_cfg_poll(103000);

    /* settings: clamped, written once after the delay, kept over a restart */
    w = s_writes;
    preset_cfg_settings_t set = {80, 101, 8, 0, UP_LAYOUT_LEFT_DATA_FRONT, 100, 0, 30};
    preset_cfg_set_settings(&set);
    set.brightness = 81;
    preset_cfg_set_settings(&set);
    assert(preset_cfg_select(UP_CAT_PATTERN, 17) == PS_OK);
    assert(!preset_cfg_poll(200000) && !preset_cfg_poll(201999) && s_writes == w);
    assert(preset_cfg_poll(202000) && s_writes == w + 1);
    preset_cfg_set_settings(&set);   /* unchanged: no write */
    assert(!preset_cfg_poll(300000) && !preset_cfg_poll(310000) && s_writes == w + 1);
    restart();
    assert(memcmp(preset_cfg_settings(), &set, sizeof(set)) == 0);
    assert(preset_cfg_active(UP_CAT_PATTERN) == 17 && preset_cfg_active(UP_CAT_OVERLAY) == 0);
    preset_cfg_settings_t bad = {200, 10, 20, 20, 0xFF, 0, 7, 99};
    preset_cfg_set_settings(&bad);
    const preset_cfg_settings_t *s = preset_cfg_settings();
    assert(s->brightness == 100 && s->main_leds == UP_STRIP_MAIN_MIN && s->front_leds == UP_STRIP_END_MAX && s->layout_flags == 3);
    assert(s->light_brightness == 10 && s->brake_enabled == 1 && s->brake_threshold == 30);

    /* a failed delayed write is reported and not repeated */
    preset_cfg_poll(400000);
    s_fail = true;
    w = s_writes;
    assert(preset_cfg_poll(402000) && preset_cfg_failed());
    assert(!preset_cfg_poll(410000));
    s_fail = false;
}

static void test_damaged_flash(void)
{
    /* the active pattern slot is gone, one blob is cut off, one has an unknown version */
    uint8_t junk[40] = {1, 1, 9, 0, 'x'};
    kv_write(NULL, "p17", junk, sizeof(junk));   /* 9 segments announced, none there */
    junk[0] = 99;
    kv_write(NULL, "p18", junk, 30);
    kv_write(NULL, "o10", junk, 3);
    uint8_t set[11] = {1, 50, 17, 10, 72, 4, 4, 0, 60, 1, 10};
    kv_write(NULL, "set", set, sizeof(set));
    restart();
    assert(entry(UP_CAT_PATTERN, 17)->kind == PS_EMPTY && entry(UP_CAT_PATTERN, 18)->kind == PS_EMPTY);
    assert(entry(UP_CAT_OVERLAY, 10)->kind == PS_EMPTY);
    assert(preset_cfg_active(UP_CAT_PATTERN) == 0 && preset_cfg_active(UP_CAT_OVERLAY) == 0);
    assert(preset_cfg_pattern(&a));
    /* the damaged slot can be written again; its revision counter is kept */
    uint16_t rev;
    make_pattern(&a, "Neu", 2, 0);
    assert(st->put(NULL, UP_CAT_PATTERN, 17, PS_REV_NEW, &a, &rev) == PS_OK && rev == 10);
    /* settings of an unknown version: defaults */
    set[0] = 2;
    kv_write(NULL, "set", set, sizeof(set));
    restart();
    assert(preset_cfg_settings()->brightness == 50);
}

int main(void)
{
    test_defaults();
    test_patterns();
    test_preview();
    test_overlay_sliders_and_settings();
    test_damaged_flash();
    printf("test_preset_cfg: ok\n");
    return 0;
}
