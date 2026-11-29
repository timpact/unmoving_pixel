/* UART link to core, dash side, see link.h. */
#include "link.h"

#include <string.h>

#include "up_proto.h"
#include "up_strip.h"

#define QUEUE_LEN         24
#define LIST_TIMEOUT_MS   1000
#define CALIB_TIMEOUT_MS  600    /* no CALIB_STATUS any more → calibration idle */
#define NOTICE_MS         5000
#define SMOOTH_MS         300.0f /* speed display smoothing (ADR: 200–500 ms) */
#define ACK_TIMEOUT       0xFE   /* internal: no ACK after all attempts */
#define GET_ATTEMPTS      3
#define DRAIN_QUIET_MS    150    /* a burst of core is over after this pause */

typedef struct {
    ps_entry_t entries[PS_MAX_SLOTS];
    int count;
    bool valid;
    uint16_t rev;              /* preset_list_rev the list belongs to */
    bool fetching;
    bool acked;                /* ACK of our request seen: list frames belong to it */
    uint16_t fetch_rev;
    uint32_t fetch_ms;         /* request sent, or last list frame */
    uint32_t generation;       /* completed fetches */
    ps_entry_t staging[PS_MAX_SLOTS];
} list_t;

typedef enum { TR_NONE, TR_GET, TR_PUT, TR_DELETE } tr_kind_t;
typedef enum { PH_ACK, PH_HEADER, PH_CHUNKS, PH_DRAIN, PH_LIST, PH_DONE } tr_phase_t;

typedef struct {
    tr_kind_t kind;
    tr_phase_t phase;
    uint8_t category, slot;
    uint16_t base_rev;
    ps_preset_t *out;          /* get */
    up_preset_header_t header;
    size_t bytes;              /* get: received, put: total */
    uint16_t next_chunk;
    uint8_t attempts;          /* get: whole request */
    uint32_t list_generation;  /* put: list fetched after the commit */
    uint32_t deadline_ms;
    uint32_t last_chunk_ms;    /* get: drain phase */
    ps_result_t result;
    uint16_t revision;
} transfer_t;

/* packed segments of the running transfer (~12 KB, PSRAM on the device) */
static uint8_t *s_packed;

typedef struct {
    const link_io_t *io;
    uint32_t now;
    up_parser_t parser;
    bool have_rx;
    uint32_t last_rx_ms;
    bool up;

    bool have_status;
    up_status_t status;
    uint32_t last_status_ms;
    float speed_smooth;

    bool have_settings;
    up_settings_t settings;

    list_t lists[2];

    bool calib_active;
    up_calib_status_t calib;
    uint32_t calib_ms;
    up_calib_history_t history;

    uint32_t notice_until;
    bool notice;

    /* commands */
    up_msg_t queue[QUEUE_LEN];
    int q_head, q_count;
    bool busy;
    up_msg_t inflight;
    uint8_t frame[UP_FRAME_MAX];
    size_t frame_len;
    uint8_t attempts;
    uint32_t sent_ms;
    uint8_t seq;

    transfer_t tr;
} link_state_t;

static link_state_t s;

/* ---- command queue ------------------------------------------------------------- */

static bool coalesce(uint8_t type)
{
    return type == UP_CMD_SET_BRIGHTNESS || type == UP_CMD_SET_OVERLAY || type == UP_CMD_SET_STRIP_LAYOUT ||
           type == UP_CMD_SET_LIGHT_SETTINGS;
}

static bool enqueue(const up_msg_t *m)
{
    if (!s.up) {
        return false;
    }
    if (coalesce(m->type)) {
        for (int i = 0; i < s.q_count; i++) {
            up_msg_t *q = &s.queue[(s.q_head + i) % QUEUE_LEN];
            if (q->type == m->type) {
                *q = *m;   /* not sent yet: send only the newest value */
                return true;
            }
        }
    }
    if (s.q_count == QUEUE_LEN) {
        return false;
    }
    s.queue[(s.q_head + s.q_count) % QUEUE_LEN] = *m;
    s.q_count++;
    return true;
}

static void transmit(void)
{
    s.io->write(s.io->ctx, s.frame, s.frame_len);
    s.sent_ms = s.now;
}

/* core is sending a block of frames (preset, list): ACKs to new commands would
   queue up behind it and time out, so nothing is sent until it is through */
