// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* parity.h - the parity gate's helper: a scene JSON written by C is built by PYTHON (tools/agxgen build-scene through a program pack), turned into a bridge container by
 * rpl2bridge, and compared byte for byte with the container the C generator emitted.  Test tooling: lives next to the tests, not in the UMD.
 *
 * Needs, at run time, python3, the agxgen worktree (AGXGEN_DIR, default ~/the generator tree) and the shader table next to the scenes of the batch; a missing piece makes the
 * caller skip visibly (parity_available() names it).  Scratch files go to $TMPDIR (default /tmp) in a directory that is removed again. */
#ifndef PARITY_H
#define PARITY_H

#include <stddef.h>
#include <stdint.h>
#include "rpl2bridge.h"

/* "" when python3, the agxgen worktree and the batch directory are usable, else the reason */
const char *parity_unavailable(const char *batch_dir);

/* Builds `scene_json` (text) with `python3 -m tools.agxgen build-scene --pack <pack> --shaders <batch_dir>` and converts the .rpl with r2b_convert_ex (hints may be NULL).
 * 0 and *cont malloc'ed, or -1 with the reason (python's stderr included) in err. */
int parity_build_b(const char *scene_json, size_t json_len, const char *pack_path, const char *batch_dir, const struct r2b_head_hints *hints, uint8_t **cont, size_t *cont_len, char *err, size_t errcap);

/* 0 when equal, else the first differing offset is printed into msg together with where it lies (header word, user block field, segment table entry, segment body at VA, ABI head field);
 * the count of differing bytes is added. */
int parity_compare(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen, char *msg, size_t cap);

/* semantic JSON equality (python json.load of both, ==): 0 equal, 1 different (reason in msg), -1 cannot run */
int parity_json_equal(const char *json_a, size_t alen, const char *path_b, char *msg, size_t cap);

#endif
