/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/*
 * Test-only helper: more libntfs-3g image surgery than ntfs_populate.c needs, so the NTFS
 * reader is checked against layouts produced by independent code:
 *
 *   ntfs_mutate delete     IMAGE PATH...
 *       unlink files (leaves stale index blocks / freed clusters behind)
 *   ntfs_mutate fill       IMAGE DIR COUNT SIZE
 *       create directory DIR in the root with up to COUNT files of SIZE bytes each (names
 *       f00000, f00001, ...; stops quietly when the volume is full and prints "filled N");
 *       with SIZE = cluster size and every other file deleted afterwards, the free space is
 *       a comb that fragments whatever is written next
 *   ntfs_mutate sparse     IMAGE NAME SIZE START,LEN,MUL,ADD...
 *       create a sparse root file of SIZE bytes holding only the given data windows, each
 *       window byte (position * MUL + ADD) & 0xff; everything else is a hole
 *
 * Not part of the product; links libntfs-3g only on the machine that runs the tests.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "attrib.h"
#include "dir.h"
#include "inode.h"
#include "security.h"
#include "types.h"
#include "unistr.h"
#include "volume.h"

static ntfs_inode *create_file(ntfs_inode *parent, const char *name)
{
    ntfschar *ucs = NULL;
    int length = ntfs_mbstoucs(name, &ucs);
    if (length < 0) {
        fprintf(stderr, "bad name %s\n", name);
        return NULL;
    }
    ntfs_inode *ni = ntfs_create(parent, 0, ucs, (u8)length, S_IFREG);
    free(ucs);
    if (!ni)
        fprintf(stderr, "ntfs_create(%s) failed: %s\n", name, strerror(errno));
    return ni;
}

static int cmd_delete(ntfs_volume *vol, int argc, char **argv)
{
    int failures = 0;
    for (int i = 0; i < argc; i++) {
        char *slash = strrchr(argv[i], '/');
        const char *leaf = slash ? slash + 1 : argv[i];
        char *dir_path = strdup(argv[i]);
        if (slash)
            dir_path[slash - argv[i] + (slash == argv[i])] = 0;
        else
            strcpy(dir_path, "/");
        ntfs_inode *dir = ntfs_pathname_to_inode(vol, NULL, dir_path);
        ntfs_inode *ni = ntfs_pathname_to_inode(vol, NULL, argv[i]);
        ntfschar *ucs = NULL;
        int length = ntfs_mbstoucs(leaf, &ucs);
        if (!dir || !ni || length < 0 ||
            ntfs_delete(vol, argv[i], ni, dir, ucs, (u8)length)) {
            fprintf(stderr, "delete %s failed: %s\n", argv[i], strerror(errno));
            failures++;
        }
        free(ucs);
        free(dir_path);
        /* ntfs_delete() closed both inodes on success */
    }
    return failures ? 1 : 0;
}

static int cmd_fill(ntfs_volume *vol, int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "fill DIR COUNT SIZE\n");
        return 2;
    }
    unsigned count = (unsigned)strtoul(argv[1], NULL, 10);
    size_t size = (size_t)strtoul(argv[2], NULL, 10);
    ntfs_inode *root = ntfs_inode_open(vol, FILE_root);
    if (!root || !size)
        return 1;
    ntfschar *ucs = NULL;
    int length = ntfs_mbstoucs(argv[0], &ucs);
    ntfs_inode *dir = length < 0 ? NULL : ntfs_create(root, 0, ucs, (u8)length, S_IFDIR);
    free(ucs);
    if (!dir) {
        perror("create dir");
        return 1;
    }
    char *buffer = calloc(1, size);
    int result = 0;
    unsigned created = 0;
    for (unsigned i = 0; i < count; i++) {
        char name[32];
        snprintf(name, sizeof(name), "f%05u", i);
        ntfs_inode *ni = create_file(dir, name);
        ntfs_attr *na = ni ? ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0) : NULL;
        int ok = na && ntfs_attr_pwrite(na, 0, (s64)size, buffer) == (s64)size;
        if (na)
            ntfs_attr_close(na);
        if (ni && ntfs_inode_close_in_dir(ni, dir))
            ok = 0;
        if (!ok) { /* volume full: COUNT is an upper bound, not a promise */
            fprintf(stderr, "fill stopped at file %u: %s\n", i, strerror(errno));
            break;
        }
        created++;
    }
    printf("filled %u\n", created);
    free(buffer);
    if (ntfs_inode_close_in_dir(dir, root))
        result = 1;
    if (ntfs_inode_close(root))
        result = 1;
    return result;
}

static int cmd_sparse(ntfs_volume *vol, int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "sparse NAME SIZE START,LEN,MUL,ADD...\n");
        return 2;
    }
    s64 size = (s64)strtoull(argv[1], NULL, 10);
    ntfs_inode *root = ntfs_inode_open(vol, FILE_root);
    ntfs_inode *ni = root ? create_file(root, argv[0]) : NULL;
    if (!ni)
        return 1;
    /* the same call "setfattr -n system.ntfs_attrib" makes on a mounted volume: archive|sparse */
    le32 attributes = const_cpu_to_le32(0x220);
    if (ntfs_set_ntfs_attrib(ni, (const char *)&attributes, sizeof(attributes), 0)) {
        perror("ntfs_set_ntfs_attrib");
        return 1;
    }
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
    if (!na || !NAttrSparse(na)) {
        fprintf(stderr, "attribute did not become sparse\n");
        return 1;
    }
    if (ntfs_attr_truncate(na, size)) {
        perror("ntfs_attr_truncate");
        return 1;
    }
    static char buffer[1 << 16];
    for (int i = 2; i < argc; i++) {
        unsigned long long start, length;
        unsigned mul, add;
        if (sscanf(argv[i], "%llu,%llu,%u,%u", &start, &length, &mul, &add) != 4) {
            fprintf(stderr, "bad window %s\n", argv[i]);
            return 2;
        }
        for (unsigned long long done = 0; done < length;) {
            size_t n = length - done < sizeof(buffer) ? (size_t)(length - done) : sizeof(buffer);
            for (size_t k = 0; k < n; k++)
                buffer[k] = (char)((start + done + k) * mul + add);
            if (ntfs_attr_pwrite(na, (s64)(start + done), (s64)n, buffer) != (s64)n) {
                fprintf(stderr, "pwrite failed at %llu: %s\n", start + done, strerror(errno));
                return 1;
            }
            done += n;
        }
    }
    ntfs_attr_close(na);
    int result = ntfs_inode_close_in_dir(ni, root) ? 1 : 0;
    if (ntfs_inode_close(root))
        result = 1;
    return result;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "usage: %s delete|fill|sparse IMAGE ...\n", argv[0]);
        return 2;
    }
    ntfs_volume *vol = ntfs_mount(argv[2], 0);
    if (!vol) {
        perror("ntfs_mount");
        return 1;
    }
    int result;
    if (!strcmp(argv[1], "delete"))
        result = cmd_delete(vol, argc - 3, argv + 3);
    else if (!strcmp(argv[1], "fill"))
        result = cmd_fill(vol, argc - 3, argv + 3);
    else if (!strcmp(argv[1], "sparse"))
        result = cmd_sparse(vol, argc - 3, argv + 3);
    else {
        fprintf(stderr, "unknown command %s\n", argv[1]);
        result = 2;
    }
    if (ntfs_umount(vol, FALSE)) {
        perror("ntfs_umount");
        result = 1;
    }
    return result;
}