static bool burst_active(void)
{
    if (s.tr.kind == TR_GET && (s.tr.phase == PH_HEADER || s.tr.phase == PH_CHUNKS || s.tr.phase == PH_DRAIN)) {
        return true;
    }
    for (int i = 0; i < 2; i++) {
        if (s.lists[i].fetching && s.lists[i].acked) {
            return true;
        }
    }
    return false;
}

static void pump(void)
{
    if (s.busy || s.q_count == 0 || !s.up || burst_active()) {
        return;
    }
    s.inflight = s.queue[s.q_head];
    s.q_head = (s.q_head + 1) % QUEUE_LEN;
    s.q_count--;
    s.inflight.seq = ++s.seq;
    s.frame_len = up_msg_frame(&s.inflight, s.frame);
    if (s.frame_len == 0) {
        return;   /* invalid message: dropped */
    }
    s.busy = true;
    s.attempts = 1;
    transmit();
}

static void cmd(uint8_t type)
{
    up_msg_t m = {.type = type};
    enqueue(&m);
}

/* ---- preset transfers ------------------------------------------------------------ */

static ps_result_t result_of(uint8_t ack)
{
    switch (ack) {
    case UP_ACK_OK:           return PS_OK;
    case UP_ACK_CONFLICT:     return PS_CONFLICT;
    case UP_ACK_READ_ONLY:    return PS_READ_ONLY;
    case UP_ACK_NOT_FOUND:    return PS_NOT_FOUND;
    case UP_ACK_NO_FREE_SLOT: return PS_FULL;
    default:                  return PS_FAIL;
    }
}

static void tr_finish(ps_result_t r)
{
    s.tr.result = r;
    s.tr.phase = PH_DONE;
}

static void tr_send_get(void)
{
    up_msg_t m = {.type = UP_CMD_GET_PRESET};
    m.u.preset_ref.category = s.tr.category;
    m.u.preset_ref.slot = s.tr.slot;
    s.tr.phase = PH_ACK;
    s.tr.bytes = 0;
    s.tr.next_chunk = 0;
    if (!enqueue(&m)) {
        tr_finish(PS_FAIL);
    }
}

static void tr_retry_get(void)
{
    if (++s.tr.attempts < GET_ATTEMPTS) {
        tr_send_get();
    } else {
        tr_finish(PS_FAIL);
    }
}

static void tr_send_next_put(void)
{
    up_msg_t m;
    size_t off = (size_t)s.tr.next_chunk * UP_CHUNK_MAX;
    if (s.tr.category == UP_CAT_PATTERN && off < s.tr.bytes) {
        m.type = UP_CMD_PRESET_CHUNK;
        m.u.chunk.chunk_index = s.tr.next_chunk++;
        m.u.chunk.len = (uint8_t)(s.tr.bytes - off < UP_CHUNK_MAX ? s.tr.bytes - off : UP_CHUNK_MAX);
        memcpy(m.u.chunk.data, s_packed + off, m.u.chunk.len);
    } else {
        m.type = UP_CMD_PRESET_COMMIT;
        s.tr.next_chunk = 0xFFFF;   /* commit sent */
    }
    if (!enqueue(&m)) {
        tr_finish(PS_FAIL);
    }
}

/* ACK of a command that belongs to the running transfer */
static void tr_on_ack(const up_msg_t *c, uint8_t status)
{
    if (s.tr.kind == TR_NONE || s.tr.phase == PH_DONE) {
        return;
    }
    if (s.tr.kind == TR_GET && c->type == UP_CMD_GET_PRESET) {
        if (status == UP_ACK_OK) {
            s.tr.phase = PH_HEADER;
            s.tr.last_chunk_ms = s.now;
        } else if (status == ACK_TIMEOUT) {
            tr_retry_get();
        } else {
            tr_finish(result_of(status));
        }
    } else if (s.tr.kind == TR_DELETE && c->type == UP_CMD_PRESET_DELETE) {
        tr_finish(result_of(status));
    } else if (s.tr.kind == TR_PUT &&
               (c->type == UP_CMD_PRESET_BEGIN || c->type == UP_CMD_PRESET_CHUNK || c->type == UP_CMD_PRESET_COMMIT)) {
        if (status != UP_ACK_OK) {
            tr_finish(result_of(status));
        } else if (c->type != UP_CMD_PRESET_COMMIT) {
            tr_send_next_put();
        } else if (s.tr.slot == UP_SLOT_PREVIEW) {
            tr_finish(PS_OK);
        } else {
            /* the new revision is in the preset list: fetch it */
            s.tr.phase = PH_LIST;
            s.tr.list_generation = s.lists[s.tr.category].generation;
            s.lists[s.tr.category].rev ^= 0x8000;   /* force a new fetch */
            s.lists[s.tr.category].fetching = false;
        }
    }
}

