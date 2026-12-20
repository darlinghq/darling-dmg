// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

// The argument is the mounted test/fixtures/apfs-lzfse.dmg.
//
// The inode number of a file on a mounted volume is the file's identifier on that volume. It is the same in the
// directory listing and in stat(), whichever order the files were looked up in, and it differs from file to file.
int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;

    // Look the files up before the directory is listed, in an order unrelated to their position in the volume.
    const char *names[] = {"link.txt", "hello.txt"};
    unsigned long long first[2] = {0, 0};
    for (int i = 0; i < 2; ++i) {
        char path[PATH_MAX];
        struct stat st;
        snprintf(path, sizeof path, "%s/%s", argv[1], names[i]);
        if (lstat(path, &st) != 0)
            return 3;
        first[i] = st.st_ino;
    }

    DIR *directory = opendir(argv[1]);
    if (!directory)
        return 4;

    int mismatches = 0;
    int entries = 0;
    unsigned long long listed[2] = {0, 0};
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        char path[PATH_MAX];
        struct stat st;
        // The parent of the mount point is outside the volume.
        if (strcmp(entry->d_name, "..") == 0)
            continue;
        snprintf(path, sizeof path, "%s/%s", argv[1], entry->d_name);
        if (lstat(path, &st) != 0)
            continue;
        ++entries;
        if (entry->d_ino != st.st_ino) {
            printf("%s: readdir inode %llu, stat inode %llu\n", entry->d_name,
                   (unsigned long long)entry->d_ino, (unsigned long long)st.st_ino);
            ++mismatches;
        }
        for (int i = 0; i < 2; ++i)
            if (strcmp(entry->d_name, names[i]) == 0)
                listed[i] = entry->d_ino;
    }
    closedir(directory);

    printf("entries=%d mismatches=%d link=%llu/%llu hello=%llu/%llu\n", entries, mismatches,
           first[0], listed[0], first[1], listed[1]);
    return entries >= 3 && mismatches == 0 && first[0] == listed[0] && first[1] == listed[1] &&
           first[0] != first[1] ? 0 : 1;
}
