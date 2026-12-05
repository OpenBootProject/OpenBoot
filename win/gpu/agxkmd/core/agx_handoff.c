// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_handoff.h"

agx_status agx_handoff_check(const struct agx_handoff *h)
{
    if (h == NULL)
        return AGX_EINVAL;
    if (h->pa == 0 && h->size == 0)
        return AGX_EUNRESOLVED;
    if (h->pa == 0 || (h->pa & (AGX_HANDOFF_PAGE - 1)) || h->size < AGX_HANDOFF_PAGE || (h->size & (AGX_HANDOFF_PAGE - 1)) ||
        h->pa + h->size < h->pa)
        return AGX_EINVAL;
    return AGX_OK;
}

/* the restart rule above: q0 == the builder's value; q8 = the builder's upper 48 bits and a low field not below the builder's */
static int handoff_restart_pair_ok(uint64_t q0, uint64_t q8)
{
    return q0 == AGX_HANDOFF_MAGIC && (q8 & ~AGX_HANDOFF_LOW_MASK) == (AGX_HANDOFF_MAGIC & ~AGX_HANDOFF_LOW_MASK) &&
           (q8 & AGX_HANDOFF_LOW_MASK) >= (AGX_HANDOFF_MAGIC & AGX_HANDOFF_LOW_MASK);
}

agx_status agx_handoff_init(agx_dev *dev, struct agx_handoff *h, uint64_t *seen0, uint64_t *seen8)
{
    volatile uint64_t *page;
    uint64_t q0, q8;
    agx_status st;

    if (seen0 != NULL)
        *seen0 = 0;
    if (seen8 != NULL)
        *seen8 = 0;
    if (dev == NULL || h == NULL)
        return AGX_EINVAL;
    st = agx_handoff_check(h);
    if (st != AGX_OK) {
        agx_log(dev->os, "agx handoff: region pa 0x%llx size 0x%llx: %d, nothing written\n",
                (unsigned long long)h->pa, (unsigned long long)h->size, (int)st);
        return st;
    }
    if (h->map_phys == NULL || h->unmap_phys == NULL)
        return AGX_EINVAL;
    /* one mapping for the whole page: the builder stores exactly two qwords and nothing else, so one unmap is the single visibility
     * point (the kext's DMB position, D:1984-1985, same as agx_uat_attach) */
    page = h->map_phys(dev->os, h->pa, AGX_HANDOFF_PAGE);
    if (page == NULL)
        return AGX_ENOMEM;
    q0 = page[AGX_HANDOFF_OFF_WORD0 / 8];
    q8 = page[AGX_HANDOFF_OFF_MAGIC / 8];
    if (q0 == AGX_HANDOFF_MAGIC && q8 == AGX_HANDOFF_MAGIC) {
        /* the documented idempotent same-value case: an earlier run of this builder left exactly this state; no store is repeated */
        agx_log(dev->os, "agx handoff: +0x00 and +0x08 already hold the magic 0x%llx (idempotent same-value case); nothing written\n",
                (unsigned long long)AGX_HANDOFF_MAGIC);
    } else if (dev->restart_boot && handoff_restart_pair_ok(q0, q8)) {
        /* a boot after our own stop: the firmware raised the low field of +0x08 while it ran (hardware run rs2-a-1) */
#if AGX_HANDOFF_KEEP
        agx_log(dev->os, "agx handoff: restart after a stop: read 0x%llx 0x%llx, kept as read (AGX_HANDOFF_KEEP) (C8, Q9)\n", (unsigned long long)q0, (unsigned long long)q8);
#else
        agx_log(dev->os, "agx handoff: restart after a stop: read 0x%llx 0x%llx, rewritten to 0x%llx 0x%llx (C8, Q9)\n", (unsigned long long)q0, (unsigned long long)q8,
                (unsigned long long)AGX_HANDOFF_MAGIC, (unsigned long long)AGX_HANDOFF_MAGIC);
        page[AGX_HANDOFF_OFF_WORD0 / 8] = AGX_HANDOFF_MAGIC;
        page[AGX_HANDOFF_OFF_MAGIC / 8] = AGX_HANDOFF_MAGIC;
#endif
    } else if (q0 != 0 || q8 != 0) {
        /* reserved, like the nonzero TTBAT record (agx_uat_attach): a value this builder did not place */
        agx_log(dev->os, "agx handoff: qwords at +0x%x/+0x%x of 0x%llx read 0x%llx 0x%llx, not zero and not the pair this builder "
                         "writes; reserved, nothing written; AGX_EUNRESOLVED\n",
                AGX_HANDOFF_OFF_WORD0, AGX_HANDOFF_OFF_MAGIC, (unsigned long long)h->pa, (unsigned long long)q0, (unsigned long long)q8);
        h->unmap_phys(dev->os, (void *)(uintptr_t)page, AGX_HANDOFF_PAGE);
        return AGX_EUNRESOLVED;
    } else {
        /* the H1B-MEM2 zero state: exactly the two proven magic qwords, every other byte untouched */
        page[AGX_HANDOFF_OFF_WORD0 / 8] = AGX_HANDOFF_MAGIC;
        page[AGX_HANDOFF_OFF_MAGIC / 8] = AGX_HANDOFF_MAGIC;
    }
    /* read both stores back through the mapping before it goes away */
    q0 = page[AGX_HANDOFF_OFF_WORD0 / 8];
    q8 = page[AGX_HANDOFF_OFF_MAGIC / 8];
    if (seen0 != NULL)
        *seen0 = q0;
    if (seen8 != NULL)
        *seen8 = q8;
    h->unmap_phys(dev->os, (void *)(uintptr_t)page, AGX_HANDOFF_PAGE);
    if (q0 != AGX_HANDOFF_MAGIC || q8 != AGX_HANDOFF_MAGIC) {
        if (AGX_HANDOFF_KEEP && dev->restart_boot && handoff_restart_pair_ok(q0, q8))
            goto kept;
        agx_log(dev->os, "agx handoff: read back 0x%llx 0x%llx after the two magic stores at 0x%llx (expected 0x%llx 0x%llx); AGX_EIO\n",
                (unsigned long long)q0, (unsigned long long)q8, (unsigned long long)h->pa, (unsigned long long)AGX_HANDOFF_MAGIC,
                (unsigned long long)AGX_HANDOFF_MAGIC);
        return AGX_EIO;
    }
kept:
    agx_log(dev->os, "agx handoff: magic 0x%llx written and read back at +0x00 and +0x08 of 0x%llx; every other byte untouched\n",
            (unsigned long long)AGX_HANDOFF_MAGIC, (unsigned long long)h->pa);
    return AGX_OK;
}