/* data of a request arrived although its ACK was lost: the request worked */
static void implicit_ack(uint8_t type)
{
    if (s.busy && s.inflight.type == type) {
        s.busy = false;
    }
}

static void tr_on_header(const up_preset_header_msg_t *h)
{
    if (s.tr.kind == TR_GET && s.tr.phase == PH_ACK && s.busy && s.inflight.type == UP_CMD_GET_PRESET) {
        implicit_ack(UP_CMD_GET_PRESET);
        s.tr.phase = PH_HEADER;
        s.tr.last_chunk_ms = s.now;
    }
    if (s.tr.kind != TR_GET || s.tr.phase != PH_HEADER || h->category != s.tr.category || h->slot != s.tr.slot) {
        return;
    }
    s.tr.header = h->header;
    s.tr.revision = h->revision;
    ps_preset_t *p = s.tr.out;
    memset(p, 0, sizeof(*p) - sizeof(p->segments));
    p->category = h->category;
    memcpy(p->name, h->header.name, sizeof(p->name));
    if (h->category == UP_CAT_OVERLAY) {
        p->overlay = h->header.overlay;
        tr_finish(PS_OK);
    } else if (h->header.segment_count < 1 || h->header.segment_count > UP_PATTERN_MAX_SEGMENTS) {
        tr_finish(PS_FAIL);
    } else {
        s.tr.phase = PH_CHUNKS;
        s.tr.last_chunk_ms = s.now;
    }
}

static void tr_on_chunk(const up_chunk_t *c)
{
    if (s.tr.kind != TR_GET || (s.tr.phase != PH_CHUNKS && s.tr.phase != PH_DRAIN)) {
        return;
    }
    size_t total = (size_t)s.tr.header.segment_count * UP_SEGMENT_SIZE;
    uint16_t last = (uint16_t)((total + UP_CHUNK_MAX - 1) / UP_CHUNK_MAX - 1);
    if (s.tr.phase == PH_DRAIN) {
        s.tr.last_chunk_ms = s.now;
        if (c->chunk_index >= last) {
            tr_retry_get();   /* the rest of the burst is through: ask again */
        }
        return;
    }
    if (c->chunk_index != s.tr.next_chunk || s.tr.bytes + c->len > total) {
        /* a chunk was lost: let the rest of the burst pass, then ask again */
        s.tr.phase = PH_DRAIN;
        s.tr.last_chunk_ms = s.now;
        if (c->chunk_index >= last) {
            tr_retry_get();
        }
        return;
    }
    s.tr.last_chunk_ms = s.now;
    memcpy(s_packed + s.tr.bytes, c->data, c->len);
    s.tr.bytes += c->len;
    s.tr.next_chunk++;
    if (s.tr.bytes < total) {
        return;
    }
    if (up_pattern_crc32(&s.tr.header, s_packed, total) != s.tr.header.crc32) {
        tr_retry_get();
        return;
    }
    ps_preset_t *p = s.tr.out;
    p->segment_count = s.tr.header.segment_count;
    for (int i = 0; i < p->segment_count; i++) {
        up_segment_unpack(s_packed + i * UP_SEGMENT_SIZE, &p->segments[i]);
    }
    tr_finish(PS_OK);
}

static bool tr_start(tr_kind_t kind, uint8_t cat, uint8_t slot)
{
    if (!s.up || s_packed == NULL || cat > UP_CAT_OVERLAY || (s.tr.kind != TR_NONE && s.tr.phase != PH_DONE)) {
        return false;
    }
    memset(&s.tr, 0, sizeof(s.tr));
    s.tr.kind = kind;
    s.tr.category = cat;
    s.tr.slot = slot;
    s.tr.deadline_ms = s.now + LINK_TRANSFER_MS;
    s.tr.result = PS_FAIL;
    return true;
}

bool link_transfer_get(uint8_t cat, uint8_t slot, ps_preset_t *out)
{
    if (!tr_start(TR_GET, cat, slot)) {
        return false;
    }
    s.tr.out = out;
    tr_send_get();
    return true;
}

