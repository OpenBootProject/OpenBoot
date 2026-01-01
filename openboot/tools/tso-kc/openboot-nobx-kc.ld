/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
ENTRY(_start)

/*
 * No-boot-exec KC-layout openboot image (RESEARCH path: install via
 * `kmutil configure-boot` WITHOUT --raw so LocalPolicy gets `arex`, while
 * kcbz/textBootExec = 0 so iBoot keeps the direct EL2 handoff, no SPTM).
 *
 * Derived from the proven, kmutil-accepted BootKC script (openboot-kc.ld,
 * Exactly two
 * structural changes vs that proven image:
 *   1. no __TEXT_BOOT_EXEC segment / .boot_exec section (ncmds 8 -> 7),
 *      so kmutil derives kcbz = 0 (iBoot uses_sptm == (bx_size != 0)).
 *   2. LC_UNIXTHREAD pc = raw _start in __TEXT_EXEC (was: __TEXT_BOOT_EXEC
 *      base, the SPTM handoff convention).
 * Everything else is byte-identical in structure: MH_FILESET, KC segment
 * set/order __TEXT|__DATA_SPTM|__TEXT_EXEC|__PRELINK_INFO|__DATA|__LINKEDIT,
 * 0x4000 alignment, vmsize == filesize (fully file-backed), zero
 * LC_FILESET_ENTRY, constant vmaddr - fileoff = _va_base (iBoot does not
 * parse load commands at boot; it copies linearly).
 */

_va_base = 0xFFFFFE0007004000;
/* Layout 2 (2026-11-20, "big layout"; layout 1: KC_TEXT_EXEC_OFF 0x200000, text at least 0x100000, KC_PAYLOAD_OFF 0xef8000, KC_OBJECT_SIZE 0x1700000).
 *   0 .. KC_TEXT_EXEC_OFF                       the header page, .rodata, .rela.dyn, then the zero __DATA_SPTM reserve. Room: 0x7fc000 (layout 1: 0x1fc000).
 *   KC_TEXT_EXEC_OFF .. + KC_TEXT_SIZE          __TEXT_EXEC (.init, .text), padded to exactly KC_TEXT_SIZE. Room: 0x400000 (layout 1: 0x100000 minimum, no maximum).
 *   .. KC_PAYLOAD_OFF                           __PRELINK_INFO, .data, .bss, the main stacks. Room: 0x1bb4000 (layout 2: 0x1bf4000; layout 1: 0xbf4000).
 *   KC_PAYLOAD_OFF .. KC_OBJECT_SIZE - 0x4000   the FD package (16 KiB header + 256 KiB measured slot + 8 MiB FD), then the __LINKEDIT page.
 * Layout 3 (2026-12-03): the package grew by the slot (0x40000), KC_PAYLOAD_OFF fell from 0x27f8000 to 0x27b8000; the data room lost 0x40000.
 * Every number here is a fixed offset an installed KC and every image sideloaded into it share (src/sideload.h SL_KC_*, src/fdpkg.h OB_KC_*):
 * changing one is a reinstall, and check_image_layout.sh (IMAGE_LAYOUT_MODE=kc, run by link-kc.sh) checks the ELF against those headers.
 * No chainload hole applies to a KC: iBoot loads it itself and puts its blobs, the boot args and the WFI pages behind KC_OBJECT_SIZE.
 *
 * KC_TEXT_EXEC_OFF: the fixed offset of __TEXT_EXEC (.init, _vectors_start) from the object base. iBoot locks every core's RVBAR at that page of the installed KC.
 * KC_TEXT_SIZE: the size of __TEXT_EXEC in every KC build. The installed KC's text is read-only to a secondary core: an image sideloaded into that install whose
 * text is SHORTER puts the start of .data (.data.smp_shared: the spin table and the probe mailbox the debug core writes at its start) inside that region, and the
 * debug core's start flag never lands (run secboot-a8b-off1 2026-11-16: text 0xf8000 under an installed 0x100000, .data at 0x2fc000, `Starting CPU 17 ...
 * Failed!`, DEBUG CORE FAILED). Layout 1 padded the text up to a minimum; layout 2 pads it to exactly KC_TEXT_SIZE and refuses a longer one, so the installed KC
 * and every image sideloaded into it end their text at the same address by construction (sideload.c refuses a KC with another text size).
 * KC_OBJECT_SIZE: the file size of every KC build, __LINKEDIT included (src/fdpkg.h OB_KC_OBJECT_SIZE).
 * KC_PAYLOAD_OFF: where the FD package lies (src/fdpkg.h OB_KC_PAYLOAD_OFF, tools/obpack.py pack-kc): the 16 KiB header, the 256 KiB slot and the 8 MiB FD, ending at
 * the __LINKEDIT page. The daily KC boots UEFI from it (fd_embed.c, the same package a raw full object carries behind its image). */