agx_status agx_handoff_verify(agx_dev *dev, const struct agx_handoff *h, uint64_t *seen)
{
    const volatile uint64_t *magic;
    uint64_t v;
    agx_status st = agx_handoff_check(h);

    if (st != AGX_OK) {
        agx_log(dev->os, "agx handoff: region pa 0x%llx size 0x%llx: %d\n", h ? (unsigned long long)h->pa : 0ull,
                h ? (unsigned long long)h->size : 0ull, (int)st);
        return st;
    }
    if (h->map_phys == NULL || h->unmap_phys == NULL)
        return AGX_EINVAL;
    /* the header qword only; the firmware's own mapping of the page is not ours to disturb */
    magic = h->map_phys(dev->os, h->pa + AGX_HANDOFF_OFF_MAGIC, sizeof *magic);
    if (magic == NULL)
        return AGX_ENOMEM;
    v = *magic;
    h->unmap_phys(dev->os, (void *)(uintptr_t)magic, sizeof *magic);
    if (seen != NULL)
        *seen = v;
    if (v != AGX_HANDOFF_MAGIC && !(AGX_HANDOFF_KEEP && dev->restart_boot && handoff_restart_pair_ok(AGX_HANDOFF_MAGIC, v))) {
        agx_log(dev->os, "agx handoff: qword at +0x%x of 0x%llx is 0x%llx, microPPL magic 0x%llx expected (OpenBoot's to write; if the firmware writes it, the "
                         "check belongs after the ready word)\n",
                AGX_HANDOFF_OFF_MAGIC, (unsigned long long)h->pa, (unsigned long long)v, (unsigned long long)AGX_HANDOFF_MAGIC);
        return AGX_EIO;
    }
    return AGX_OK;
}