bool link_transfer_put(uint8_t cat, uint8_t slot, uint16_t base_rev, const ps_preset_t *p)
{
    if (!tr_start(TR_PUT, cat, slot)) {
        return false;
    }
    up_msg_t m = {.type = UP_CMD_PRESET_BEGIN};
    up_preset_begin_t *b = &m.u.preset_begin;
    b->category = cat;
    b->slot = slot;
    b->expected_revision = base_rev;
    b->header.format_version = UP_PRESET_FORMAT;
    memcpy(b->header.name, p->name, sizeof(b->header.name));
    if (cat == UP_CAT_PATTERN) {
        b->header.segment_count = p->segment_count;
        for (int i = 0; i < p->segment_count; i++) {
            up_segment_pack(&p->segments[i], s_packed + i * UP_SEGMENT_SIZE);
        }
        s.tr.bytes = (size_t)p->segment_count * UP_SEGMENT_SIZE;
        b->header.crc32 = up_pattern_crc32(&b->header, s_packed, s.tr.bytes);
    } else {
        b->header.overlay = p->overlay;
    }
    s.tr.phase = PH_ACK;
    if (!enqueue(&m)) {
        tr_finish(PS_FAIL);
    }
    return true;
}

bool link_transfer_delete(uint8_t cat, uint8_t slot)
{
    if (!tr_start(TR_DELETE, cat, slot)) {
        return false;
    }
    up_msg_t m = {.type = UP_CMD_PRESET_DELETE};
    m.u.preset_ref.category = cat;
    m.u.preset_ref.slot = slot;
    s.tr.phase = PH_ACK;
    if (!enqueue(&m)) {
        tr_finish(PS_FAIL);
    }
    return true;
}

bool link_transfer_done(ps_result_t *result, uint16_t *revision)
{
    if (s.tr.kind == TR_NONE) {
        *result = PS_FAIL;
        return true;
    }
    if (s.tr.phase != PH_DONE) {
        return false;
    }
    *result = s.tr.result;
    if (revision != NULL) {
        *revision = s.tr.revision;
    }
    return true;
}

/* ---- frames from core ------------------------------------------------------------ */

static void on_ack(const up_ack_t *a)
{
    if (!s.busy || a->seq != s.inflight.seq) {
        return;   /* late ACK of an earlier attempt */
    }
    s.busy = false;
    if (s.inflight.type == UP_CMD_SET_OVERLAY && a->status == UP_ACK_NO_FREE_SLOT) {
        s.notice = true;
        s.notice_until = s.now + NOTICE_MS;
    }
    if (s.inflight.type == UP_CMD_GET_PRESET_LIST) {
        list_t *L = &s.lists[s.inflight.u.u8 & 1];
        if (a->status == UP_ACK_OK) {
            L->acked = true;   /* the list frames follow the ACK */
            L->fetch_ms = s.now;
        } else {
            L->fetching = false;
        }
    }
    tr_on_ack(&s.inflight, a->status);
}

static void on_list(const up_preset_list_t *l)
{
    if (l->category > UP_CAT_OVERLAY) {
        return;
    }
    list_t *L = &s.lists[l->category];
    if (L->fetching && !L->acked && l->index == 0 && s.busy && s.inflight.type == UP_CMD_GET_PRESET_LIST &&
        s.inflight.u.u8 == l->category) {
        implicit_ack(UP_CMD_GET_PRESET_LIST);
        L->acked = true;
    }
    if (L->fetching && L->acked) {
        L->fetch_ms = s.now;
    }
    if (!L->fetching || !L->acked) {
        return;   /* frames of an earlier request */
    }
    for (int i = 0; i < l->count && l->index + i < PS_MAX_SLOTS; i++) {
        const up_preset_entry_t *in = &l->entries[i];
        ps_entry_t *e = &L->staging[l->index + i];
        e->slot = in->slot;
        e->kind = in->flags & UP_PRESET_FLAG_BUILTIN ? PS_BUILTIN
                  : in->flags & UP_PRESET_FLAG_USER  ? PS_USER
                                                     : PS_EMPTY;
        e->revision = e->kind == PS_EMPTY ? 0 : in->revision;
        e->length_cm = in->length_cm;
        memcpy(e->name, in->name, sizeof(e->name));
        e->name[UP_PRESET_NAME_BYTES] = '\0';
    }
    if (l->index + l->count >= l->total) {
        L->count = l->total < PS_MAX_SLOTS ? l->total : PS_MAX_SLOTS;
        memcpy(L->entries, L->staging, sizeof(ps_entry_t) * (size_t)L->count);
        L->valid = true;
        L->rev = L->fetch_rev;
        L->fetching = false;
        L->generation++;
        if (s.tr.kind == TR_PUT && s.tr.phase == PH_LIST && l->category == s.tr.category &&
            L->generation > s.tr.list_generation) {
            s.tr.revision = 0;
            for (int i = 0; i < L->count; i++) {
                if (L->entries[i].slot == s.tr.slot) {
                    s.tr.revision = L->entries[i].revision;
                }
            }
            tr_finish(PS_OK);
        }
    }
}

