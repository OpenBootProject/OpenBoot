/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

#include "fd_embed.h"
#include "dbg/dbg_main.h"
#include "dbg/dbg_mbox.h"
#include "dbg_hold.h"
#include "memory.h"
#include "ob_cmdline.h"
#include "string.h"
#include "uefi_fd_check.h"
#include "uefi_launch.h"
#include "utils.h"

static struct fd_embed_state state;
static bool done;

static bool is_staged(u32 resume_flags)
{
    char v[8];

    return (resume_flags & OB_RESUME_FD_STAGED) || (ob_cmdline_get(ob_boot_cmdline(), "ob.fd", v, sizeof v) && !strcmp(v, "staged"));
}

/* The package's FD checked the way a launch checks a staged one: the window shape (fv_off and fv_size inside the FD), OBUEFI01, the
 * branch into the SEC FV, _FVH at fv_off. A header whose fields describe no FD is a bad header. */
static enum fdpkg_rc check_fd_shape(const struct fdpkg_hdr *h, const u8 *fd)
{
    u64 entry;

    return uefi_fd_check(fd, fd + h->fv_off, h->fd_base, h->fd_size, h->fd_base + h->fv_off, h->fv_size, &entry) ? FDPKG_BAD_HDR : FDPKG_OK;
}

const struct fd_embed_state *fd_embed_stage(u32 resume_flags)
{
    const struct fdpkg_hdr *h = NULL;
    const u8 *fd;
    volatile struct dbg_mbox *mb;

    if (done)
        return &state;
    done = true;
    if (is_staged(resume_flags)) {
        state.src = FD_SRC_STAGED;
    } else {
        state.src = FD_SRC_NONE;
        state.rc = fdpkg_check_hdr(_payload_start, FDPKG_PKG_SIZE, OB_FD_BASE, &h);
        if (h) {
            memcpy(state.fd_tag, h->fd_tag, sizeof state.fd_tag - 1);
            state.crc = h->fd_crc32;
        }
        /* the FD sits behind the header and the measured slot (FDPKG_HDR_SIZE + FDPKG_SLOT_SIZE of a v2 package) */
        fd = h ? (const u8 *)_payload_start + fdpkg_fd_off(h) : NULL;
        if (state.rc == FDPKG_OK)
            state.rc = fdpkg_check_fd(h, fd);
        if (state.rc == FDPKG_OK)
            state.rc = check_fd_shape(h, fd);
        if (state.rc == FDPKG_OK && !uefi_fd_base_is_free_ram(h->fd_base)) {
            printf("fd: 0x%llx is not free RAM by the carveout map, nothing copied\n", (unsigned long long)h->fd_base);
            state.rc = FDPKG_BAD_HDR;
        }
        if (state.rc == FDPKG_OK) {
            /* the same maintenance uefi_launch applies to the window: clean and invalidate to PoC, so the guest's non-cached view and the
             * debug core see the bytes written here */
            memcpy((void *)h->fd_base, fd, h->fd_size);
            dc_civac_range((void *)h->fd_base, h->fd_size);
            asm volatile("dsb sy\n\tisb" ::: "memory");
            state.src = FD_SRC_EMBEDDED;
        }
    }
    printf("fd: source=%s rc=%s crc=0x%08x tag=%s\n", fd_source_name(state.src), fd_rc_name(state.rc), state.crc, state.fd_tag);
    mb = dbg_main_mbox();
    if (mb) {
        mb->fd_state = (u64)(uintptr_t)&state;
        dc_civac_range(&state, sizeof state);
    }
    return &state;
}

void fd_embed_note_sideload(u32 crc, const char *tag)
{
    volatile struct dbg_mbox *mb = dbg_main_mbox();

    done = true; /* the boot's own decision is behind us: a later fd_embed_stage must not copy the embedded FD over the sideloaded one */
    state.src = FD_SRC_STAGED;
    state.rc = FDPKG_OK;
    state.crc = crc;
    memset(state.fd_tag, 0, sizeof state.fd_tag);
    for (u32 i = 0; i < sizeof state.fd_tag - 1 && tag[i]; i++)
        state.fd_tag[i] = tag[i];
    if (mb) {
        mb->fd_state = (u64)(uintptr_t)&state;
        dc_civac_range(&state, sizeof state);
    }
}

bool fd_embed_ok(void)
{
    return state.src != FD_SRC_NONE;
}