agx_status agx_handoff_publish_logbuf_at(agx_dev *dev, struct agx_handoff *h, uint64_t logpa, uint32_t off)
{
    volatile uint64_t *slot;
    uint64_t v;
    agx_status st;

    if (dev == NULL || h == NULL || logpa == 0 || (off != AGX_HANDOFF_OFF_LOGBUF && off != AGX_HANDOFF_OFF_LOGBUF_LIVE))
        return AGX_EINVAL;
    st = agx_handoff_check(h);
    if (st != AGX_OK) {
        agx_log(dev->os, "agx handoff: log PA publish: region pa 0x%llx size 0x%llx: %d, nothing written\n",
                (unsigned long long)h->pa, (unsigned long long)h->size, (int)st);
        return st;
    }
    if (h->map_phys == NULL || h->unmap_phys == NULL)
        return AGX_EINVAL;
    slot = h->map_phys(dev->os, h->pa + off, sizeof *slot);
    if (slot == NULL)
        return AGX_ENOMEM;
    v = *slot;
    if (v == logpa) {
        /* the documented idempotent same-value case: an earlier run of this publisher (or a repeated ladder step) */
        agx_log(dev->os, "agx handoff: +0x%x of 0x%llx already holds the log PA 0x%llx (idempotent same-value case); nothing written\n",
                off, (unsigned long long)h->pa, (unsigned long long)logpa);
    } else if (v != 0) {
        agx_log(dev->os, "agx handoff: qword at +0x%x of 0x%llx reads 0x%llx, not zero and not the log PA this publisher "
                         "writes; reserved, nothing written; AGX_EUNRESOLVED\n",
                off, (unsigned long long)h->pa, (unsigned long long)v);
        h->unmap_phys(dev->os, (void *)(uintptr_t)slot, sizeof *slot);
        return AGX_EUNRESOLVED;
    } else {
        *slot = logpa;
        v = *slot;
        h->unmap_phys(dev->os, (void *)(uintptr_t)slot, sizeof *slot);
        if (v != logpa) {
            agx_log(dev->os, "agx handoff: read back 0x%llx after the log PA store at +0x%x of 0x%llx (expected 0x%llx); AGX_EIO\n",
                    (unsigned long long)v, off, (unsigned long long)h->pa, (unsigned long long)logpa);
            return AGX_EIO;
        }
        agx_log(dev->os, "agx handoff: log PA 0x%llx published at +0x%x of 0x%llx and read back; every other byte untouched\n",
                (unsigned long long)logpa, off, (unsigned long long)h->pa);
        return AGX_OK;
    }
    h->unmap_phys(dev->os, (void *)(uintptr_t)slot, sizeof *slot);
    return AGX_OK;
}

agx_status agx_handoff_publish_logbuf(agx_dev *dev, struct agx_handoff *h, uint64_t logpa)
{
    return agx_handoff_publish_logbuf_at(dev, h, logpa, AGX_HANDOFF_OFF_LOGBUF);
}

static _Bool read_qword(const struct agx_handoff *h, agx_dev *dev, uint64_t off, uint64_t *out)
{
    const volatile uint64_t *p = h->map_phys(dev->os, h->pa + off, sizeof *p);

    if (p == NULL)
        return 0;
    *out = *p;
    h->unmap_phys(dev->os, (void *)(uintptr_t)p, sizeof *p);
    return 1;
}

agx_status agx_handoff_inspect(agx_dev *dev, const struct agx_handoff *h, struct agx_handoff_info *info)
{
    uint64_t w0 = 0, w8 = 0;

    if (dev == NULL || h == NULL || info == NULL)
        return AGX_EINVAL;
    *info = (struct agx_handoff_info){0};
    info->described = h->pa != 0 || h->size != 0;
    info->geometry = agx_handoff_check(h);
    if (info->geometry == AGX_OK && h->map_phys != NULL && h->unmap_phys != NULL &&
        read_qword(h, dev, AGX_HANDOFF_OFF_WORD0, &w0) && read_qword(h, dev, AGX_HANDOFF_OFF_MAGIC, &w8)) {
        info->read = 1;
        info->word0 = w0;
        info->word8 = w8;
    }
    agx_log(dev->os, "agx: handoff described=%d geom=%d w0=0x%llx w8=0x%llx\n", (int)info->described, (int)info->geometry,
            (unsigned long long)info->word0, (unsigned long long)info->word8);
    return AGX_OK;
}

agx_status agx_handoff_flush_firmware_segments(agx_dev *dev, const struct agx_handoff_seg *segs, unsigned nsegs)
{
    (void)segs;
    (void)nsegs;
    agx_log(dev->os, "agx handoff: firmware-private segment flush before unmap: segment list source UNRESOLVED, not done\n");
    return AGX_EUNRESOLVED;
}