static void on_link_up(void)
{
    s.q_count = 0;
    s.busy = false;
    s.lists[0].fetching = s.lists[1].fetching = false;
    s.lists[0].valid = s.lists[1].valid = false;
    cmd(UP_CMD_GET_SETTINGS);
    cmd(UP_CMD_GET_CALIB_HISTORY);
}

static void on_frame(uint8_t type, const uint8_t *payload, uint8_t len)
{
    up_msg_t m;
    if (type >= 0x80 || !up_msg_decode(type, payload, len, &m)) {
        return;
    }
    s.last_rx_ms = s.now;
    s.have_rx = true;
    if (!s.up) {
        s.up = true;
        on_link_up();
    }
    switch (type) {
    case UP_MSG_STATUS: {
        uint32_t dt = s.have_status ? s.now - s.last_status_ms : 0;
        if (dt > 200) dt = 200;
        float a = dt / (SMOOTH_MS + dt);
        s.speed_smooth = s.have_status ? s.speed_smooth + a * (m.u.status.speed_mm_s - s.speed_smooth)
                                       : m.u.status.speed_mm_s;
        s.status = m.u.status;
        s.have_status = true;
        s.last_status_ms = s.now;
        break;
    }
    case UP_MSG_SETTINGS:
        s.settings = m.u.settings;
        s.have_settings = true;
        break;
    case UP_MSG_PRESET_LIST:
        on_list(&m.u.preset_list);
        break;
    case UP_MSG_PRESET_HEADER:
        tr_on_header(&m.u.preset_header);
        break;
    case UP_MSG_PRESET_CHUNK:
        tr_on_chunk(&m.u.chunk);
        break;
    case UP_MSG_CALIB_STATUS:
        s.calib = m.u.calib_status;
        s.calib_active = true;
        s.calib_ms = s.now;
        break;
    case UP_MSG_CALIB_HISTORY:
        s.history = m.u.calib_history;
        break;
    case UP_MSG_ACK:
        on_ack(&m.u.ack);
        break;
    default:
        break;
    }
}

/* ---- public ---------------------------------------------------------------------- */

void link_init(const link_io_t *io)
{
    memset(&s, 0, sizeof(s));
    s.io = io;
    if (s_packed == NULL) {
        s_packed = ps_alloc(UP_PATTERN_MAX_SEGMENTS * UP_SEGMENT_SIZE);
    }
    up_parser_init(&s.parser);
}

void link_rx(const uint8_t *data, size_t len, uint32_t now_ms)
{
    s.now = now_ms;
    for (size_t i = 0; i < len; i++) {
        if (up_parser_feed(&s.parser, data[i], now_ms)) {
            on_frame(s.parser.type, s.parser.buf, s.parser.len);
        }
    }
    pump();
}

