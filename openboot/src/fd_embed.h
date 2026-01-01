/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The firmware FD inside the boot object (fdpkg.h), checked and copied to its fixed address at boot, unless the host staged one. */

#ifndef FD_EMBED_H
#define FD_EMBED_H

#include "fdpkg.h"
#include "types.h"

enum fd_source { FD_SRC_NONE, FD_SRC_EMBEDDED, FD_SRC_STAGED };

/* What the boot decided about the FD; `monitor fd` reads it from the mailbox (fd_state). */
struct fd_embed_state {
    enum fd_source src;
    enum fdpkg_rc rc;
    u32 crc;
    char fd_tag[32];
};

static inline const char *fd_source_name(enum fd_source s)
{
    return s == FD_SRC_EMBEDDED ? "embedded" : s == FD_SRC_STAGED ? "staged" : "none";
}

static inline const char *fd_rc_name(enum fdpkg_rc rc)
{
    return rc == FDPKG_OK       ? "ok"
           : rc == FDPKG_ABSENT ? "absent"
           : rc == FDPKG_NO_FD  ? "no-fd"
           : rc == FDPKG_BAD_HDR ? "bad-hdr"
                                 : "bad-crc";
}

/* Runs once (resume_flags: the OB_RESUME_* of the hold, dbg_hold.h); later calls return the same state. OB_RESUME_FD_STAGED or
 * ob.fd=staged on the command line: FD_SRC_STAGED, nothing copied. Else the package header at _payload_start and the FD behind it
 * are checked and the FD is copied to its address: FD_SRC_EMBEDDED. Anything else: FD_SRC_NONE with the rc. Prints the fd: line. */
const struct fd_embed_state *fd_embed_stage(u32 resume_flags);
bool fd_embed_ok(void); /* src != FD_SRC_NONE */
/* `sideload fd` copied a checked FD to its address: the state says staged (what `monitor fd` and the boot policy read), with that FD's CRC and tag. */
void fd_embed_note_sideload(u32 crc, const char *tag);

#endif
