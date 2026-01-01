/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: The Asahi Linux Contributors */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* Portions derived from m1n1, MIT, see openboot/LICENSE.MIT */
ENTRY(_start)

_stack_size = 0x20000;
_stack_size_el3 = 0x8000;

/* We are actually relocatable */
. = 0;

PHDRS
{
  hdr PT_LOAD;
  text PT_LOAD;
  rodata PT_LOAD;
  data PT_LOAD;
}

/*
 * The image layout (docs/chainload.md, "What the image lies on"). The numbers live here and in src/fdpkg.h (OB_IMAGE_SPAN) only;
 * tests/dbg_host/check_image_layout.sh reads them from the ELF's symbols and checks them against fdpkg.h.
 *
 *   0 .. _file_end                       .init, .text, .rodata, .rela.dyn, .data: everything the file carries. Grows up, to _chainload_hole_lo.
 *   _chainload_hole_lo .. _hi            .chainload_hole: a pad nothing is linked into. When the image is chainloaded over the first stage, iBoot's
 *                                        BootArgs page and its three WFI pages lie here (image offsets 0xbf8000..0xc08000, then one margin page;
 *                                        BootArgs is the margin below). A live stack on the first WFI page never brought the debug core up ("no KIS node", 7 of 7).
 *   _bss_start .. _bss_end               .bss (the large objects, the SMP stacks, the small statics). Grows up, to _stack_top_el3.
 *   _stack_top_el3 .. _end               the EL3 and the main stack at the top of the span.
 *
 * The hole is a fixed image offset: it is where the first stage's blobs end, not a property of this image, so a larger image does not move it.
 * Before 2026-11-20 the span was 0xe00000 and the hole lay inside the stack slots of CPUs that do not exist (the live slots had to end below
 * the hole with 64 KiB of slack): .bss was one 64 KiB step from failing the link. Now nothing but the pad can lie on the hole by construction, and the two
 * growth areas have their own limits (ASSERTs below, slack printed by check_image_layout.sh).
 * Sections are 16 KiB aligned (the EL2 page); .bss is 64 KiB aligned (`hosts` is).
 */
_image_span = 0x2000000;            /* src/fdpkg.h OB_IMAGE_SPAN */
_chainload_hole_off = 0xbf8000;     /* the BootArgs page (it is also the margin page below the first WFI page) */
_chainload_hole_size = 0x14000;     /* BootArgs, the three WFI pages 0xbfc000..0xc08000 and one margin page above: 0xbf8000..0xc0c000 */

SECTIONS {
    _base = .;

    _text_start = .;
    .init : ALIGN(0x4000) {
        *(.init)
        *(.init.*)
    } :text
    .text : ALIGN(0x4000) {
        *(.text)
        *(.text.*)
        *(.boot_exec)
        *(.boot_exec.*)
        . = ALIGN(8);
        *(.got.plt)
        . = ALIGN(0x4000);
    } :text
    _text_size = . - _text_start;
    .rodata : ALIGN(0x4000) {
        *(.rodata)
        *(.rodata.*)
        . = ALIGN(8);
    } :rodata
    .rela.dyn : {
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
    } :rodata
    _rodata_end = .;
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
    } :data
    _low_end = .;
    ASSERT(_low_end <= _base + _chainload_hole_off, "text + rodata + rela + data reach the chainload hole: raise the hole only with a new first stage, else this is the limit of the file-backed part")
    . = _base + _chainload_hole_off;
    .chainload_hole (NOLOAD) : {
        _chainload_hole_lo = .;
        . += _chainload_hole_size;
        _chainload_hole_hi = .;
    } :data
    .bss : ALIGN(0x10000) {
        _bss_start = .;
        /* The three large objects first, then the SMP stacks, then everything else: growth of the small statics moves _bss_end only. */
        *(.bss.hosts)       /* 64 KiB aligned like .bss itself: no padding in front of it */
        *(.bss.el2_vm)
        *(.bss.el2_state)
        _smp_stacks_start = .;
        *(.bss.secondary_stacks)
        _smp_stacks_end = .;
        *(.bss.dummy_stack)
        *(.bss.dummy_stack_el1)
        *(.bss.secondary_stacks_el3)
        /* The small statics follow in link order (the MTP pool is not among them: it lies in the DBG region, ui_mtp_probe.c). */
        *(.bss)
        *(.bss.*)
        *(.dynbss)
        *(COMMON)
        _bss_end = .;
    } : data
    /* The main stacks sit at the top of the span whatever .bss holds: a .bss that outgrows the span is a link error here, not a larger image. */
    _stacks_off = _image_span - 0x30000;   /* .stack_el3 (64 KiB step) + .stack (0x20000) */
    ASSERT(_bss_end <= _base + _stacks_off, ".bss outgrew its span (it ends at the EL3 stack, _image_span - 0x30000)")
    . = _base + _stacks_off;
    .stack_el3 : ALIGN(0x10000) {
        _stack_top_el3 = .;  /* not PROVIDE: check_image_layout.sh reads it (bss-slack) */
        . += _stack_size_el3 - 8;
        QUAD(0x5176694b43415453);
        PROVIDE(_stack_bot_el3 = .);
    }
    .stack : ALIGN(0x10000) {
        PROVIDE(_stack_top = .);
        . += _stack_size - 8;
        QUAD(0x544f424b43415453);
        PROVIDE(_stack_bot = .);
    } :data
    ASSERT(ALIGN(0x10000) == ., "Stack size is not aligned!")
    _data_size = . - _data_start;
    _end = .;

    _smp_stack_slot = 0x10000;     /* SECONDARY_STACK_SIZE */
    ASSERT(_smp_stacks_end - _smp_stacks_start == 32 * _smp_stack_slot, "secondary_stacks is not 32 slots of 64 KiB")
    ASSERT(_bss_start >= _chainload_hole_hi, ".bss starts on the chainload hole")
    ASSERT(_end - _base == _image_span, "the image span is not _image_span (src/fdpkg.h OB_IMAGE_SPAN)")
    _payload_start = .;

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