void link_poll(uint32_t now_ms)
{
    s.now = now_ms;
    if (s.up && now_ms - s.last_rx_ms >= LINK_TIMEOUT_MS) {
        s.up = false;   /* link lost: commands and transfer fail */
        s.q_count = 0;
        s.busy = false;
        if (s.tr.kind != TR_NONE && s.tr.phase != PH_DONE) {
            tr_finish(PS_FAIL);
        }
    }
    if (s.busy && now_ms - s.sent_ms >= LINK_ACK_TIMEOUT_MS) {
        if (s.attempts < LINK_ATTEMPTS) {
            s.attempts++;
            transmit();   /* same seq: core does not apply it twice */
        } else {
            s.busy = false;
            up_msg_t failed = s.inflight;
            if (failed.type == UP_CMD_GET_PRESET_LIST) {
                s.lists[failed.u.u8 & 1].fetching = false;
            }
            tr_on_ack(&failed, ACK_TIMEOUT);
        }
    }
    if (s.tr.kind == TR_GET && (s.tr.phase == PH_HEADER || s.tr.phase == PH_CHUNKS || s.tr.phase == PH_DRAIN) &&
        now_ms - s.tr.last_chunk_ms >= DRAIN_QUIET_MS) {
        tr_retry_get();   /* header or last chunks lost: the burst is over */
    }
    if (s.tr.kind != TR_NONE && s.tr.phase != PH_DONE && (int32_t)(now_ms - s.tr.deadline_ms) >= 0) {
        tr_finish(PS_FAIL);
    }
    /* preset lists: fetch again when core reports a new revision */
    for (uint8_t cat = 0; s.up && s.have_settings && cat < 2; cat++) {
        list_t *L = &s.lists[cat];
        uint32_t limit = L->acked ? DRAIN_QUIET_MS : LIST_TIMEOUT_MS;
        if (L->fetching && now_ms - L->fetch_ms >= limit) {
            L->fetching = false;   /* a list frame was lost: ask again */
        }
        if (!L->fetching && (!L->valid || L->rev != s.settings.preset_list_rev)) {
            up_msg_t m = {.type = UP_CMD_GET_PRESET_LIST};
            m.u.u8 = cat;
            if (enqueue(&m)) {
                L->fetching = true;
                L->acked = false;
                L->fetch_rev = s.settings.preset_list_rev;
                L->fetch_ms = now_ms;
            }
        }
    }
    if (s.calib_active && now_ms - s.calib_ms >= CALIB_TIMEOUT_MS) {
        s.calib_active = false;
    }
    if (s.notice && (int32_t)(now_ms - s.notice_until) >= 0) {
        s.notice = false;
    }
    pump();
}

bool link_up(void)
{
    return s.up;
}

void link_counters(uint32_t *total_mm, uint32_t *position_mm)
{
    *total_mm = s.status.total_mm;
    *position_mm = s.status.position_mm;
}

int link_list(uint8_t cat, ps_entry_t *out, int max)
{
    if (cat > UP_CAT_OVERLAY || !s.lists[cat].valid) {
        return 0;
    }
    int n = s.lists[cat].count < max ? s.lists[cat].count : max;
    memcpy(out, s.lists[cat].entries, sizeof(ps_entry_t) * (size_t)n);
    return n;
}

uint16_t link_list_rev(void)
{
    return s.settings.preset_list_rev;
}

static void fill_list(uint8_t cat, ui_preset_list_t *l)
{
    const list_t *L = &s.lists[cat];
    l->rev = (uint16_t)L->generation;
    l->count = 0;
    for (int i = 0; L->valid && i < L->count && l->count < UI_MAX_PRESETS; i++) {
        if (L->entries[i].kind == PS_EMPTY) {
            continue;
        }
        ui_preset_entry_t *e = &l->entries[l->count++];
        e->slot = L->entries[i].slot;
        e->builtin = L->entries[i].kind == PS_BUILTIN;
        memcpy(e->name, L->entries[i].name, UI_PRESET_NAME_LEN);
    }
}

void link_fill_model(ui_model_t *m)
{
    m->link_ok = s.up && s.have_status;
    m->speed_mm_s = (int16_t)(s.speed_smooth >= 0 ? s.speed_smooth + 0.5f : s.speed_smooth - 0.5f);
    m->trip_m = s.status.trip_m;
    m->total_m = s.status.total_m;
    m->battery_mv = s.status.battery_mv;
    m->lights = s.status.lights;

    const up_settings_t *st = &s.settings;
    m->global_brightness = st->global_brightness;
    m->overlay = st->overlay;
    m->active_pattern = st->active_pattern;
    m->active_overlay = st->active_overlay;
    m->main_leds = st->main_leds;
    m->front_leds = st->front_leds;
    m->rear_leds = st->rear_leds;
    m->layout_flags = st->layout_flags;
    m->strip_length_mm = UP_STRIP_MAIN_MM(st->main_leds);
    m->light_brightness = st->light_brightness;
    m->brake_enabled = (st->brake_flags & 1) != 0;
    m->brake_threshold = st->brake_threshold;
    m->led_notice = s.notice ? UI_LED_NOTICE_NO_FREE_SLOT : UI_LED_NOTICE_NONE;

    fill_list(UP_CAT_PATTERN, &m->patterns);
    fill_list(UP_CAT_OVERLAY, &m->overlays);

    m->calib_state = s.calib_active ? s.calib.state : UI_CALIB_IDLE;
    m->calib_counts = s.calib_active ? s.calib.counts : 0;
    m->calib_distance_mm = s.calib_active ? s.calib.distance_mm : 0;
    m->nm_per_count = s.history.nm_per_count;
    m->calib_history_count = s.history.count < UI_CALIB_HISTORY ? s.history.count : UI_CALIB_HISTORY;
    for (int i = 0; i < m->calib_history_count; i++) {
        const up_calib_entry_t *e = &s.history.entries[i];
        m->calib_history[i] = (ui_calib_entry_t){e->timestamp, e->total_m, e->ref_cm, e->counts, e->nm_per_count};
    }
}

