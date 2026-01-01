// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxsys user-mode interface: shared by the driver (sys\agx_sys.c) and the console program tools\agxlog\agxlog.c. Plain C, no dependencies beyond winioctl.h / ntddk.h (CTL_CODE) and guiddef.h.
 *
 * The device is reached through a DEVICE INTERFACE (GUID_DEVINTERFACE_AGXSYS), never a fixed name: the interface is enabled after a successful StartDevice and disabled when the device stops,
 * so a replaced driver (remove / install-new / scan) never collides with an old instance that a handle still holds. The device object carries the DACL D:P(A;;GA;;;SY)(A;;GA;;;BA)
 * (SYSTEM and Administrators only), set by the INF (HKR,,Security in agxsys_Install.HW); FILE_DEVICE_SECURE_OPEN makes every open of the interface honour it.
 * Both IOCTLs are METHOD_BUFFERED. */
#ifndef AGXSYS_IOCTL_H
#define AGXSYS_IOCTL_H

#ifndef _NTDDK_
#include <windows.h>
#include <winioctl.h>
#endif
#include <guiddef.h>

/* {81e86ff0-7fb3-4152-b7fd-5ccfb162a4a0} */
DEFINE_GUID(GUID_DEVINTERFACE_AGXSYS, 0x81e86ff0, 0x7fb3, 0x4152, 0xb7, 0xfd, 0x5c, 0xcf, 0xb1, 0x62, 0xa4, 0xa0);
/* {9d4f5401-4441-4f16-a2dd-3bf0b18a668a}: unused since inst-002 (was the class GUID of IoCreateDeviceSecure, which fails on an unnamed PnP device) */
DEFINE_GUID(GUID_DEVCLASS_AGXSYS_CONTROL, 0x9d4f5401, 0x4441, 0x4f16, 0xa2, 0xdd, 0x3b, 0xf0, 0xb1, 0x8a, 0x66, 0x8a);

#define AGXSYS_DEVICE_TYPE 0x8A47u
/* GET_LOG: read-only. No input. Output: the 16 KiB P-LOG page exactly as core\agx_logbuf.h lays it out (magic, next_seq, count, records). Information = 16384.
 * Errors: STATUS_BUFFER_TOO_SMALL (output < 16384), STATUS_DEVICE_NOT_READY (the log mirror is not armed: the device is stopped or detached). */
#define IOCTL_AGXSYS_GET_LOG           CTL_CODE(AGXSYS_DEVICE_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)
/* RERUN_FIRST_LIGHT: runs the first-light jobs again on the running device: compute kernel 240, then the render job from the registry parameters (RenderJob / RenderBase / RenderMs of
 * HKLM\SYSTEM\CurrentControlSet\Services\agxsys\Parameters, re-read now). No input. Output: struct agxsys_rerun_out. Synchronous: returns when the jobs are done (up to
 * a few seconds for compute, RenderMs for the render job). Refused with STATUS_DEVICE_BUSY while a job (a rerun, or any submission with work in the rings) is in flight or the device is
 * being stopped; STATUS_DEVICE_NOT_READY when the device is not in the ready state (not started, detached, firmware not ready, queue setup not done). The verdict lines are in the log. */
#define IOCTL_AGXSYS_RERUN_FIRST_LIGHT CTL_CODE(AGXSYS_DEVICE_TYPE, 0x801, METHOD_BUFFERED, FILE_WRITE_ACCESS)

/* GET_XLOG (agxkmd only, m1b): the extended text log of the driver, every agx_log line in full (the 80-record P-LOG page cannot hold the paging-buffer log of a memory-model run). Input: struct agxsys_xlog_in (the byte offset
 * into the text to start at). Output: struct agxsys_xlog_out followed by `got` bytes of text (lines end with \n). The buffer is append-only for the life of the driver image (not cleared by a stop or a restart of the adapter);
 * when it is full later lines are dropped and counted. Read in chunks until offset + got == used. */
#define IOCTL_AGXSYS_GET_XLOG          CTL_CODE(AGXSYS_DEVICE_TYPE, 0x802, METHOD_BUFFERED, FILE_READ_ACCESS)
#define AGXSYS_XLOG_BYTES 0x80000u /* FWREC2.md Q3: 512 KiB (was 256 KiB; agx-int-112 p112h lost 1758 lines before its first hang) */
#define AGXSYS_XLOG_HANG_RESERVE 0x20000u /* the last 128 KiB take lines only once the first GPU hang was seen (agx_xlog_hang_open): its reports and what follows are kept */
struct agxsys_xlog_in {
    ULONG offset;
};
struct agxsys_xlog_out {
    ULONG used;    /* bytes of text in the buffer */
    ULONG dropped; /* lines that did not fit */
    ULONG offset;  /* the offset this chunk starts at */
    ULONG got;     /* text bytes that follow this header */
};

