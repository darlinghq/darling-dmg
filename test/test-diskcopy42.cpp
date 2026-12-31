// SPDX-License-Identifier: GPL-3.0-or-later

// Apple DiskCopy 4.2 images, built here as laid out in Apple II File Type Note $E0/$0005.

#include "TempPath.h"
#include "DiskImage.h"
#include "exceptions.h"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include <fcntl.h>
#include <unistd.h>
#include <zlib.h>

namespace
{
using Bytes = std::vector<uint8_t>;
constexpr size_t HeaderSize = 84, DataSizeAt = 64, TagSizeAt = 68, ChecksumAt = 72, MagicAt = 82;

void check(bool condition, const std::string& message)
{
	if (!condition)
		throw std::runtime_error(message);
}

void put32(Bytes& image, size_t offset, uint32_t value)
{
	for (int i = 0; i < 4; ++i)
		image[offset + i] = value >> (24 - 8 * i);
}

uint32_t checksum(const Bytes& data)
{
	uint32_t sum = 0;
	for (size_t i = 0; i + 1 < data.size(); i += 2)
	{
		sum += data[i] << 8 | data[i + 1];
		sum = sum >> 1 | sum << 31;
	}
	return sum;
}

Bytes wrap(const Bytes& data, size_t tagSize = 0)
{
	Bytes image(HeaderSize);
	image[0] = 4;
	memcpy(&image[1], "Test", 4);
	put32(image, DataSizeAt, data.size());
	put32(image, TagSizeAt, tagSize);
	put32(image, ChecksumAt, checksum(data));
	image[80] = 1;
	image[81] = 0x22;
	image[MagicAt] = 1;
	image.insert(image.end(), data.begin(), data.end());
	image.insert(image.end(), tagSize, 0x5a);
	return image;
}

class TempImage
{
public:
	explicit TempImage(const Bytes& data)
	{
		const int fd = mkstemp(&m_path[0]);
		check(fd >= 0, "cannot create temporary image");
		const bool written = write(fd, data.data(), data.size()) == ssize_t(data.size());
		close(fd);
		if (!written)
		{
			unlink(m_path.c_str());
			check(false, "cannot write temporary image");
		}
	}
	~TempImage() { unlink(m_path.c_str()); }
	const char* path() const { return m_path.c_str(); }
private:
	std::string m_path = testTempPath("dc42-test-XXXXXX");
};

void expectOpens(const Bytes& file, const std::string& name)
{
	const TempImage temporary(file);
	DiskImage image;
	openDiskImage(temporary.path(), image);
	check(image.volumeName() == "ClassicFixture" && partitionScheme(image).empty(), name + ": volume");
	const auto fork = image.openVolume()->openFile("/Nested/Café");
	std::string content(64, 0);
	content.resize(std::max(fork->read(&content[0], content.size(), 0), 0));
	check(content == "Classic data\n", name + ": file content");

	// The mount helper opens the image again from this descriptor, so it must still be the whole file.
	const int fd = image.duplicateDescriptor();
	check(lseek(fd, 0, SEEK_END) == off_t(file.size()), name + ": descriptor");
	DiskImage again;
	openDiskImage(fd, again);
	close(fd);
	check(again.volumeName() == "ClassicFixture", name + ": reopened by descriptor");
}

template <typename Error>
void expectError(const Bytes& file, const std::string& message, const std::string& name)
{
	const TempImage temporary(file);
	DiskImage image;
	try
	{
		openDiskImage(temporary.path(), image);
	}
	catch (const Error& error)
	{
		check(error.what() == message, name + ": " + error.what());
		return;
	}
	check(false, name + ": opened");
}

void run(const Bytes& hfs)
{
	const size_t tagSize = hfs.size() / 512 * 12;
	const Bytes good = wrap(hfs);
	const Bytes tagged = wrap(hfs, tagSize);
	expectOpens(good, "no tags");
	expectOpens(tagged, "with tags");

	const std::string unsupported = "Unsupported file format";
	const std::string truncated = "Truncated DiskCopy 4.2 image";
	const std::string mismatch = "DiskCopy 4.2 data checksum mismatch";
	const std::string noVolume = "No supported volume in DiskCopy 4.2 image";

	Bytes bad = good;
	bad[MagicAt] = 0;
	expectError<function_not_implemented_error>(bad, unsupported, "magic");
	bad = good;
	bad[0] = 64;
	expectError<function_not_implemented_error>(bad, unsupported, "name length");
	Bytes odd = hfs;
	odd.insert(odd.end(), 2, 0);
	expectError<function_not_implemented_error>(wrap(odd), unsupported, "data size not in sectors");
	expectError<function_not_implemented_error>(wrap(Bytes()), unsupported, "no data");
	expectError<function_not_implemented_error>(wrap(hfs, tagSize + 12), unsupported, "tag size");
	bad = good;
	bad.push_back(0);
	expectError<function_not_implemented_error>(bad, unsupported, "trailing bytes");

	bad = good;
	bad.pop_back();
	expectError<io_error>(bad, truncated, "short data");
	bad = tagged;
	bad.pop_back();
	expectError<io_error>(bad, truncated, "short tags");
	bad = good;
	put32(bad, DataSizeAt, 0xfffffe00);
	expectError<io_error>(bad, truncated, "data size past the file");

	bad = good;
	bad.back() ^= 1;
	expectError<io_error>(bad, mismatch, "damaged data");

	// A damaged MFS header (only its signature) and a disk with no filesystem at all.
	Bytes other(400 * 1024);
	expectError<function_not_implemented_error>(wrap(other), noVolume, "blank disk");
	other[1024] = 0xd2;
	other[1025] = 0xd7;
	expectError<io_error>(wrap(other), "Invalid MFS volume name length", "damaged MFS");
	expectError<function_not_implemented_error>(wrap(Bytes(512)), noVolume, "one sector");

	// Worked by hand: one non-zero word, the last of a sector, is added and then rotated once.
	Bytes vector(512);
	vector[510] = 1;
	vector[511] = 2;
	Bytes known = wrap(vector);
	put32(known, ChecksumAt, 0x00000081);
	expectError<function_not_implemented_error>(known, noVolume, "known checksum");
}
}

int main(int argc, char** argv)
{
	try
	{
		check(argc == 2, "usage: test-diskcopy42 classic-hfs.img.gz");
		gzFile input = gzopen(argv[1], "rb");
		check(input != nullptr, "cannot open the HFS fixture");
		Bytes hfs, chunk(32768);
		int count;
		while ((count = gzread(input, chunk.data(), chunk.size())) > 0)
			hfs.insert(hfs.end(), chunk.begin(), chunk.begin() + count);
		gzclose(input);
		check(count == 0 && !hfs.empty(), "cannot read the HFS fixture");
		run(hfs);
	}
	catch (const std::exception& error)
	{
		std::cerr << "FAIL: " << error.what() << std::endl;
		return 1;
	}
	std::cout << "PASS" << std::endl;
	return 0;
}
