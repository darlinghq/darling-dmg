// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

// test-fuse-failures <mount point of test-fuse-old-kernel>: an exception is the answer to one request, and the file system
// goes on.

#include <cerrno>
#include <cstdio>
#include <string>
#include <sys/stat.h>

int main(int, char** argv)
{
	const std::string root = argv[1];
	const struct
	{
		const char* name;
		int error;
	} expected[] = {{"/bad_alloc", ENOMEM}, {"/unknown exception", EIO}, {"/missing", ENOENT}, {"/.", 0}};
	int failed = 0;
	for (const auto& e : expected)
	{
		struct stat st;
		const int error = lstat((root + e.name).c_str(), &st) == 0 ? 0 : errno;
		if (error != e.error)
		{
			printf("%s: errno %d instead of %d\n", e.name, error, e.error);
			failed = 1;
		}
	}
	return failed;
}
