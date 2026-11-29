/* Protocol handler of core, see core_link.h. */
#include "core_link.h"

#include <stdlib.h>
#include <string.h>

/* preset transfer from dash (PRESET_BEGIN … COMMIT) */
typedef struct {
    bool active;
    uint8_t category;
    uint8_t slot;                 /* UP_SLOT_PREVIEW = try only */
    uint16_t expected_revision;
    up_preset_header_t header;
    uint16_t next_chunk;
    size_t bytes;                 /* received segment bytes */
    uint8_t *data;                /* packed segments, UP_PATTERN_MAX_SEGMENTS * 6 */
} transfer_t;

static struct {
    const core_link_backend_t *b;
    up_parser_t parser;
    uint32_t next_status_ms;
    uint32_t next_calib_ms;
    bool settings_sent;
    up_settings_t last_settings;
    bool have_last_cmd;
    uint8_t last_seq;
    uint8_t last_type;
    uint8_t last_status;
    transfer_t tr;
    ps_preset_t *preset;          /* work buffer (~12 KB) */
    uint8_t *pack;                /* packed segments for GET_PRESET */
} s;

static void send(const up_msg_t *m)
{
    uint8_t frame[UP_FRAME_MAX];
    size_t n = up_msg_frame(m, frame);
    if (n > 0) {
        s.b->write(s.b->ctx, frame, n);
    }
}

static void send_ack(uint8_t seq, uint8_t status)
{
    up_msg_t m = {.type = UP_MSG_ACK};
    m.u.ack.seq = seq;
    m.u.ack.status = status;
    send(&m);
}

static void send_settings(void)
{
    up_msg_t m = {.type = UP_MSG_SETTINGS};
    s.b->get_settings(s.b->ctx, &m.u.settings);
    m.u.settings.protocol_version = UP_PROTO_VERSION;
    s.last_settings = m.u.settings;
    s.settings_sent = true;
    send(&m);
}

static void send_calib_history(void)
{
    up_msg_t m = {.type = UP_MSG_CALIB_HISTORY};
    s.b->get_calib_history(s.b->ctx, &m.u.calib_history);
    send(&m);
}

void core_link_init(const core_link_backend_t *backend)
{
    free(s.tr.data);
    free(s.preset);
    free(s.pack);
    memset(&s, 0, sizeof(s));
    s.b = backend;
    up_parser_init(&s.parser);
    s.tr.data = ps_alloc(UP_PATTERN_MAX_SEGMENTS * UP_SEGMENT_SIZE);
    s.preset = ps_alloc(sizeof(ps_preset_t));
    s.pack = ps_alloc(UP_PATTERN_MAX_SEGMENTS * UP_SEGMENT_SIZE);
}

/* ---- presets ------------------------------------------------------------------- */

static uint8_t ack_of(ps_result_t r)
{
    switch (r) {
    case PS_OK:        return UP_ACK_OK;
    case PS_CONFLICT:  return UP_ACK_CONFLICT;
    case PS_READ_ONLY: return UP_ACK_READ_ONLY;
    case PS_NOT_FOUND: return UP_ACK_NOT_FOUND;
    case PS_FULL:      return UP_ACK_NO_FREE_SLOT;
    default:           return UP_ACK_INVALID;
    }
}

static void send_list(uint8_t cat)
{
    static ps_entry_t entries[PS_MAX_SLOTS];
    int n = s.b->store->list(s.b->store->ctx, cat, entries, PS_MAX_SLOTS);
    int index = 0;
    do {   /* an empty list is still sent once (total 0) */
        up_msg_t m = {.type = UP_MSG_PRESET_LIST};
        up_preset_list_t *l = &m.u.preset_list;
        l->category = cat;
        l->total = (uint8_t)n;
        l->index = (uint8_t)index;
        l->count = (uint8_t)(n - index < UP_PRESET_LIST_MAX ? n - index : UP_PRESET_LIST_MAX);
        for (int i = 0; i < l->count; i++) {
            const ps_entry_t *e = &entries[index + i];
            up_preset_entry_t *o = &l->entries[i];
            o->slot = e->slot;
            o->flags = e->kind == PS_BUILTIN ? UP_PRESET_FLAG_BUILTIN
                       : e->kind == PS_USER  ? UP_PRESET_FLAG_USER
                                             : UP_PRESET_FLAG_EMPTY;
            o->revision = e->revision;
            o->length_cm = e->length_cm;
            memcpy(o->name, e->name, sizeof(o->name));
        }
        send(&m);
        index += l->count;
    } while (index < n);
}

static void header_of(const ps_preset_t *p, up_preset_header_t *h, uint8_t *packed)
{
    memset(h, 0, sizeof(*h));
    h->format_version = UP_PRESET_FORMAT;
    memcpy(h->name, p->name, sizeof(h->name));
    if (p->category == UP_CAT_PATTERN) {
        h->segment_count = p->segment_count;
        for (int i = 0; i < p->segment_count; i++) {
            up_segment_pack(&p->segments[i], packed + i * UP_SEGMENT_SIZE);
        }
        h->crc32 = up_pattern_crc32(h, packed, (size_t)p->segment_count * UP_SEGMENT_SIZE);
    } else {
        h->overlay = p->overlay;
    }
}

