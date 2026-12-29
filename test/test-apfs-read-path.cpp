// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "DiskImage.h"
#include "gpt-image.h"
#include "exceptions.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>

static int fail(const char* operation)
{
	std::fprintf(stderr, "APFS fixture: %s failed\n", operation);
	return 1;
}

static bool isMissing(ReadOnlyVolume& volume, const std::string& path)
{
	try {
		volume.stat(path);
	} catch (const file_not_found_error&) {
		return true;
	}
	return false;
}

static bool hasAttribute(ReadOnlyVolume& volume, const std::string& path, const std::string& name)
{
	try {
		volume.getXattr(path, name);
	} catch (const no_data_error&) {
		return false;
	}
	return true;
}

// The volume keeps what it has looked up; the second and later answers must be the first one's.
static int checkRepeatedLookups(ReadOnlyVolume& volume)
{
	const auto root = volume.stat("/");
	const auto file = volume.stat("/hello.txt");
	const auto link = volume.stat("/link.txt");
	for (int i = 0; i < 3; i++) {
		if (volume.stat("/").st_ino != root.st_ino || volume.stat("").st_ino != root.st_ino ||
				!S_ISDIR(volume.stat("/").st_mode))
			return fail("repeated look-up of the root");
		const auto again = volume.stat(i == 1 ? "//hello.txt" : "/hello.txt");
		if (again.st_ino != file.st_ino || again.st_size != file.st_size || again.st_mode != file.st_mode ||
				again.st_mtime != file.st_mtime || file.st_ino == root.st_ino)
			return fail("repeated look-up of a file");
		if (volume.stat("/link.txt").st_ino != link.st_ino || link.st_ino == file.st_ino)
			return fail("repeated look-up of a link");
		if (!isMissing(volume, "/missing") || !isMissing(volume, "/missing/hello.txt") ||
				!isMissing(volume, "/hello.txt/hello.txt") || !isMissing(volume, "/hello"))
			return fail("repeated look-up of a missing file");
		if (!hasAttribute(volume, "/hello.txt", "org.darling.test") ||
				hasAttribute(volume, "/hello.txt", "org.darling.missing") ||
				hasAttribute(volume, "/link.txt", "org.darling.test") ||
				hasAttribute(volume, "/link.txt", "com.apple.fs.symlink"))
			return fail("repeated look-up of an extended attribute");
	}
	return 0;
}

static int checkVolume(const DiskImage& image)
{
	const auto volume = image.openVolume();
	if (image.volumeName() != "DarlingFixture" || std::strcmp(volume->filesystemKind(), "apfs") ||
			volume->blockSize() != 4096)
		return fail("volume metadata");

	const auto listing = volume->listDirectory("/");
	if (listing.count("hello.txt") != 1 || listing.count("link.txt") != 1 ||
			!S_ISREG(volume->stat("/hello.txt").st_mode) || !S_ISLNK(volume->stat("/link.txt").st_mode))
		return fail("directory and file metadata");

	const auto names = volume->listNames("/");
	if (names.size() != listing.size())
		return fail("names of a listing");
	for (const auto& entry : names) {
		const auto full = listing.find(entry.first);
		if (full == listing.end() || entry.second.st_ino != full->second.st_ino ||
				(entry.second.st_mode & S_IFMT) != (full->second.st_mode & S_IFMT))
			return fail("inode numbers and types of a listing");
	}

	const auto file = volume->openFile("/hello.txt");
	constexpr char expected[] = "Darling APFS fixture\n";
	char contents[64] = {}, end[4] = {};
	if (file->read(contents, sizeof(contents), 0) != sizeof(expected) - 1 ||
			std::strcmp(contents, expected) ||
			file->read(end, sizeof(end), sizeof(expected) - 3) != 2 || std::strcmp(end, "e\n"))
		return fail("file reads");

	const auto link = volume->openFile("/link.txt");
	char target[32] = {};
	if (link->read(target, sizeof(target), 0) != 9 || std::strcmp(target, "hello.txt"))
		return fail("symlink");

	const auto attr = volume->getXattr("/hello.txt", "org.darling.test");
	const auto attributes = volume->listXattr("/hello.txt");
	if (std::string(attr.begin(), attr.end()) != "metadata" ||
			std::find(attributes.begin(), attributes.end(), "org.darling.test") == attributes.end())
		return fail("extended attribute");

	// A missing attribute is an answer here, not an exception
	std::vector<uint8_t> found;
	if (!volume->findXattr("/hello.txt", "org.darling.test", found) || found != attr)
		return fail("finding an extended attribute");
	if (volume->findXattr("/hello.txt", "org.darling.missing", found))
		return fail("finding a missing extended attribute");
	return checkRepeatedLookups(*volume);
}

// The fixture's APFS container in a raw GPT image
static int checkRawGPT(const DiskImage& udif)
{
	const auto& parts = udif.partitions->partitions();
	size_t index = 0;
	while (index < parts.size() && parts[index].type != "Apple_APFS")
		index++;
	if (index == parts.size())
		return fail("fixture APFS partition");

	const auto partition = udif.partitions->readerForPartition(index);
	std::vector<uint8_t> container(partition->length());
	if (partition->read(container.data(), int32_t(container.size()), 0) != int32_t(container.size()))
		return fail("reading the container");

	const std::vector<uint8_t> raw = makeAPFSGPTImage(container);
	const char* dir = std::getenv("TMPDIR");
	std::string path = std::string(dir ? dir : "/tmp") + "/apfs-gpt-test-XXXXXX";
	const int fd = mkstemp(&path[0]);
	if (fd < 0)
		return fail("creating the raw image");
	// unlinked at once: nothing stays behind however the test ends
	unlink(path.c_str());
	if (write(fd, raw.data(), raw.size()) != ssize_t(raw.size()))
		return fail("writing the raw image");

	DiskImage image;
	openDiskImage(fd, image);
	close(fd);
	return checkVolume(image);
}

int main(int argc, char** argv)
{
	if (argc != 2)
		return fail("fixture path");

	// This fixture was created as a local APFS volume and converted to ULFO by hdiutil.
	DiskImage image;
	openDiskImage(argv[1], image);
	const int failed = checkVolume(image);
	return failed ? failed : checkRawGPT(image);
}
