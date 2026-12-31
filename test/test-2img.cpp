// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

// 2IMG fixtures follow Apple II File Type Note $E0/$0130.

#include "TempPath.h"
#include "DiskImage.h"
#include "MacBinary.h"
#include "MemoryReader.h"
#include "TwoIMGReader.h"
#include "exceptions.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>
#include <zlib.h>

namespace
{
using Bytes = std::vector<uint8_t>;

void check(bool condition, const std::string& message)
{
	if (!condition)
		throw std::runtime_error(message);
}

void put16(Bytes& bytes, size_t offset, uint16_t value)
{
	bytes.at(offset) = value;
	bytes.at(offset + 1) = value >> 8;
}

void put32(Bytes& bytes, size_t offset, uint32_t value)
{
	put16(bytes, offset, value);
	put16(bytes, offset + 2, value >> 16);
}

Bytes wrap2IMG(const Bytes& disk, uint32_t format = 1, uint16_t version = 1,
	uint16_t headerLength = 64, bool comment = false)
{
	Bytes output(headerLength + disk.size() + (comment ? 7 : 0));
	std::copy_n(reinterpret_cast<const uint8_t*>("2IMGTEST"), 8, output.begin());
	put16(output, 8, headerLength);
	put16(output, 10, version);
	put32(output, 12, format);
	put32(output, 20, disk.size() / 512);
	put32(output, 24, headerLength);
	put32(output, 28, disk.size());
	if (comment)
	{
		put32(output, 32, headerLength + disk.size());
		put32(output, 36, 7);
		std::copy_n(reinterpret_cast<const uint8_t*>("comment"), 7,
			output.begin() + headerLength + disk.size());
	}
	std::copy(disk.begin(), disk.end(), output.begin() + headerLength);
	return output;
}

Bytes readAll(const std::shared_ptr<Reader>& reader)
{
	Bytes output(reader->length());
	if (!output.empty())
		check(reader->read(output.data(), output.size(), 0) == int32_t(output.size()), "short 2IMG read");
	return output;
}

template<typename Error>
void rejects(const Bytes& bytes, const std::string& description)
{
	try
	{
		open2IMG(std::make_shared<MemoryReader>(bytes));
	}
	catch (const Error&)
	{
		return;
	}
	throw std::runtime_error(description);
}

class TempImage
{
public:
	explicit TempImage(const Bytes& data)
	{
		const int descriptor = mkstemp(&m_path[0]);
		check(descriptor >= 0, "cannot create temporary 2IMG file");
		size_t done = 0;
		while (done < data.size())
		{
			const ssize_t count = write(descriptor, data.data() + done, data.size() - done);
			if (count < 0 && errno == EINTR)
				continue;
			if (count <= 0)
				break;
			done += count;
		}
		close(descriptor);
		check(done == data.size(), "cannot write temporary 2IMG file");
	}
	~TempImage() { unlink(m_path.c_str()); }
	const char* path() const { return m_path.c_str(); }
private:
	std::string m_path = testTempPath("darling-2img-XXXXXX");
};

Bytes macBinary(const Bytes& data)
{
	Bytes output(128 + (data.size() + 127) / 128 * 128);
	MacBinaryHeader header{};
	header.filename_len = 7;
	std::memcpy(header.filename, "Disk.2mg", 7);
	header.data_len = htobe32(data.size());
	header.signature = htobe32(0x6d42494e);
	header.version_write = 130;
	header.version_read = 129;
	std::memcpy(output.data(), &header, sizeof(header));
	std::copy(data.begin(), data.end(), output.begin() + 128);
	return output;
}

Bytes loadGzip(const char* path)
{
	gzFile input = gzopen(path, "rb");
	check(input != nullptr, "cannot open HFS fixture");
	Bytes output, chunk(32768);
	int count;
	while ((count = gzread(input, chunk.data(), chunk.size())) > 0)
		output.insert(output.end(), chunk.begin(), chunk.begin() + count);
	gzclose(input);
	check(count == 0 && !output.empty() && output.size() % 512 == 0, "cannot read HFS fixture");
	return output;
}

Bytes dosOrder(const Bytes& blockOrder)
{
	check(blockOrder.size() == 280 * 512, "DOS-order test disk size");
	Bytes output(blockOrder.size());
	static const uint8_t sectors[16] = { 0, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 15 };
	for (size_t block = 0; block < 280; ++block)
	{
		const size_t track = block / 8;
		const size_t inTrack = block % 8;
		for (size_t half = 0; half < 2; ++half)
			std::copy_n(blockOrder.begin() + block * 512 + half * 256, 256,
				output.begin() + (track * 16 + sectors[inTrack * 2 + half]) * 256);
	}
	return output;
}

Bytes minimalProDOS()
{
	Bytes disk(280 * 512);
	const size_t header = 2 * 512 + 4;
	disk[header] = 0xf4;
	std::copy_n(reinterpret_cast<const uint8_t*>("TEST"), 4, disk.begin() + header + 1);
	disk[header + 30] = 0xe3;
	disk[header + 31] = 39;
	disk[header + 32] = 13;
	put16(disk, header + 33, 1);
	put16(disk, header + 35, 6);
	put16(disk, header + 37, 280);
	const size_t file = header + 39;
	disk[file] = 0x14;
	std::copy_n(reinterpret_cast<const uint8_t*>("FILE"), 4, disk.begin() + file + 1);
	disk[file + 16] = 6;
	put16(disk, file + 17, 5);
	put16(disk, file + 19, 1);
	put32(disk, file + 21, 4);
	disk[file + 30] = 0xe3;
	put16(disk, file + 37, 2);
	std::copy_n(reinterpret_cast<const uint8_t*>("data"), 4, disk.begin() + 5 * 512);
	return disk;
}

void verifyFormats()
{
	Bytes blockOrder(280 * 512);
	for (size_t block = 0; block < 280; ++block)
	{
		std::fill_n(blockOrder.begin() + block * 512, 256, uint8_t(block * 2));
		std::fill_n(blockOrder.begin() + block * 512 + 256, 256, uint8_t(block * 2 + 1));
	}
	check(readAll(open2IMG(std::make_shared<MemoryReader>(wrap2IMG(blockOrder)))) == blockOrder,
		"ProDOS-order 2IMG data");
	check(readAll(open2IMG(std::make_shared<MemoryReader>(wrap2IMG(blockOrder, 1, 0, 80, true)))) == blockOrder,
		"version zero, extended header, and trailing comment");

	check(readAll(open2IMG(std::make_shared<MemoryReader>(wrap2IMG(dosOrder(blockOrder), 0)))) == blockOrder,
		"DOS-order sector interleave");
	TempImage dosFile(wrap2IMG(dosOrder(minimalProDOS()), 0));
	DiskImage opened;
	openDiskImage(dosFile.path(), opened);
	check(opened.volumeName() == "TEST" && readAll(opened.openVolume()->openFile("/FILE")) ==
		Bytes({'d', 'a', 't', 'a'}), "ProDOS volume in DOS-order 2IMG");

	auto zeroLength = wrap2IMG(blockOrder);
	put32(zeroLength, 28, 0);
	check(readAll(open2IMG(std::make_shared<MemoryReader>(zeroLength))) == blockOrder,
		"zero data length derived from block count");

	// the 2IMG description wants a zero block count in an image that is not in ProDOS order
	auto noBlockCount = wrap2IMG(dosOrder(blockOrder), 0);
	put32(noBlockCount, 20, 0);
	check(readAll(open2IMG(std::make_shared<MemoryReader>(noBlockCount))) == blockOrder,
		"DOS-order image without a block count");
	auto lengthOnly = wrap2IMG(blockOrder);
	put32(lengthOnly, 20, 0);
	check(readAll(open2IMG(std::make_shared<MemoryReader>(lengthOnly))) == blockOrder,
		"ProDOS-order image with only a data length");
	auto damagedComment = wrap2IMG(blockOrder);
	put32(damagedComment, 32, damagedComment.size());
	put32(damagedComment, 36, 100);
	check(readAll(open2IMG(std::make_shared<MemoryReader>(damagedComment))) == blockOrder,
		"disk readable despite a comment outside the file");
}

void verifyErrors()
{
	Bytes disk(280 * 512);
	const Bytes good = wrap2IMG(disk);
	rejects<io_error>(Bytes(good.begin(), good.begin() + 32), "truncated header accepted");
	auto bad = good;
	put16(bad, 8, 47);
	rejects<io_error>(bad, "short declared header accepted");
	bad = good;
	put16(bad, 8, 80);
	rejects<io_error>(bad, "truncated extended header accepted");
	bad = good;
	put16(bad, 10, 2);
	rejects<function_not_implemented_error>(bad, "later version accepted");
	bad = good;
	put32(bad, 12, 2);
	rejects<function_not_implemented_error>(bad, "nibble image accepted");
	bad = good;
	put32(bad, 12, 3);
	rejects<function_not_implemented_error>(bad, "unknown format accepted");
	bad = good;
	put32(bad, 20, 0);
	put32(bad, 28, 0);
	rejects<io_error>(bad, "image without a size accepted");
	bad = good;
	put32(bad, 28, disk.size() - 512);
	rejects<io_error>(bad, "contradictory size accepted");
	bad = good;
	put32(bad, 24, 32);
	rejects<io_error>(bad, "overlapping data accepted");
	bad = good;
	put32(bad, 24, bad.size() + 1);
	rejects<io_error>(bad, "outside data offset accepted");
	bad = good;
	bad.pop_back();
	rejects<io_error>(bad, "truncated data accepted");
	bad = wrap2IMG(Bytes(279 * 512), 0);
	rejects<io_error>(bad, "non-140 KB DOS image accepted");
}

void verifyHFS(const Bytes& hfs)
{
	const Bytes imageBytes = wrap2IMG(hfs, 1, 1, 64, true);
	for (const Bytes& container : {imageBytes, macBinary(imageBytes)})
	{
		TempImage file(container);
		DiskImage image;
		openDiskImage(file.path(), image);
		check(image.volumeName() == "ClassicFixture", "HFS volume inside 2IMG");
		const auto reader = image.openVolume()->openFile("/Nested/Caf\xc3\xa9");
		check(std::string(reinterpret_cast<const char*>(readAll(reader).data()), reader->length()) ==
			"Classic data\n", "HFS file inside 2IMG");
	}
}
}

int main(int argc, char** argv)
{
	try
	{
		check(argc == 2, "usage: test-2img classic-hfs.img.gz");
		verifyFormats();
		verifyErrors();
		verifyHFS(loadGzip(argv[1]));
	}
	catch (const std::exception& error)
	{
		std::cerr << "FAIL: " << error.what() << std::endl;
		return 1;
	}
	std::cout << "PASS" << std::endl;
	return 0;
}
