// SPDX-License-Identifier: GPL-3.0-or-later

// Under Darling the FUSE operations fill the host libfuse's structs through the layouts in stat_xlate.h.
// Compares them with the host's own <sys/stat.h> and <sys/statvfs.h>.

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <sys/stat.h>
#include <sys/statvfs.h>

// The header translates from a Darwin struct stat, which names the time fields differently
#define st_atimespec st_atim
#define st_mtimespec st_mtim
#define st_ctimespec st_ctim
#include "../src/stat_xlate.h"

static int failed = 0;

static void check(const char* what, long long got, long long want)
{
	if (got != want)
	{
		std::cerr << "FAIL: " << what << " is " << got << ", expected " << want << std::endl;
		failed = 1;
	}
}

#define SAME_PLACE(type, field, hostField) \
	check(#type "." #field " offset", offsetof(type, field), offsetof(struct stat, hostField)); \
	check(#type "." #field " size", sizeof(type::field), sizeof(((struct stat*)nullptr)->hostField))

int main()
{
	check("sizeof(linux_stat)", sizeof(linux_stat), sizeof(struct stat));
	SAME_PLACE(linux_stat, st_dev, st_dev);
	SAME_PLACE(linux_stat, st_ino, st_ino);
	SAME_PLACE(linux_stat, st_nlink, st_nlink);
	SAME_PLACE(linux_stat, st_mode, st_mode);
	SAME_PLACE(linux_stat, st_uid, st_uid);
	SAME_PLACE(linux_stat, st_gid, st_gid);
	SAME_PLACE(linux_stat, st_rdev, st_rdev);
	SAME_PLACE(linux_stat, st_size, st_size);
	SAME_PLACE(linux_stat, st_blksize, st_blksize);
	SAME_PLACE(linux_stat, st_blocks, st_blocks);
	SAME_PLACE(linux_stat, st_atime_sec, st_atim.tv_sec);
	SAME_PLACE(linux_stat, st_atime_nsec, st_atim.tv_nsec);
	SAME_PLACE(linux_stat, st_mtime_sec, st_mtim.tv_sec);
	SAME_PLACE(linux_stat, st_mtime_nsec, st_mtim.tv_nsec);
	SAME_PLACE(linux_stat, st_ctime_sec, st_ctim.tv_sec);
	SAME_PLACE(linux_stat, st_ctime_nsec, st_ctim.tv_nsec);

	struct stat in{};
	in.st_dev = 1;
	in.st_ino = 2;
	in.st_mode = S_IFREG | 0444;
	in.st_nlink = 3;
	in.st_uid = 4;
	in.st_gid = 5;
	in.st_rdev = 6;
	in.st_size = 7;
	in.st_blksize = 8;
	in.st_blocks = 9;
	in.st_atim = {10, 11};
	in.st_mtim = {12, 13};
	in.st_ctim = {14, 15};

	// read back as the host does
	linux_stat out{};
	bsd_stat_to_linux_stat(&in, &out);
	// a copy, not a pointer of the other type: the compiler may assume the two structs do not overlap
	struct stat seen{};
	memcpy(&seen, &out, std::min(sizeof(seen), sizeof(out)));
	check("st_dev", seen.st_dev, 1);
	check("st_ino", seen.st_ino, 2);
	check("st_mode", seen.st_mode, S_IFREG | 0444);
	check("st_nlink", seen.st_nlink, 3);
	check("st_uid", seen.st_uid, 4);
	check("st_gid", seen.st_gid, 5);
	check("st_rdev", seen.st_rdev, 6);
	check("st_size", seen.st_size, 7);
	check("st_blksize", seen.st_blksize, 8);
	check("st_blocks", seen.st_blocks, 9);
	check("st_atim", seen.st_atim.tv_sec * 100 + seen.st_atim.tv_nsec, 1011);
	check("st_mtim", seen.st_mtim.tv_sec * 100 + seen.st_mtim.tv_nsec, 1213);
	check("st_ctim", seen.st_ctim.tv_sec * 100 + seen.st_ctim.tv_nsec, 1415);

	// linux_statvfs is the leading part of the host's struct
#define SAME_STATVFS(field) check("statvfs." #field, offsetof(linux_statvfs, field), offsetof(struct statvfs, field))
	SAME_STATVFS(f_bsize);
	SAME_STATVFS(f_frsize);
	SAME_STATVFS(f_blocks);
	SAME_STATVFS(f_bfree);
	SAME_STATVFS(f_bavail);
	SAME_STATVFS(f_files);
	SAME_STATVFS(f_ffree);
	SAME_STATVFS(f_favail);
	SAME_STATVFS(f_fsid);
	SAME_STATVFS(f_flag);
	SAME_STATVFS(f_namemax);
	check("statvfs fits", sizeof(linux_statvfs) <= sizeof(struct statvfs), true);

	return failed;
}
