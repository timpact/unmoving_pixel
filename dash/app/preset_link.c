/* Presets on core over the UART link, see preset_link.h. */
#include "preset_link.h"

#include <stddef.h>

#include "link.h"

#define POLL_MS       5
#define WAIT_START_MS 1000   /* another transfer still running */
#define WAIT_DONE_MS  (LINK_TRANSFER_MS + 1000)

static const preset_link_os_t *s_os;

void preset_link_init(const preset_link_os_t *os)
{
    s_os = os;
}

typedef enum { OP_GET, OP_PUT, OP_DELETE } op_t;

static ps_result_t run(op_t op, uint8_t cat, uint8_t slot, uint16_t base_rev, const ps_preset_t *in,
                       ps_preset_t *out, uint16_t *revision)
{
    bool started = false;
    for (uint32_t waited = 0; !started && waited <= WAIT_START_MS; waited += POLL_MS) {
        s_os->lock();
        if (!link_up()) {
            s_os->unlock();
            return PS_FAIL;
        }
        started = op == OP_GET   ? link_transfer_get(cat, slot, out)
                  : op == OP_PUT ? link_transfer_put(cat, slot, base_rev, in)
                                 : link_transfer_delete(cat, slot);
        s_os->unlock();
        if (!started) {
            s_os->sleep_ms(POLL_MS);
        }
    }
    if (!started) {
        return PS_FAIL;
    }
    ps_result_t r = PS_FAIL;
    for (uint32_t waited = 0; waited <= WAIT_DONE_MS; waited += POLL_MS) {
        s_os->sleep_ms(POLL_MS);
        s_os->lock();
        bool done = link_transfer_done(&r, revision);
        s_os->unlock();
        if (done) {
            return r;
        }
    }
    return PS_FAIL;
}

static int lk_list(void *ctx, uint8_t cat, ps_entry_t *out, int max)
{
    (void)ctx;
    s_os->lock();
    int n = link_list(cat, out, max);
    s_os->unlock();
    return n;
}

static uint16_t lk_list_rev(void *ctx)
{
    (void)ctx;
    s_os->lock();
    uint16_t rev = link_list_rev();
    s_os->unlock();
    return rev;
}

static ps_result_t lk_get(void *ctx, uint8_t cat, uint8_t slot, ps_preset_t *out, uint16_t *revision)
{
    (void)ctx;
    return run(OP_GET, cat, slot, 0, NULL, out, revision);
}

static ps_result_t lk_put(void *ctx, uint8_t cat, uint8_t slot, uint16_t base_rev, const ps_preset_t *p,
                          uint16_t *new_rev)
{
    (void)ctx;
    return run(OP_PUT, cat, slot, base_rev, p, NULL, new_rev);
}

static ps_result_t lk_del(void *ctx, uint8_t cat, uint8_t slot)
{
    (void)ctx;
    return run(OP_DELETE, cat, slot, 0, NULL, NULL, NULL);
}

static ps_result_t lk_preview(void *ctx, uint8_t cat, const ps_preset_t *p)
{
    (void)ctx;
    return run(OP_PUT, cat, UP_SLOT_PREVIEW, UP_REVISION_NEW, p, NULL, NULL);
}

const preset_store_t preset_link_store = {
    .ctx = NULL,
    .list = lk_list,
    .list_rev = lk_list_rev,
    .get = lk_get,
    .put = lk_put,
    .del = lk_del,
    .preview = lk_preview,
};
