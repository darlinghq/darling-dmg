// SPDX-License-Identifier: GPL-3.0-or-later
// LZMA runs (hdiutil's ULMO format): streams of the .xz format (darlinghq/darling#5621).

#include "DiskImage.h"
#include "DMGDecompressor.h"
#include "dmg.h"
#include "MemoryReader.h"
#include "exceptions.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <lzma.h>
#include <memory>
#include <string>
#include <vector>

namespace
{
using Bytes = std::vector<uint8_t>;
int failures;

void check(bool condition, const std::string& what)
{
	if (!condition)
	{
		fprintf(stderr, "FAIL: %s\n", what.c_str());
		failures++;
	}
}

// Bytes which do not compress, so that the stream is longer than the decompressor's input buffer
Bytes noise(size_t size)
{
	Bytes bytes(size);
	uint32_t state = 5621;
	for (uint8_t& byte : bytes)
	{
		state = state * 1664525 + 1013904223;
		byte = state >> 24;
	}
	return bytes;
}

Bytes compress(const Bytes& in)
{
	Bytes out(lzma_stream_buffer_bound(in.size()));
	size_t size = 0;
	check(lzma_easy_buffer_encode(6, LZMA_CHECK_CRC32, nullptr, in.data(), in.size(), out.data(), &size,
		out.size()) == LZMA_OK, "compress");
	out.resize(size);
	return out;
}

int32_t decompress(const Bytes& run, Bytes& out, int64_t offset)
{
	const auto reader = std::make_shared<MemoryReader>(run.data(), run.size());
	const std::unique_ptr<DMGDecompressor> decompressor(DMGDecompressor::create(RunType::LZMA, reader));
	return decompressor->decompress(out.data(), out.size(), offset);
}

void ranges()
{
	const Bytes data = noise(1024 * 1024);
	const Bytes run = compress(data);
	const struct { int64_t offset; size_t count; } reads[] = {
		{0, data.size()}, {0, 512}, {1, 4096}, {4096, 4096}, {4097, 100000}, {int64_t(data.size()) - 512, 512},
	};
	for (const auto& read : reads)
	{
		Bytes out(read.count);
		check(decompress(run, out, read.offset) == int32_t(read.count) &&
			std::equal(out.begin(), out.end(), data.begin() + read.offset),
			"read " + std::to_string(read.count) + " at " + std::to_string(read.offset));
	}

	Bytes past(1024);
	check(decompress(run, past, data.size() - 512) == 512, "read past the end of the stream");
	check(decompress(run, past, data.size() + 512) == 0, "read behind the end of the stream");
}

void damaged(const Bytes& run, const std::string& what)
{
	Bytes out(100000);
	try
	{
		decompress(run, out, 0);
		check(false, "no error for " + what);
	}
	catch (const io_error&)
	{
	}
}

void damagedRuns()
{
	const Bytes run = compress(noise(100000));
	damaged(Bytes(run.begin(), run.begin() + run.size() / 2), "a run which ends early");
	damaged(noise(1000), "a run which is not a stream");
	Bytes header = run;
	header[2] ^= 1;
	damaged(header, "a damaged header");
	// Noise is stored as it is, so that only the checksum tells
	Bytes payload = run;
	payload[payload.size() / 2] ^= 1;
	damaged(payload, "damaged data");
}

Bytes contents(ReadOnlyVolume& volume, const std::string& path)
{
	const auto file = volume.openFile(path);
	Bytes bytes(file->length());
	check(file->read(bytes.data(), bytes.size(), 0) == int32_t(bytes.size()), "read " + path);
	return bytes;
}

// Made on macOS 26: hdiutil create -srcfolder src -volname LZMA -fs HFS+ -format ULMO -size 3m
void image(const char* path)
{
	DiskImage image;
	openDiskImage(path, image);
	const auto volume = image.openVolume();
	check(image.volumeName() == "LZMA", "volume name " + image.volumeName());

	std::string numbers;
	for (int i = 0; i < 40000; i++)
		numbers += "line " + std::to_string(i) + " of the text file\n";
	check(contents(*volume, "/numbers.txt") == Bytes(numbers.begin(), numbers.end()), "content of numbers.txt");
	const std::string hello = "hello\n";
	check(contents(*volume, "/folder/hello.txt") == Bytes(hello.begin(), hello.end()), "content of hello.txt");
	check(contents(*volume, "/random.bin").size() == 5000, "size of random.bin");
}
}

int main(int argc, char** argv)
{
	if (argc != 2)
		return 2;
	try
	{
		ranges();
		damagedRuns();
		image(argv[1]);
	}
	catch (const std::exception& error)
	{
		check(false, error.what());
	}
	return failures ? 1 : 0;
}
