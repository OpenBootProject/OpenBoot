/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/* __PRELINK_INFO,__info for the no-boot-exec KC openboot image: a minimal
 * kernel-collection info plist with an empty prelink dictionary (openboot
 * ships no kexts). Payload byte-identical to the proven kmutil-accepted
 * BootKC image and to m1n1-kc.macho (kc-format-recon.md §2). */

.section .prelink_info, "a"

.globl _prelink_info_start
_prelink_info_start:
    .ascii "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    .ascii "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">"
    .ascii "<plist version=\"1.0\"><dict>"
    .ascii "<key>KMBuildVersion</key><string>openboot-kc</string>"
    .ascii "<key>ManagerVersion</key><integer>1</integer>"
    .ascii "<key>OSPrelinkInfoContainsUUIDs</key><true/>"
    .ascii "<key>_PrelinkInfoDictionary</key><array></array>"
    .ascii "<key>_PrelinkKCID</key><data>AAAAAAAAAAAAAAAAAAAAAA==</data>"
    .ascii "</dict></plist>"
    .byte 0
    .balign 0x4000
