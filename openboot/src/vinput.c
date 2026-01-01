// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <string.h>
#include "input_ring.h"
#include "vinput.h"

/* The newest full-state report is enough: skip to it, counting what was passed over. */
static void key_skip_to_newest(struct vinput_src *src, struct vinput_page *pg, u64 head)
{
    pg->c.kbd_lost += (u32)(head - 1 - src->key_cursor);
    src->key_cursor = head - 1;
}

static u32 poll_keys(struct vinput_src *src, struct vinput_page *pg, struct vkbd *k)
{
    u64 head = __atomic_load_n(&src->keys->key_head, __ATOMIC_ACQUIRE);
    u32 n = 0;

    if (!src->started) {
        src->key_cursor = head;
        src->started = true;
        return 0;
    }
    if (head - src->key_cursor > INPUT_KEY_SLOTS)
        key_skip_to_newest(src, pg, head);
    for (u32 i = 0; i < VINPUT_KEYS_PER_POLL && src->key_cursor < head; i++) {
        struct input_key_rec rec;
        struct vkbd_event ev[VKBD_RAW_EVENTS_MAX];
        u32 ne;

        switch (input_key_copy(&src->keys->key[src->key_cursor % INPUT_KEY_SLOTS], src->key_cursor, &rec)) {
        case INPUT_COPY_BUSY:
            return n;
        case INPUT_COPY_GONE:
            head = __atomic_load_n(&src->keys->key_head, __ATOMIC_ACQUIRE);
            key_skip_to_newest(src, pg, head);
            continue;
        }
        src->key_cursor++;
        if (rec.h.iface != 2)
            continue; /* iface 2, 3 and 4 share the ring */
        ne = vkbd_raw_events(k, rec.data, rec.h.len < INPUT_KEY_DATA ? rec.h.len : INPUT_KEY_DATA, ev, VKBD_RAW_EVENTS_MAX);
        if (ne)
            vkbd_apply(k, ev, ne);
        n += ne;
    }
    return n;
}

static u32 poll_inject(struct vinput_page *pg, struct vkbd *k)
{
    u64 head = __atomic_load_n(&pg->inj_head, __ATOMIC_ACQUIRE), tail = pg->inj_tail;
    u32 n = 0;

    if (head - tail > VINPUT_INJ_SLOTS) {
        pg->inj_bad += (u32)(head - tail);
        tail = head;
        __atomic_store_n(&pg->inj_tail, tail, __ATOMIC_RELEASE);
    }
    for (u32 i = 0; i < VINPUT_INJ_PER_POLL && tail < head; i++, tail++) {
        const struct vinput_inj *s = &pg->inj[tail % VINPUT_INJ_SLOTS];

        if (s->seq == (u32)(tail + 1) && s->kind == VINPUT_INJ_KEY) {
            struct vkbd_event ev = {s->code, s->down};

            vkbd_apply(k, &ev, 1);
            pg->inj_taken++;
            if (!k->configured)
                pg->inj_dropped++;
            n++;
        } else {
            pg->inj_bad++; /* a stale slot, a touch event (B3) or an unknown kind */
        }
        __atomic_store_n(&pg->inj_tail, tail + 1, __ATOMIC_RELEASE);
    }
    return n;
}

u32 vinput_poll(struct vinput_src *src, struct vinput_page *pg, struct vkbd *k)
{
    return (src->keys ? poll_keys(src, pg, k) : 0) + poll_inject(pg, k);
}
