/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

/*
 * Test-only helper: copy a host directory tree into an NTFS image using the
 * stock libntfs-3g, so the NTFS reader is checked against images produced by
 * independent code. Not part of the product; links libntfs-3g only on the
 * machine that runs the tests (see efi/tests/fetch_fs_tools.sh).
 *
 *   ntfs_populate IMAGE SOURCE_DIR
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "attrib.h"
#include "dir.h"
#include "inode.h"
#include "types.h"
#include "unistr.h"
#include "volume.h"

static int copy_tree(ntfs_volume *vol, ntfs_inode *parent, const char *host_dir);

static ntfs_inode *create_entry(ntfs_inode *parent, const char *name, mode_t mode)
{
    ntfschar *ucs = NULL;
    int length = ntfs_mbstoucs(name, &ucs);
    if (length < 0) {
        fprintf(stderr, "bad name %s\n", name);
        return NULL;
    }
    ntfs_inode *ni = ntfs_create(parent, 0, ucs, (u8)length, mode);
    free(ucs);
    if (!ni)
        fprintf(stderr, "ntfs_create(%s) failed: %s\n", name, strerror(errno));
    return ni;
}

static int copy_file(ntfs_inode *parent, const char *name, const char *host_path)
{
    int fd = open(host_path, O_RDONLY);
    if (fd < 0) {
        perror(host_path);
        return -1;
    }
    ntfs_inode *ni = create_entry(parent, name, S_IFREG);
    if (!ni) {
        close(fd);
        return -1;
    }
    ntfs_attr *na = ntfs_attr_open(ni, AT_DATA, AT_UNNAMED, 0);
    if (!na) {
        perror("ntfs_attr_open");
        ntfs_inode_close(ni);
        close(fd);
        return -1;
    }
    static char buffer[1 << 20];
    s64 position = 0;
    int result = 0;
    for (;;) {
        ssize_t got = read(fd, buffer, sizeof(buffer));
        if (got < 0) {
            perror("read");
            result = -1;
            break;
        }
        if (!got)
            break;
        s64 wrote = ntfs_attr_pwrite(na, position, got, buffer);
        if (wrote != got) {
            fprintf(stderr, "ntfs_attr_pwrite(%s) at %lld: %s\n", name, (long long)position,
                    strerror(errno));
            result = -1;
            break;
        }
        position += got;
    }
    ntfs_attr_close(na);
    if (ntfs_inode_close_in_dir(ni, parent)) {
        fprintf(stderr, "ntfs_inode_close(%s): %s\n", name, strerror(errno));
        result = -1;
    }
    close(fd);
    return result;
}

static int copy_tree(ntfs_volume *vol, ntfs_inode *parent, const char *host_dir)
{
    DIR *dir = opendir(host_dir);
    if (!dir) {
        perror(host_dir);
        return -1;
    }
    struct dirent *entry;
    int result = 0;
    while (!result && (entry = readdir(dir))) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        char path[4096];
        snprintf(path, sizeof(path), "%s/%s", host_dir, entry->d_name);
        struct stat st;
        if (stat(path, &st)) {
            perror(path);
            result = -1;
        } else if (S_ISDIR(st.st_mode)) {
            ntfs_inode *child = create_entry(parent, entry->d_name, S_IFDIR);
            if (!child) {
                result = -1;
                break;
            }
            result = copy_tree(vol, child, path);
            if (ntfs_inode_close_in_dir(child, parent)) {
                fprintf(stderr, "ntfs_inode_close(%s): %s\n", entry->d_name, strerror(errno));
                result = -1;
            }
        } else if (S_ISREG(st.st_mode)) {
            result = copy_file(parent, entry->d_name, path);
        }
    }
    closedir(dir);
    return result;
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: %s IMAGE SOURCE_DIR\n", argv[0]);
        return 2;
    }
    ntfs_volume *vol = ntfs_mount(argv[1], 0);
    if (!vol) {
        perror("ntfs_mount");
        return 1;
    }
    ntfs_inode *root = ntfs_inode_open(vol, FILE_root);
    if (!root) {
        perror("open root");
        ntfs_umount(vol, FALSE);
        return 1;
    }
    int result = copy_tree(vol, root, argv[2]);
    if (ntfs_inode_close(root)) {
        perror("close root");
        result = -1;
    }
    if (ntfs_umount(vol, FALSE)) {
        perror("ntfs_umount");
        result = -1;
    }
    return result ? 1 : 0;
}
