// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "DiskImage.h"
#include "gpt-image.h"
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
	const auto names = volume->listXattr("/hello.txt");
	if (std::string(attr.begin(), attr.end()) != "metadata" ||
			std::find(names.begin(), names.end(), "org.darling.test") == names.end())
		return fail("extended attribute");
	return 0;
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
