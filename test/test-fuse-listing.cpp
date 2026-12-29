// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

// test-fuse-listing <mount point>: a listing is the same whether it is read at once, in small pieces, from the middle or
// again, and everything in it can be looked at.

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

#define CHECK(condition) \
	do { if (!(condition)) { printf("%d: %s (%s)\n", __LINE__, #condition, path.c_str()); exit(1); } } while (0)

struct Entry
{
	std::string name;
	uint64_t ino;
	int64_t next;
	unsigned char type;
	bool operator==(const Entry& other) const { return name == other.name && ino == other.ino && type == other.type; }
};

static std::vector<Entry> list(const std::string& path, int fd, size_t size)
{
	std::vector<Entry> entries;
	alignas(8) char buffer[65536];
	long n;
	while ((n = syscall(SYS_getdents64, fd, buffer, size)) > 0)
	{
		for (long at = 0; at < n;)
		{
			const auto* entry = reinterpret_cast<const struct dirent64*>(buffer + at);
			entries.push_back({entry->d_name, entry->d_ino, entry->d_off, entry->d_type});
			at += entry->d_reclen;
		}
	}
	CHECK(n == 0);
	return entries;
}

static size_t check(const std::string& path)
{
	const int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY);
	CHECK(fd >= 0);
	const std::vector<Entry> entries = list(path, fd, 65536);
	CHECK(lseek(fd, 0, SEEK_SET) == 0);
	CHECK(list(path, fd, 512) == entries);
	size_t count = 0;
	for (size_t i = 0; i < entries.size(); i++)
	{
		if (i % 7 == 0)
		{
			CHECK(lseek(fd, entries[i].next, SEEK_SET) == entries[i].next);
			CHECK(list(path, fd, 512) == std::vector<Entry>(entries.begin() + i + 1, entries.end()));
		}
		if (entries[i].name == "." || entries[i].name == "..")
			continue;
		count++;
		const std::string child = path + "/" + entries[i].name;
		struct stat st;
		CHECK(lstat(child.c_str(), &st) == 0);
		CHECK(st.st_ino == entries[i].ino && IFTODT(st.st_mode) == entries[i].type);
		if (S_ISLNK(st.st_mode))
		{
			char target[4096];
			CHECK(readlink(child.c_str(), target, sizeof(target)) > 0);
		}
		else if (S_ISREG(st.st_mode))
		{
			const int file = open(child.c_str(), O_RDONLY);
			CHECK(file >= 0);
			static char data[65536];
			off_t size = 0;
			ssize_t n;
			while ((n = read(file, data, sizeof(data))) > 0)
				size += n;
			CHECK(n == 0 && size == st.st_size);
			CHECK(open(child.c_str(), O_RDONLY | O_DIRECTORY) == -1 && errno == ENOTDIR);
			close(file);
		}
		else if (S_ISDIR(st.st_mode))
			count += check(child);
	}
	const std::string missing = path + "/no such file";
	struct stat st;
	CHECK(lstat(missing.c_str(), &st) == -1 && errno == ENOENT);
	CHECK(opendir(missing.c_str()) == nullptr && errno == ENOENT);
	close(fd);
	return count;
}

int main(int, char** argv)
{
	const size_t count = check(argv[1]);
	printf("%zu files\n", count);
	return count > 0 ? 0 : 1;
}