/* GET_PRESET: ACK, then PRESET_HEADER and the chunks */
static uint8_t get_preset(uint8_t seq, uint8_t cat, uint8_t slot)
{
    uint16_t rev;
    ps_result_t r = s.b->store->get(s.b->store->ctx, cat, slot, s.preset, &rev);
    if (r != PS_OK) {
        return ack_of(r);
    }
    send_ack(seq, UP_ACK_OK);
    up_msg_t m = {.type = UP_MSG_PRESET_HEADER};
    m.u.preset_header.category = cat;
    m.u.preset_header.slot = slot;
    m.u.preset_header.revision = rev;
    header_of(s.preset, &m.u.preset_header.header, s.pack);
    send(&m);
    if (cat == UP_CAT_PATTERN) {
        size_t total = (size_t)s.preset->segment_count * UP_SEGMENT_SIZE;
        uint16_t index = 0;
        for (size_t off = 0; off < total; off += UP_CHUNK_MAX, index++) {
            up_msg_t c = {.type = UP_MSG_PRESET_CHUNK};
            c.u.chunk.chunk_index = index;
            c.u.chunk.len = (uint8_t)(total - off < UP_CHUNK_MAX ? total - off : UP_CHUNK_MAX);
            memcpy(c.u.chunk.data, s.pack + off, c.u.chunk.len);
            send(&c);
        }
    }
    return 0xFF;   /* ACK already sent */
}

/* is a write to this slot possible at all (before the data is sent)? */
static uint8_t check_target(uint8_t cat, uint8_t slot, uint16_t expected)
{
    static ps_entry_t entries[PS_MAX_SLOTS];
    if (slot == UP_SLOT_PREVIEW) {
        return UP_ACK_OK;
    }
    int n = s.b->store->list(s.b->store->ctx, cat, entries, PS_MAX_SLOTS);
    for (int i = 0; i < n; i++) {
        if (entries[i].slot != slot) {
            continue;
        }
        if (entries[i].kind == PS_BUILTIN) {
            return UP_ACK_READ_ONLY;
        }
        uint16_t current = entries[i].kind == PS_EMPTY ? UP_REVISION_NEW : entries[i].revision;
        return current == expected ? UP_ACK_OK : UP_ACK_CONFLICT;
    }
    return UP_ACK_INVALID;   /* no such slot */
}

static uint8_t preset_begin(const up_preset_begin_t *b)
{
    s.tr.active = false;   /* a new BEGIN replaces an unfinished transfer */
    if (b->category > UP_CAT_OVERLAY || b->header.format_version != UP_PRESET_FORMAT) {
        return UP_ACK_INVALID;
    }
    if (b->category == UP_CAT_PATTERN &&
        (b->header.segment_count < 1 || b->header.segment_count > UP_PATTERN_MAX_SEGMENTS)) {
        return UP_ACK_INVALID;
    }
    uint8_t st = check_target(b->category, b->slot, b->expected_revision);
    if (st != UP_ACK_OK) {
        return st;
    }
    s.tr.active = true;
    s.tr.category = b->category;
    s.tr.slot = b->slot;
    s.tr.expected_revision = b->expected_revision;
    s.tr.header = b->header;
    s.tr.next_chunk = 0;
    s.tr.bytes = 0;
    return UP_ACK_OK;
}

static uint8_t preset_chunk(const up_chunk_t *c)
{
    if (!s.tr.active || s.tr.category != UP_CAT_PATTERN || c->chunk_index != s.tr.next_chunk) {
        return UP_ACK_OUT_OF_SEQ;
    }
    size_t total = (size_t)s.tr.header.segment_count * UP_SEGMENT_SIZE;
    if (s.tr.bytes + c->len > total) {
        return UP_ACK_INVALID;
    }
    memcpy(s.tr.data + s.tr.bytes, c->data, c->len);
    s.tr.bytes += c->len;
    s.tr.next_chunk++;
    return UP_ACK_OK;
}

static uint8_t preset_commit(void)
{
    if (!s.tr.active) {
        return UP_ACK_OUT_OF_SEQ;
    }
    s.tr.active = false;
    ps_preset_t *p = s.preset;
    memset(p, 0, sizeof(*p) - sizeof(p->segments));
    p->category = s.tr.category;
    memcpy(p->name, s.tr.header.name, sizeof(p->name));
    if (s.tr.category == UP_CAT_PATTERN) {
        size_t total = (size_t)s.tr.header.segment_count * UP_SEGMENT_SIZE;
        if (s.tr.bytes != total || up_pattern_crc32(&s.tr.header, s.tr.data, total) != s.tr.header.crc32) {
            return UP_ACK_CRC_MISMATCH;
        }
        p->segment_count = s.tr.header.segment_count;
        for (int i = 0; i < p->segment_count; i++) {
            up_segment_unpack(s.tr.data + i * UP_SEGMENT_SIZE, &p->segments[i]);
        }
    } else {
        p->overlay = s.tr.header.overlay;
    }
    ps_result_t r;
    if (s.tr.slot == UP_SLOT_PREVIEW) {
        r = s.b->store->preview(s.b->store->ctx, s.tr.category, p);
    } else {
        uint16_t rev;
        r = s.b->store->put(s.b->store->ctx, s.tr.category, s.tr.slot, s.tr.expected_revision, p, &rev);
    }
    return ack_of(r);
}