/* GET_CRUMBS (agxkmd only, 005): the persistent crumb ring (core\agx_pcr.h), served by the control device with or without an adapter (a failed start, Code 43, a stopped or removed device: the driver image and its
 * ring stay loaded until the last devnode is gone). Input: struct agxsys_crumb_in (the first seq wanted; 0 = from the oldest line still in the ring). Output: struct agxsys_crumb_out followed by `got` bytes of text,
 * whole lines "<seq> i<inst> <sec>.<ms3> <text>\n". When the buffer was too small for everything, ask again from next_from; the ring is complete once next_from == next_seq. */
#define IOCTL_AGXSYS_GET_CRUMBS        CTL_CODE(AGXSYS_DEVICE_TYPE, 0x803, METHOD_BUFFERED, FILE_READ_ACCESS)
struct agxsys_crumb_in {
    ULONG from_seq;
};
struct agxsys_crumb_out {
    ULONG version;     /* 1 */
    ULONG next_seq;    /* the seq the next line will get */
    ULONG oldest_seq;  /* the first seq still in the ring */
    ULONG inst;        /* driver instance number of the ring (up by one at every DriverEntry that adopted it) */
    ULONG nslots;
    ULONG got;         /* text bytes that follow this header */
    ULONG next_from;   /* where to go on */
    ULONG flags;       /* AGXSYS_ST_* */
};
/* GET_STATE: struct agxsys_state_out, no input */
#define IOCTL_AGXSYS_GET_STATE         CTL_CODE(AGXSYS_DEVICE_TYPE, 0x804, METHOD_BUFFERED, FILE_READ_ACCESS)
#define AGXSYS_ST_ADAPTER_BOUND 0x01u /* an adapter is running and bound to the control device (GET_LOG / RERUN work) */
#define AGXSYS_ST_SNAP_VALID    0x02u /* the log snapshot of the last stopped / failed instance is valid (GET_LOG serves it) */
#define AGXSYS_ST_RING_ARMED    0x04u
#define AGXSYS_ST_RING_FROM_FILE 0x08u /* this instance adopted the ring from \SystemRoot\Temp\agxkmd-crumbs.bin */
#define AGXSYS_ST_WDPOLL        0x10u /* registry WdPoll = 1 */
#define AGXSYS_ST_WD_MODULES    0x20u /* the dxgkrnl / dxgmms2 line globals were located */
#define AGXSYS_ST_LEGACY_PAGE   0x40u
#define AGXSYS_ST_HOOKED        0x80u /* the driver object's dispatch entries are chained behind the control device */
struct agxsys_state_out {
    ULONG version;      /* 1 */
    ULONG flags;        /* AGXSYS_ST_* */
    ULONG next_seq, oldest_seq, inst, nslots;
    ULONG flushes;      /* file flushes so far in this instance */
    LONG  load_status;  /* NTSTATUS of reading the .bin at DriverEntry (0xC0000034 = no file yet) */
    LONG  bin_status;   /* NTSTATUS of the last .bin write (0x103 = none yet) */
    LONG  txt_status;
    ULONG xlog_used;
    ULONG xlog_dropped;
    ULONG reserved[2];
    ULONGLONG load_time; /* KeQuerySystemTime (FILETIME) at the DriverEntry of the loaded image */
    char build[64];      /* "<build tag> <DriverVer> <compile date time>" of the loaded image */
};

/* GET_GPUSTATE (agxkmd only): the firmware-side GPU state report (core\agx_gpudiag.h), text "GPUDIAG ..." lines. Input: struct agxsys_gpustate_in. which 0 = read the state NOW (the crash log of
 * each firmware, the last event-ring entries of both roles, the recovery handshake words, the ASC / MMU fault words, the per-queue state; read only, nothing is acked or written);
 * which 1 = the report the driver took at the last GPU hang BEFORE the reset (STATUS_NO_DATA_DETECTED when no hang happened in this driver instance); which AGXSYS_GPUSTATE_HANG_NO + n =
 * hang report #n (1 = the first, taken before the first reset; the driver keeps #1 and the newest 3, STATUS_NO_DATA_DETECTED for one it no longer has; FWREC2.md Q3). Output: struct agxsys_gpustate_out
 * followed by `got` bytes of text. agxlog -g. */