KC_TEXT_EXEC_OFF = 0x800000;
KC_TEXT_SIZE = 0x400000;
KC_OBJECT_SIZE = 0x3000000;
KC_PAYLOAD_OFF = 0x27b8000;

_stack_size = 0x20000;
_stack_size_el3 = 0x8000;


/* We are actually relocatable */
. = 0;

PHDRS
{
  hdr PT_LOAD;
  rs PT_LOAD;
  rx PT_LOAD;
  rw PT_LOAD;
  le PT_LOAD;
}

SECTIONS {
    _base = .;

    .header : {
        _mach_header = .;
        /* mach-o header */
        LONG(0xfeedfacf); /* magic */
        LONG(0x100000c); /* cputype */
        LONG(0x02); /* cpusubtype */
        LONG(0x0c); /* filetype = MH_FILESET */
        LONG(7); /* ncmds: UNIXTHREAD + 6 SEGMENT_64 (no __TEXT_BOOT_EXEC) */
        LONG(_cmd_end - _cmd_start); /* sizeofcmds */
        LONG(4); /* flags */
        LONG(0); /* reserved */

        _cmd_start = .;

        /* unix_thread: entry = raw _start inside __TEXT_EXEC. With
         * bx_size == 0 iBoot lays the object out itself and hands off
         * directly at this pc (no SPTM, XNU-style boot-exec ABI). */
        LONG(0x5); /* type = UNIX_THREAD */
        LONG(0x120); /* cmdsize */
        LONG(6); /* ARM_THREAD64 */
        LONG(0x44); /* length */
        . += 32 * 8; /* registers (x0..x31) */
        QUAD(_start + _va_off) /* pc = VA of _start */
        . += 8; /* registers */
        ASSERT(. - _cmd_start == 0x120, "Bad unix_thread structure");

        /* segment __TEXT: ro region (header + rodata + rela) */
        LONG(0x19); /* type = SEGMENT_64 */
        LONG(0x48); /* cmdsize */
        LONG(0x45545f5f); LONG(0x00005458); LONG(0); LONG(0); /* segname = "__TEXT" */
        QUAD(ADDR(.header) + _va_off); /* vmaddr */
        QUAD(_hdr_end - ADDR(.header)); /* vmsize */
        QUAD(ADDR(.header) - _base); /* fileoff */
        QUAD(_hdr_end - ADDR(.header)); /* filesize */
        LONG(PROT_READ); /* maxprot */
        LONG(PROT_READ); /* initprot */
        LONG(0); /* nsects */
        LONG(0); /* flags */

        /* segment __DATA_SPTM: rs region, reserved (kept: matches the
         * proven kmutil-accepted file; only SPTM would use it) */
        LONG(0x19);
        LONG(0x48);
        LONG(0x41445f5f); LONG(0x535f4154); LONG(0x004d5450); LONG(0); /* "__DATA_SPTM" */
        QUAD(ADDR(.sptm_reserve) + _va_off); /* vmaddr */
        QUAD(SIZEOF(.sptm_reserve)); /* vmsize */
        QUAD(ADDR(.sptm_reserve) - _base); /* fileoff */
        QUAD(SIZEOF(.sptm_reserve)); /* filesize */
        LONG(PROT_READ); /* maxprot */
        LONG(PROT_READ); /* initprot */
        LONG(0); /* nsects */
        LONG(0); /* flags */

        /* segment __TEXT_EXEC: rx region (vectors first, then _start + code) */
        LONG(0x19);
        LONG(0x48);
        LONG(0x45545f5f); LONG(0x455f5458); LONG(0x00434558); LONG(0); /* "__TEXT_EXEC" */
        QUAD(ADDR(.init) + _va_off); /* vmaddr */
        QUAD(_text_size); /* vmsize */
        QUAD(ADDR(.init) - _base); /* fileoff */
        QUAD(_text_size); /* filesize */
        LONG(PROT_READ | PROT_EXECUTE); /* maxprot */
        LONG(PROT_READ | PROT_EXECUTE); /* initprot */
        LONG(0); /* nsects */
        LONG(0); /* flags */

        /* segment __PRELINK_INFO: rw region head; __info plist (no kexts)
         * — this exact section is what kmutil inspect -B requires. */
        LONG(0x19);
        LONG(0x98); /* cmdsize = 72 + 1 section */
        LONG(0x52505f5f); LONG(0x4e494c45); LONG(0x4e495f4b); LONG(0x00004f46); /* "__PRELINK_INFO" */
        QUAD(ADDR(.prelink_info) + _va_off); /* vmaddr */
        QUAD(SIZEOF(.prelink_info)); /* vmsize */
        QUAD(ADDR(.prelink_info) - _base); /* fileoff */
        QUAD(SIZEOF(.prelink_info)); /* filesize */
        LONG(PROT_READ | PROT_WRITE); /* maxprot */
        LONG(PROT_READ | PROT_WRITE); /* initprot */
        LONG(1); /* nsects */
        LONG(0); /* flags */
        /* section_64: __info */
        LONG(0x6e695f5f); LONG(0x00006f66); LONG(0); LONG(0); /* sectname = "__info" */
        LONG(0x52505f5f); LONG(0x4e494c45); LONG(0x4e495f4b); LONG(0x00004f46); /* segname = "__PRELINK_INFO" */
        QUAD(ADDR(.prelink_info) + _va_off); /* addr */
        QUAD(SIZEOF(.prelink_info)); /* size */
        LONG(ADDR(.prelink_info) - _base); /* offset */
        LONG(0); /* align */
        LONG(0); /* reloff */
        LONG(0); /* nreloc */
        LONG(0); /* flags */
        LONG(0); LONG(0); LONG(0); /* reserved1..3 */

        /* segment __DATA: rw region (data + bss + stacks + payload, fully file-backed) */
        LONG(0x19);
        LONG(0x48);
        LONG(0x41445f5f); LONG(0x00004154); LONG(0); LONG(0); /* "__DATA" */
        QUAD(ADDR(.data) + _va_off); /* vmaddr */
        QUAD(_data_size); /* vmsize */
        QUAD(ADDR(.data) - _base); /* fileoff */
        QUAD(_data_size); /* filesize == vmsize (no bss gap, like a stock KC) */
        LONG(PROT_READ | PROT_WRITE); /* maxprot */
        LONG(PROT_READ | PROT_WRITE); /* initprot */
        LONG(0); /* nsects */
        LONG(0); /* flags */

        /* segment __LINKEDIT: le region */
        LONG(0x19);
        LONG(0x48);
        LONG(0x494c5f5f); LONG(0x44454b4e); LONG(0x00005449); LONG(0); /* "__LINKEDIT" */
        QUAD(ADDR(.linkedit) + _va_off); /* vmaddr */
        QUAD(SIZEOF(.linkedit)); /* vmsize */
        QUAD(ADDR(.linkedit) - _base); /* fileoff */
        QUAD(SIZEOF(.linkedit)); /* filesize */
        LONG(PROT_READ); /* maxprot */
        LONG(PROT_READ); /* initprot */
        LONG(0); /* nsects */
        LONG(0); /* flags */

        _cmd_end = .;

        . = ALIGN(0x4000);
    } :hdr

    /* rodata lives in the ro (__TEXT) region */
    .rodata : ALIGN(0x4000) {
        *(.rodata)
        *(.rodata.*)
        . = ALIGN(8);
    } :hdr

    /* relocations are also read-only boot metadata (__TEXT region) */
    .rela.dyn : ALIGN(8) {
        _rela_start = .;
        *(.rela)
        *(.rela.text)
        *(.rela.got)
        *(.rela.plt)
        *(.rela.bss)
        *(.rela.ifunc)
        *(.rela.text.*)
        *(.rela.data)
        *(.rela.data.*)
        *(.rela.rodata)
        *(.rela.rodata*)
        *(.rela.dyn)
        _rela_end = .;
        . = ALIGN(0x4000);
    } :hdr
    /* __TEXT segment ends here (header + rodata + rela), but the direct-EL2
     * executable map does NOT: memory.c maps [_base, _rodata_end) as the
     * only EL2-executable DRAM (EL2_DRAM_XN default on), and on the no-SPTM
     * path mmu_init runs on this image. _rodata_end is therefore placed
     * AFTER .init/.text below so the running code is inside the map and
     * everything from .prelink_info on stays execute-never
     * (tests/dbg_host/check_el2_xn_image.sh gates this on the KC ELF). */
    _hdr_end = .;

    /* __DATA_SPTM: kept from the proven file (reserve only, contents zero) */
    /* __TEXT_EXEC starts at a FIXED offset, KC_TEXT_EXEC_OFF: iBoot locks every core's RVBAR at its first page (the entry's page, runs kc-plain2 / kcfix-sl) and the
     * debug core's park pad lies at _vectors_start + 0x780 (dbg_park_pad.inc). An image sideloaded into a KC install must have both at the same address, so every
     * KC build has them at the same offset whatever .rodata weighs; the reserve fills the gap (its contents are zero, only SPTM would use it). */
    _sptm_lo = ALIGN(0x4000);
    ASSERT(_sptm_lo + 0x4000 <= KC_TEXT_EXEC_OFF, "__TEXT (header + rodata + rela) outgrew KC_TEXT_EXEC_OFF: raise it (one reinstall; every KC-layout sideload image must follow)")
    .sptm_reserve : ALIGN(0x4000) {
        . += KC_TEXT_EXEC_OFF - _sptm_lo;
    } :rs

    _text_start = .;
    ASSERT(_text_start == KC_TEXT_EXEC_OFF, "__TEXT_EXEC is not at KC_TEXT_EXEC_OFF")
    .init : ALIGN(0x4000) {
        *(.init)
        *(.init.*)
    } :rx
    .text : ALIGN(0x4000) {
        *(.text)
        *(.text.*)
        *(.boot_exec)      /* inert leftover inputs (no .boot_exec is */
        *(.boot_exec.*)    /*  produced anymore) fold into rx text   */
        . = ALIGN(8);
        *(.got.plt)
        . = ALIGN(0x4000);
        _text_used_end = .;  /* the end of the code itself; the rest up to KC_TEXT_SIZE is padding (check_image_layout.sh prints the slack) */
        ASSERT(. <= KC_TEXT_EXEC_OFF + KC_TEXT_SIZE, "__TEXT_EXEC (.init + .text) outgrew KC_TEXT_SIZE: raise it (one reinstall; every KC-layout sideload image must follow)")
        . = KC_TEXT_EXEC_OFF + KC_TEXT_SIZE;
    } :rx
    _text_size = . - _text_start;
    ASSERT(_text_size == KC_TEXT_SIZE, "__TEXT_EXEC is not KC_TEXT_SIZE")
    /* End of the EL2 executable map: _base .. _rodata_end covers header,
     * rodata, rela, the (unused, zero) SPTM reserve and all of .init/.text.
     * See the comment at _hdr_end above. */
    _rodata_end = .;

    /* __PRELINK_INFO: rw region head; __info plist (no kexts) —
     * see tools/tso-kc/prelink_info.S */
    .prelink_info : ALIGN(0x4000) {
        KEEP(*(.prelink_info))
        . = ALIGN(0x4000);
    } :rw

    _data_start = .;
    .data : ALIGN(0x4000) {
        _smp_shared_start = .;
        *(.data.smp_shared)
        . = ALIGN(0x4000);
        _smp_shared_end = .;
        *(.data)
        *(.data.*)
        . = ALIGN(8);
        _got_start = .;
        *(.got)
        _got_end = .;
        . = ALIGN(0x4000);
        _file_end = .;
    } :rw
    /* fully file-backed bss/stacks/payload: every KC segment has vmsize == filesize */
    .bss : ALIGN(0x4000) {
        _bss_start = .;
        *(.bss)
        *(.bss.*)
        *(.dynbss)
        *(COMMON)
        . = ALIGN(0x4000);
        _bss_end = .;
        PROVIDE(_stack_top_el3 = .);
        . += _stack_size_el3;
        PROVIDE(_stack_bot_el3 = .);
        . = ALIGN(0x4000);
        PROVIDE(_stack_top = .);
        . += _stack_size;
        PROVIDE(_stack_bot = .);
        . = ALIGN(0x4000);
        _kc_stacks_end = .;
        /* the FD package at its fixed offset; the object ends behind it with __LINKEDIT, so every KC build is KC_OBJECT_SIZE bytes and the running size
         * `sideload image kc` checks against is the same for every build (iBoot places its blobs right behind the object it loaded) */
        . += KC_PAYLOAD_OFF - _kc_stacks_end;
        _payload_start = .;
        . += 0x844000; /* FDPKG_HDR_SIZE + FDPKG_SLOT_SIZE + FDPKG_FD_SIZE */
        PROVIDE(_payload_end = .);
    } :rw
    ASSERT(_kc_stacks_end <= KC_PAYLOAD_OFF, "the KC's data, bss and stacks reach KC_PAYLOAD_OFF: raise KC_PAYLOAD_OFF and KC_OBJECT_SIZE together (one reinstall)")
    ASSERT(_payload_start == KC_PAYLOAD_OFF, "the FD package is not at KC_PAYLOAD_OFF")
    ASSERT(_payload_end == KC_OBJECT_SIZE - 0x4000, "the FD package does not end at the __LINKEDIT page")
    _data_size = . - _data_start;
    _low_end = _file_end; /* smp_image_to_poc cleans _base.._low_end */
    _end = .;

    .linkedit : ALIGN(0x4000) {
        . += 0x4000;
    } :le
    _file_image_end = .;
    ASSERT(_file_image_end == KC_OBJECT_SIZE, "the KC file is not KC_OBJECT_SIZE bytes")

    .symtab 0 : { *(.symtab) }
    .strtab 0 : { *(.strtab) }
    .shstrtab 0 : { *(.shstrtab) }

    /DISCARD/ : {
        *(.discard)
        *(.discard.*)
        *(.interp .dynamic)
        *(.dynsym .dynstr .hash .gnu.hash)
        *(.eh_frame)
        *(.gnu.version*)
        *(.note*)
        *(.comment*)
        *(.ARM.attributes)
    }

    .empty (NOLOAD) : {
        *(.plt) *(.plt.*) *(.iplt) *(.igot)
        *(.data.rel.ro)
    }
    ASSERT(SIZEOF(.empty) == 0, "Unexpected sections detected!")

    .got.plt (NOLOAD) : {
        *(.got.plt)
    }
    ASSERT(SIZEOF(.got.plt) == 0 || SIZEOF(.got.plt) == 0x18, "Unexpected GOT PLT detected!")

    .stab          0 : { *(.stab) }
    .stabstr       0 : { *(.stabstr) }
    .stab.excl     0 : { *(.stab.excl) }
    .stab.exclstr  0 : { *(.stab.exclstr) }
    .stab.index    0 : { *(.stab.index) }
    .stab.indexstr 0 : { *(.stab.indexstr) }
    .comment       0 : { *(.comment) }
    .debug          0 : { *(.debug) }
    .line           0 : { *(.line) }
    .debug_srcinfo  0 : { *(.debug_srcinfo) }
    .debug_sfnames  0 : { *(.debug_sfnames) }
    .debug_aranges  0 : { *(.debug_aranges) }
    .debug_pubnames 0 : { *(.debug_pubnames) }
    .debug_info     0 : { *(.debug_info .gnu.linkonce.wi.*) }
    .debug_abbrev   0 : { *(.debug_abbrev) }
    .debug_line     0 : { *(.debug_line) }
    .debug_frame    0 : { *(.debug_frame) }
    .debug_str      0 : { *(.debug_str) }
    .debug_loc      0 : { *(.debug_loc) }
    .debug_macinfo  0 : { *(.debug_macinfo) }
    .debug_weaknames 0 : { *(.debug_weaknames) }
    .debug_funcnames 0 : { *(.debug_funcnames) }
    .debug_typenames 0 : { *(.debug_typenames) }
    .debug_varnames  0 : { *(.debug_varnames) }
    .debug_pubtypes 0 : { *(.debug_pubtypes) }
    .debug_ranges   0 : { *(.debug_ranges) }
    .debug_types    0 : { *(.debug_types) }
    .debug_addr     0 : { *(.debug_addr) }
    .debug_line_str 0 : { *(.debug_line_str) }
    .debug_loclists 0 : { *(.debug_loclists) }
    .debug_macro    0 : { *(.debug_macro) }
    .debug_names    0 : { *(.debug_names) }
    .debug_rnglists 0 : { *(.debug_rnglists) }
    .debug_str_offsets 0 : { *(.debug_str_offsets) }
    .debug_sup      0 : { *(.debug_sup) }
}

PROT_READ = 0x01;
PROT_WRITE = 0x02;
PROT_EXECUTE = 0x04;

_va_off = _va_base - _base;