/* ---- commands ---------------------------------------------------------------- */

static bool is_request(uint8_t type)
{
    return type == UP_CMD_GET_SETTINGS || type == UP_CMD_GET_PRESET_LIST || type == UP_CMD_GET_PRESET ||
           type == UP_CMD_GET_CALIB_HISTORY;
}

/* returns the ACK status, or 0xFF if the ACK was sent already */
static uint8_t execute(const up_msg_t *m)
{
    switch (m->type) {
    case UP_CMD_GET_SETTINGS:
        send_ack(m->seq, UP_ACK_OK);
        send_settings();
        return 0xFF;
    case UP_CMD_GET_PRESET_LIST:
        if (m->u.u8 > UP_CAT_OVERLAY) {
            return UP_ACK_INVALID;
        }
        send_ack(m->seq, UP_ACK_OK);
        send_list(m->u.u8);
        return 0xFF;
    case UP_CMD_GET_PRESET:
        return get_preset(m->seq, m->u.preset_ref.category, m->u.preset_ref.slot);
    case UP_CMD_GET_CALIB_HISTORY:
        send_ack(m->seq, UP_ACK_OK);
        send_calib_history();
        return 0xFF;
    case UP_CMD_PRESET_BEGIN:
        return preset_begin(&m->u.preset_begin);
    case UP_CMD_PRESET_CHUNK:
        return preset_chunk(&m->u.chunk);
    case UP_CMD_PRESET_COMMIT:
        return preset_commit();
    case UP_CMD_PRESET_DELETE:
        return ack_of(s.b->store->del(s.b->store->ctx, m->u.preset_ref.category, m->u.preset_ref.slot));
    case UP_CMD_CALIB_APPLY: {
        uint8_t st = s.b->command(s.b->ctx, m);
        send_ack(m->seq, st);
        send_calib_history();   /* ADR 0004: after CALIB_APPLY */
        return 0xFF;
    }
    default:
        return s.b->command(s.b->ctx, m);
    }
}

static void on_frame(uint8_t type, const uint8_t *payload, uint8_t len)
{
    up_msg_t m;
    if (type < 0x80) {
        return;   /* not a command */
    }
    if (!up_msg_decode(type, payload, len, &m)) {
        if (len >= 1) {   /* seq is the first byte of every command */
            bool known = type >= UP_CMD_SET_BRIGHTNESS && type <= UP_CMD_SET_LIGHT_SETTINGS;
            send_ack(payload[0], known ? UP_ACK_INVALID : UP_ACK_UNKNOWN);
        }
        return;
    }
    /* repeated command after a lost ACK: do not apply twice */
    if (s.have_last_cmd && m.seq == s.last_seq && type == s.last_type && !is_request(type)) {
        send_ack(m.seq, s.last_status);
        return;
    }
    uint8_t st = execute(&m);
    if (st != 0xFF) {
        send_ack(m.seq, st);
    }
    s.have_last_cmd = true;
    s.last_seq = m.seq;
    s.last_type = type;
    s.last_status = st == 0xFF ? UP_ACK_OK : st;
}

void core_link_rx(const uint8_t *data, size_t len, uint32_t now_ms)
{
    for (size_t i = 0; i < len; i++) {
        if (up_parser_feed(&s.parser, data[i], now_ms)) {
            on_frame(s.parser.type, s.parser.buf, s.parser.len);
        }
    }
}

void core_link_poll(uint32_t now_ms)
{
    if ((int32_t)(now_ms - s.next_status_ms) >= 0) {
        s.next_status_ms = now_ms + CORE_LINK_STATUS_MS;
        up_msg_t m = {.type = UP_MSG_STATUS};
        s.b->get_status(s.b->ctx, &m.u.status);
        send(&m);
        /* SETTINGS at start and on every change */
        up_settings_t cur = {0};
        s.b->get_settings(s.b->ctx, &cur);
        cur.protocol_version = UP_PROTO_VERSION;
        if (!s.settings_sent || memcmp(&cur, &s.last_settings, sizeof(cur)) != 0) {
            send_settings();
        }
    }
    up_calib_status_t cs;
    if (s.b->get_calib_status != NULL && (int32_t)(now_ms - s.next_calib_ms) >= 0) {
        s.next_calib_ms = now_ms + CORE_LINK_CALIB_MS;
        if (s.b->get_calib_status(s.b->ctx, &cs)) {
            up_msg_t m = {.type = UP_MSG_CALIB_STATUS};
            m.u.calib_status = cs;
            send(&m);
        }
    }
}
