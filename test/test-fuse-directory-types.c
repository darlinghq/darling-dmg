// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include <dirent.h>
#include <stdio.h>
#include <string.h>

// The argument is the mounted test/fixtures/apfs-lzfse.dmg.
int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    DIR *directory = opendir(argv[1]);
    if (!directory)
        return 3;

    struct dirent *entry;
    int typeDirectory = -1;
    int typeFile = -1;
    int typeLink = -1;
    while ((entry = readdir(directory)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0)
            typeDirectory = entry->d_type;
        else if (strcmp(entry->d_name, "hello.txt") == 0)
            typeFile = entry->d_type;
        else if (strcmp(entry->d_name, "link.txt") == 0)
            typeLink = entry->d_type;
    }
    closedir(directory);
    printf("directory=%d file=%d symlink=%d\n", typeDirectory, typeFile, typeLink);
    return typeDirectory == DT_DIR && typeFile == DT_REG && typeLink == DT_LNK ? 0 : 1;
}