#define IOCTL_AGXSYS_GET_GPUSTATE      CTL_CODE(AGXSYS_DEVICE_TYPE, 0x805, METHOD_BUFFERED, FILE_READ_ACCESS)
#define AGXSYS_GPUSTATE_HANG_NO 0x10000u /* which = this + n: hang report #n */
#define AGXSYS_GPUSTATE_BYTES 0x8000u /* the output buffer agxlog asks for: header + the largest report (AGX_DIAG_BYTES 0x6000) */
struct agxsys_gpustate_in {
    ULONG which;
};
struct agxsys_gpustate_out {
    ULONG version;   /* 1 */
    ULONG which;     /* as asked */
    ULONG got;       /* text bytes that follow this header */
    ULONG hang_n;    /* hang reports taken in this driver instance (the saved one is the newest) */
    ULONG hang_fence;/* the fence of the hung request the saved report was taken for (0 = unknown) */
    ULONG reserved;
};

/* FULLRESET.md Q5: read or set one runtime knob (core/agx_knob.h) of the running adapter, no restart. in and out: struct agxsys_knob_io.
 * op 0 = read, 1 = set; name = the registry value name (core/agx_knob.c, ASCII, case-blind); value in (set) and out (now); old = before; status = enum agx_knob_status
 * (0 ok, 1 unknown name, 2 out of range, 3 no running adapter, 4 bad request). The IOCTL itself succeeds whenever the buffer is big enough; the registry is not written. */
#define IOCTL_AGXSYS_KNOB              CTL_CODE(AGXSYS_DEVICE_TYPE, 0x806, METHOD_BUFFERED, FILE_WRITE_ACCESS)
#define AGXSYS_KNOB_NAME 32u
struct agxsys_knob_io {
    ULONG version;   /* 1 */
    ULONG op;        /* 0 read, 1 set */
    char name[AGXSYS_KNOB_NAME];
    ULONG value;
    ULONG old;
    ULONG status;
};

/* GET_SCANOUT (agxkmd only, SCANCAP.md / P9HANG.md Round 21c): the primary the panel is scanning out (DisplayMode 3: d->ff.shown_frame, the frame whose flip was displayed and reported), raw, as the allocation
 * holds it: linear rows, or the compressed data plane followed by the tag plane (decode on the host: tools/agxcap/scanout2png.py). METHOD_OUT_DIRECT: input struct agxsys_scanout_in (buffered), output
 * = struct agxsys_scanout_hdr followed by `got` raw bytes from byte `offset` of the frame (the output buffer's size less the header). Every call takes a fresh snapshot of the shown frame: read in chunks
 * until offset + got == total; the chunks belong to one frame while hdr.seq stays the same (pass the first chunk's seq as want_seq: a changed frame answers status AGXSYS_SCANOUT_CHANGED with no bytes).
 * The bytes are read from the segment's cached CPU view after a cache invalidate (never a memcpy from a Device mapping). The call blocks the allocation guard (paging of the shown frame) while it copies.
 * Errors: STATUS_BUFFER_TOO_SMALL (output < the header), STATUS_DEVICE_NOT_READY (no adapter bound). A frame that is not there is NOT an error: hdr.status says why. */
