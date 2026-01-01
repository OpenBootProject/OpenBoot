// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Minimal static-code proof for the OpenBoot AuxKC resolver. */
typedef unsigned long u64;

struct openboot_aux_manifest {
    u64 magic;   /* "FBAUXKC1" */
    u64 version;
    u64 entry;
};

unsigned long openboot_aux_test(void)
{
    return 42;
}

__attribute__((used, section("__DATA,__fb_aux")))
struct openboot_aux_manifest openboot_manifest = {
    0x31434b5855414246UL,
    1,
    (u64)openboot_aux_test,
};

/* Required by kmutil for every kernel-collection module. */
typedef struct kmod_info {
    void *next;
    int info_version;
    unsigned int id;
    char name[64];
    char version[64];
    int reference_count;
    void *reference_list;
    u64 address;
    u64 size;
    u64 hdr_size;
    void *start;
    void *stop;
} kmod_info_t;

int openboot_kext_start(void)
{
    return 0;
}

int openboot_kext_stop(void)
{
    return 0;
}

__attribute__((used)) kmod_info_t kmod_info = {
    .info_version = 1,
    .name = "com.openboot.auxtest",
    .version = "1.0",
    .start = (void *)openboot_kext_start,
    .stop = (void *)openboot_kext_stop,
};