/* ---- GUI actions ------------------------------------------------------------------ */

static void act_set_brightness(void *ctx, uint8_t percent)
{
    (void)ctx;
    up_msg_t m = {.type = UP_CMD_SET_BRIGHTNESS};
    m.u.u8 = percent;
    enqueue(&m);
}

static void act_set_overlay(void *ctx, const up_overlay_t *o)
{
    (void)ctx;
    up_msg_t m = {.type = UP_CMD_SET_OVERLAY};
    m.u.overlay = *o;
    enqueue(&m);
}

static void act_select_preset(void *ctx, uint8_t category, uint8_t slot)
{
    (void)ctx;
    up_msg_t m = {.type = UP_CMD_SELECT_PRESET};
    m.u.preset_ref.category = category;
    m.u.preset_ref.slot = slot;
    enqueue(&m);
}

static void act_calib_start(void *ctx) { (void)ctx; cmd(UP_CMD_CALIB_START); }
static void act_calib_stop(void *ctx) { (void)ctx; cmd(UP_CMD_CALIB_STOP); }
static void act_calib_discard(void *ctx) { (void)ctx; cmd(UP_CMD_CALIB_DISCARD); }

static void act_calib_apply(void *ctx, uint32_t ref_cm)
{
    (void)ctx;
    up_msg_t m = {.type = UP_CMD_CALIB_APPLY};
    uint32_t t = 0;
    m.u.calib_apply.ref_cm = ref_cm;
    m.u.calib_apply.timestamp = s.io->time_now != NULL && s.io->time_now(s.io->ctx, &t) ? t : 0;
    enqueue(&m);
}

static void act_set_signal(void *ctx, uint8_t signal)
{
    (void)ctx;
    up_msg_t m = {.type = UP_CMD_SET_SIGNAL};
    m.u.u8 = signal;
    enqueue(&m);
}

static void act_set_light(void *ctx, bool on)
{
    (void)ctx;
    up_msg_t m = {.type = UP_CMD_SET_LIGHT};
    m.u.u8 = on ? 1 : 0;
    enqueue(&m);
}

static void act_set_strip_layout(void *ctx, uint8_t main_leds, uint8_t front, uint8_t rear, uint8_t flags)
{
    (void)ctx;
    up_msg_t m = {.type = UP_CMD_SET_STRIP_LAYOUT};
    m.u.strip_layout.main_leds = main_leds;
    m.u.strip_layout.front_leds = front;
    m.u.strip_layout.rear_leds = rear;
    m.u.strip_layout.layout_flags = flags;
    enqueue(&m);
}

static void act_set_light_settings(void *ctx, uint8_t brightness, bool brake_enabled, uint8_t threshold)
{
    (void)ctx;
    up_msg_t m = {.type = UP_CMD_SET_LIGHT_SETTINGS};
    m.u.light_settings.brightness = brightness;
    m.u.light_settings.brake_flags = brake_enabled ? 1 : 0;
    m.u.light_settings.brake_threshold = threshold;
    enqueue(&m);
}

const ui_actions_t link_actions = {
    .ctx = NULL,
    .set_brightness = act_set_brightness,
    .set_overlay = act_set_overlay,
    .select_preset = act_select_preset,
    .calib_start = act_calib_start,
    .calib_stop = act_calib_stop,
    .calib_apply = act_calib_apply,
    .calib_discard = act_calib_discard,
    .set_signal = act_set_signal,
    .set_light = act_set_light,
    .set_strip_layout = act_set_strip_layout,
    .set_light_settings = act_set_light_settings,
};
