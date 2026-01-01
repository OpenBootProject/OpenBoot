/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
#ifndef NVME_HANDOFF_PROBE_H
#define NVME_HANDOFF_PROBE_H

/* Gates G-N1/G-N1b of the native ANS plan (NVME_HANDOFF_PROBE=1 with NVME_S1_HALT=1): can one owner of the ANS give it up and the next take it in the
 * same boot, as EL2 -> firmware driver -> Windows driver will? Runs before the halt, with the controller up from S1 and nothing in flight. Three forms,
 * two rounds each, in this order:
 *   full:    the unchanged nvme_shutdown (CC.SHN, RTKit sleep, PMGR reset), then the unchanged nvme_init
 *   attach:  queues deleted, CC.EN = 0, the RTKit session left as it is; the next nvme_init skips the RTKit boot and sets the controller up again
 *   quiesce: queues deleted, CC.EN = 0, RTKit to QUIESCED (the ASC keeps running), session freed; then the unchanged nvme_init (RTKit boot)
 * (Run ans-m0-3: a plain second rtkit_boot on a session left up gets no HELLO; that form is gone.)
 * After every take the GPT header (LBA 1) is read and compared with the one read before the first release. A form stops at its first failure; the next
 * form runs only if one plain nvme_init brings the controller back. Prints "nvme-handoff:" lines and last
 * "nvme-handoff: verdict full=<ok>/2 attach=<ok>/2 quiesce=<ok>/2". Reads only. The controller is left as the last step left it. */
void nvme_handoff_probe_run(void);

#endif
