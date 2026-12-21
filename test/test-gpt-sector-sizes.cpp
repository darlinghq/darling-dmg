// SPDX-License-Identifier: GPL-3.0-or-later
//
// GPT disks with 512 and 4096 byte sectors (layout: UEFI specification, "GUID Partition Table Disk Layout"),
// and an Apple partition map with 4096 byte blocks. The images are generated here around an HFS volume given
// as a gzipped fixture.

#include "DiskImage.h"
#include "apm.h"
#include "be.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#include <unistd.h>
#include <zlib.h>

using Bytes = std::vector<uint8_t>;

static int failures = 0;

static Bytes loadFixture(const char* path)
{
	std::unique_ptr<gzFile_s, decltype(&gzclose)> input(gzopen(path, "rb"), gzclose);
	if (!input)
		throw std::runtime_error("cannot open the HFS fixture");
	Bytes data, chunk(32768);
	int count;
	while ((count = gzread(input.get(), chunk.data(), chunk.size())) > 0)
		data.insert(data.end(), chunk.begin(), chunk.begin() + count);
	if (count != 0 || data.empty())
		throw std::runtime_error("cannot decompress the HFS fixture");
	return data;
}

static void put(Bytes& image, size_t offset, uint64_t value, int size)
{
	for (int i = 0; i < size; i++)
		image[offset + i] = uint8_t(value >> (8 * i)); // GPT and MBR fields are little-endian
}

// Protective MBR, header at LBA 1, 128 entries from LBA 2, the volume in the only partition
static Bytes gptImage(const Bytes& volume, size_t sector)
{
	const size_t firstLBA = 2 + (128 * 128 + sector - 1) / sector;
	const size_t sectors = (volume.size() + sector - 1) / sector;
	Bytes image((firstLBA + sectors) * sector, 0);

	image[446 + 4] = 0xee;
	put(image, 446 + 8, 1, 4);
	image[510] = 0x55;
	image[511] = 0xaa;

	// 48465300-0000-11AA-AA11-00306543ECAC, Apple HFS+
	static const uint8_t hfsType[16] = { 0x00, 0x53, 0x46, 0x48, 0x00, 0x00, 0xaa, 0x11,
		0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac };
	const size_t entry = 2 * sector;
	memcpy(&image[entry], hfsType, sizeof(hfsType));
	put(image, entry + 32, firstLBA, 8);
	put(image, entry + 40, firstLBA + sectors - 1, 8);

	const size_t header = sector;
	memcpy(&image[header], "EFI PART", 8);
	put(image, header + 8, 0x00010000, 4);
	put(image, header + 12, 92, 4);
	put(image, header + 24, 1, 8);
	put(image, header + 72, 2, 8);
	put(image, header + 80, 128, 4);
	put(image, header + 84, 128, 4);
	put(image, header + 88, crc32(0, &image[entry], 128 * 128), 4);
	put(image, header + 16, crc32(0, &image[header], 92), 4);

	memcpy(&image[firstLBA * sector], volume.data(), volume.size());
	return image;
}

// Gives the header of a 4096 byte sector image another size, with a checksum over that size where the image
// holds that many bytes, so that only the size is wrong
static void setHeaderSize(Bytes& image, uint32_t size)
{
	const size_t header = 4096;
	put(image, header + 12, size, 4);
	put(image, header + 16, 0, 4);
	if (size <= image.size() - header)
		put(image, header + 16, crc32(0, &image[header], size), 4);
}

// Block0, a map with one entry at block 1, the volume from block 2
static Bytes apmImage(const Bytes& volume, size_t block)
{
	const size_t blocks = (volume.size() + block - 1) / block;
	Bytes image((2 + blocks) * block, 0);

	Block0 block0 = {};
	block0.sbSig = htobe16(BLOCK0_SIGNATURE);
	block0.sbBlkSize = htobe16(block);
	memcpy(&image[0], &block0, sizeof(block0));

	DPME entry = {};
	entry.dpme_signature = htobe16(DPME_SIGNATURE);
	entry.dpme_map_entries = htobe32(1);
	entry.dpme_pblock_start = htobe32(2);
	entry.dpme_pblocks = htobe32(blocks);
	strcpy(entry.dpme_type, "Apple_HFS");
	memcpy(&image[block], &entry, sizeof(entry));

	memcpy(&image[2 * block], volume.data(), volume.size());
	return image;
}

// Empty if the image opens with a volume in the given scheme, else why not
static std::string open(const Bytes& data, const std::string& scheme)
{
	const char* dir = getenv("TMPDIR");
	std::string path = std::string(dir ? dir : "/tmp") + "/dmg-sector-test-XXXXXX";
	const int fd = mkstemp(&path[0]);
	if (fd < 0)
		return "cannot create the image file";
	const bool written = write(fd, data.data(), data.size()) == ssize_t(data.size());
	close(fd);

	std::string result = written ? "" : "cannot write the image file";
	if (written)
	{
		try
		{
			DiskImage image;
			openDiskImage(path.c_str(), image);
			if (partitionScheme(image) != scheme)
				result = "partition scheme is \"" + partitionScheme(image) + "\"";
			else if (image.volumeName().empty())
				result = "the volume has no name";
		}
		catch (const std::exception& e)
		{
			result = e.what();
		}
	}
	unlink(path.c_str());
	return result;
}

static void expect(const char* what, const std::string& error, bool opens)
{
	const bool ok = error.empty() == opens;
	fprintf(stderr, "%s %s%s%s\n", ok ? "ok  " : "FAIL", what, error.empty() ? "" : ": ", error.c_str());
	if (!ok)
		failures++;
}

int main(int argc, char** argv)
{
	if (argc != 2)
	{
		fprintf(stderr, "usage: %s <hfs volume image.gz>\n", argv[0]);
		return 2;
	}
	const Bytes volume = loadFixture(argv[1]);
	const std::string gpt = "GUID_partition_scheme";

	expect("GPT, 512 byte sectors", open(gptImage(volume, 512), gpt), true);
	expect("GPT, 4096 byte sectors", open(gptImage(volume, 4096), gpt), true);
	expect("APM, 4096 byte blocks", open(apmImage(volume, 4096), "Apple_partition_scheme"), true);

	// A 512 byte disk whose header checksum is wrong still opens, as before sector sizes were detected
	Bytes damaged = gptImage(volume, 512);
	damaged[512 + 16] ^= 1;
	expect("GPT, 512 byte sectors, wrong header checksum", open(damaged, gpt), true);

	// 4096 is only chosen for a header that checks out
	damaged = gptImage(volume, 4096);
	damaged[4096 + 16] ^= 1;
	expect("GPT, 4096 byte sectors, wrong header checksum", open(damaged, gpt), false);
	// Without the upper bound, 4097 reads past the sector buffer (ASan needs an instrumented zlib to report it)
	// and 0xffffffff faults
	for (uint32_t headerSize : { 0u, 91u, 4097u, 0xffffffffu })
	{
		damaged = gptImage(volume, 4096);
		setHeaderSize(damaged, headerSize);
		expect("GPT, 4096 byte sectors, bad header size", open(damaged, gpt), false);
	}

	return failures ? 1 : 0;
}