#define IOCTL_AGXSYS_GET_SCANOUT       CTL_CODE(AGXSYS_DEVICE_TYPE, 0x807, METHOD_OUT_DIRECT, FILE_READ_ACCESS)
#define AGXSYS_SCANOUT_MAGIC 0x31434353u /* "SCC1" */
#define AGXSYS_SCANOUT_OK       0u /* a frame is shown; bytes follow */
#define AGXSYS_SCANOUT_NO_FRAME 1u /* 2B is live but no primary has been shown (or the panel left it: boot framebuffer) */
#define AGXSYS_SCANOUT_OFF      2u /* 2B is off (DisplayMode 0 / 1 / 2, or 2B ended): the panel shows the POST buffer, use fbshot */
#define AGXSYS_SCANOUT_GONE     3u /* the shown frame's description or memory is not usable (not described, outside segment 1, not a copyable format) */
#define AGXSYS_SCANOUT_CHANGED  4u /* want_seq differs from the frame now shown (read again from offset 0) */
#define AGXSYS_SCANOUT_LINEAR     0u /* hdr.layout */
#define AGXSYS_SCANOUT_COMPRESSED 1u
#define AGXSYS_SCANOUT_ROUTE_SLOT 0u /* hdr.route: scanned as it is (EL2 SHOW) */
#define AGXSYS_SCANOUT_ROUTE_BOOT 1u /* the 2A copy thread draws it into the POST buffer (decoded for a compressed primary) */
#define AGXSYS_SCANOUT_FMT_BGRA8  0u /* hdr.format: byte order of the stored pixel */
#define AGXSYS_SCANOUT_FMT_RGBA8  1u
struct agxsys_scanout_in {
    ULONG offset;
    ULONG want_seq; /* 0 = any frame */
};
struct agxsys_scanout_hdr {
    ULONG magic;       /* AGXSYS_SCANOUT_MAGIC */
    ULONG version;     /* 1 */
    ULONG status;      /* AGXSYS_SCANOUT_* */
    ULONG seq;         /* the frame's number (flips displayed so far in this start, low 32 bits); 0 when no frame */
    ULONG width, height;
    ULONG pitch;       /* bytes per row of a linear frame; 0 for a compressed one */
    ULONG layout;      /* AGXSYS_SCANOUT_LINEAR / COMPRESSED */
    ULONG format;      /* AGXSYS_SCANOUT_FMT_* */
    ULONG route;       /* AGXSYS_SCANOUT_ROUTE_* */
    ULONG total;       /* bytes of the frame (linear: pitch * (h - 1) + w * 4; compressed: data plane + tag plane) */
    ULONG offset;      /* the offset this chunk starts at */
    ULONG got;         /* raw bytes that follow this header */
    ULONG data_bytes;  /* compressed: the data plane's size (the tag plane starts there); else 0 */
    ULONG tag_bytes;   /* compressed: the tag plane's size; else 0 */
    ULONG reserved;
    ULONGLONG pid;     /* the PresentId of the frame (0 for SetVidPnSourceAddress) */
    ULONGLONG addr;    /* PrimaryAddress dxgkrnl was told */
};

/* GET_SNAP (agxkmd only, SECS6-DESIGN 1.2, read only): a snapshot of the UMA pool structures (UMA table, UMAL page list and block list, PBD, CTX, HWM) as one virtual file, a chunk per call; the host tool is
 * tools/secsnap/psnap.py. METHOD_OUT_DIRECT: input struct agxsys_snap_in (buffered), output = struct agxsys_snap_out followed by `got` bytes of the file from `offset`. The file is struct agx_psnap_hdr
 * ('PSNP' v1, core/agx_umag.h), the buffer descriptors, then the raw bytes. Every call is taken under the submit gate (no job in flight) with a cache invalidate of what it reads; no register or memory is
 * written. A chunk belongs to the same file while hdr.seq (the jobs completed so far) stays the same: pass the first chunk's seq as want_seq, a changed seq answers status AGXSYS_SNAP_CHANGED with no bytes
 * (read again from offset 0). Errors: STATUS_BUFFER_TOO_SMALL (output < the header), STATUS_DEVICE_NOT_READY (no adapter bound); a busy gate or nothing mapped is a status, not an error code. */
#define IOCTL_AGXSYS_GET_SNAP          CTL_CODE(AGXSYS_DEVICE_TYPE, 0x808, METHOD_OUT_DIRECT, FILE_READ_ACCESS)
#define AGXSYS_SNAP_MAGIC 0x31504E53u /* "SNP1" */
#define AGXSYS_SNAP_OK      0u
#define AGXSYS_SNAP_CHANGED 1u /* want_seq differs from the jobs completed now */
#define AGXSYS_SNAP_NONE    2u /* the pool structures are not mapped */
#define AGXSYS_SNAP_BUSY    3u /* the submit gate stayed taken for 3 s */
struct agxsys_snap_in {
    ULONG offset;
    ULONG want_seq; /* 0 = any */
};
struct agxsys_snap_out {
    ULONG magic;   /* AGXSYS_SNAP_MAGIC */
    ULONG version; /* 1 */
    ULONG status;  /* AGXSYS_SNAP_* */
    ULONG seq;     /* the jobs completed so far (scv count, never 0 for a valid chunk) */
    ULONG total;   /* bytes of the file */
    ULONG offset;  /* the offset this chunk starts at */
    ULONG got;     /* bytes that follow this header */
    ULONG reserved;
};

#define AGXSYS_LOG_BYTES 0x4000u

#define AGXSYS_RERUN_COMPUTE_PASS 0x1u
#define AGXSYS_RERUN_RENDER_RAN   0x2u   /* RenderJob was 1 and the job ran to a verdict (or was refused: see the log) */
#define AGXSYS_RERUN_RENDER_PASS  0x4u

struct agxsys_rerun_out {
    ULONG version;   /* 1 */
    ULONG run;       /* number of this rerun since the driver instance started (1, 2, ...) */
    ULONG flags;     /* AGXSYS_RERUN_* */
    ULONG elapsed_ms;
};

#endif
