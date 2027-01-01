// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

// Fixtures follow ProDOS 8 Technical Reference Manual, Appendix B, GS/OS Technical Note #8 (case bits).

#include "TempPath.h"
#include "DiskImage.h"
#include "MemoryReader.h"
#include "ProDOSVolume.h"
#include "apm.h"
#include "be.h"
#include "exceptions.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace
{
using Bytes = std::vector<uint8_t>;
constexpr uint16_t TotalBlocks = 800;
constexpr size_t BlockSize = 512;
constexpr size_t EntryLength = 39;
const std::string FinderInfo = "com.apple.FinderInfo";
const std::string ResourceFork = "com.apple.ResourceFork";
const std::string ForkSuffix = "#..namedfork#rsrc";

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

void put24(Bytes& bytes, size_t offset, uint32_t value)
{
	put16(bytes, offset, value);
	bytes.at(offset + 2) = value >> 16;
}

void put32(Bytes& bytes, size_t offset, uint32_t value)
{
	put16(bytes, offset, value);
	put16(bytes, offset + 2, value >> 16);
}

uint16_t date(unsigned year, unsigned month, unsigned day)
{
	const unsigned stored = year >= 2000 ? year - 2000 : year - 1900;
	return stored << 9 | month << 5 | day;
}

uint16_t clock(unsigned hour, unsigned minute)
{
	return hour << 8 | minute;
}

uint16_t caseName(Bytes& image, size_t base, uint8_t storage, const std::string& name)
{
	check(!name.empty() && name.size() <= 15, "test ProDOS name length");
	image[base] = storage << 4 | name.size();
	uint16_t mask = 0x8000;
	for (size_t i = 0; i < name.size(); ++i)
	{
		char c = name[i];
		if (c >= 'a' && c <= 'z')
		{
			mask |= uint16_t(0x4000) >> i;
			c -= 'a' - 'A';
		}
		image[base + 1 + i] = c;
	}
	return mask;
}

size_t entryOffset(uint16_t block, unsigned index)
{
	return size_t(block) * BlockSize + 4 + size_t(index) * EntryLength;
}

void directoryHeader(Bytes& image, uint16_t block, uint8_t type, const std::string& name,
	uint16_t parent = 0, uint16_t next = 0)
{
	put16(image, size_t(block) * BlockSize, 0);
	put16(image, size_t(block) * BlockSize + 2, next);
	const size_t base = entryOffset(block, 0);
	const uint16_t mask = caseName(image, base, type, name);
	put16(image, base + 24, date(2025, 6, 15));
	put16(image, base + 26, clock(12, 34));
	put16(image, base + (type == 0x0f ? 22 : 28), mask);
	if (type == 0x0e)
	{
		image[base + 30] = 0xe3;
		image[base + 31] = EntryLength;
		image[base + 32] = 13;
		put16(image, base + 35, parent);
		image[base + 37] = 1;
		image[base + 38] = EntryLength;
	}
	else
	{
		image[base + 30] = 0xe3;
		image[base + 31] = EntryLength;
		image[base + 32] = 13;
		put16(image, base + 35, 4);
		put16(image, base + 37, TotalBlocks);
	}
}

void fileEntry(Bytes& image, uint16_t directory, unsigned index, uint8_t storage, const std::string& name,
	uint16_t key, uint16_t blocks, uint32_t eof, uint8_t type = 0x06, uint16_t auxiliary = 0x1234,
	uint8_t access = 0xe3, uint16_t header = 2)
{
	const size_t base = entryOffset(directory, index);
	const uint16_t mask = caseName(image, base, storage, name);
	image[base + 16] = type;
	put16(image, base + 17, key);
	put16(image, base + 19, blocks);
	put24(image, base + 21, eof);
	put16(image, base + 24, date(2025, 1, 2));
	put16(image, base + 26, clock(3, 4));
	put16(image, base + 28, mask);
	image[base + 30] = access;
	put16(image, base + 31, auxiliary);
	put16(image, base + 33, date(1999, 12, 31));
	put16(image, base + 35, clock(23, 59));
	put16(image, base + 37, header);
}

void indexPointer(Bytes& image, uint16_t indexBlock, unsigned index, uint16_t value)
{
	image[size_t(indexBlock) * BlockSize + index] = value;
	image[size_t(indexBlock) * BlockSize + 256 + index] = value >> 8;
}

void miniEntry(Bytes& image, uint16_t block, size_t base, uint8_t storage, uint16_t key,
	uint16_t blocks, uint32_t eof)
{
	const size_t offset = size_t(block) * BlockSize + base;
	image[offset] = storage;
	put16(image, offset + 1, key);
	put16(image, offset + 3, blocks);
	put24(image, offset + 5, eof);
}

// ProDOS 8 Technical Note #25: the records follow the data fork's mini entry: size, type, 16 bytes
void finderRecord(Bytes& image, uint16_t block, unsigned position, uint8_t type, const std::string& finder)
{
	const size_t offset = size_t(block) * BlockSize + 8 + position * 18;
	image[offset] = 0x12;
	image[offset + 1] = type;
	std::copy_n(finder.begin(), 16, image.begin() + offset + 2);
}

void markUsed(Bytes& image, const std::set<uint16_t>& used)
{
	std::fill_n(image.begin() + 4 * BlockSize, (TotalBlocks + 7) / 8, 0xff);
	for (uint16_t block : used)
		image[4 * BlockSize + block / 8] &= ~(0x80 >> (block % 8));
}

Bytes makeVolume()
{
	Bytes image(size_t(TotalBlocks) * BlockSize);
	directoryHeader(image, 2, 0x0f, "Test.Volume", 0, 3);
	put16(image, 3 * BlockSize, 2);
	put16(image, 3 * BlockSize + 2, 0);

	fileEntry(image, 2, 1, 1, "Seed.File", 5, 1, 4, 0x04, 0);
	fileEntry(image, 2, 2, 1, "Deleted", 0, 0, 0);
	image[entryOffset(2, 2)] = 0;
	fileEntry(image, 2, 3, 2, "Sparse", 6, 3, 1031);
	fileEntry(image, 2, 4, 3, "Large.Tree", 9, 260, 256 * 512 + 7);
	fileEntry(image, 2, 5, 5, "Large.Rsrc", 270, 132, 0);
	fileEntry(image, 2, 6, 5, "Small.Rsrc", 280, 3, 0);
	fileEntry(image, 2, 7, 0x0d, "Folder", 273, 1, 512, 0x0f, 0);
	fileEntry(image, 2, 8, 4, "Pascal.Area", 277, 2, 600, 0xff, 0);
	for (unsigned i = 9; i < 13; ++i)
		fileEntry(image, 2, i, 1, "Empty" + std::to_string(i), 0, 0, 0);
	for (unsigned i = 0; i < 13; ++i)
		fileEntry(image, 3, i, 1, "More" + std::to_string(i), 0, 0, 0);
	fileEntry(image, 3, 12, 0x0d, "Later", 283, 1, 512, 0x0f, 0);
	directoryHeader(image, 283, 0x0e, "Later", 3);
	fileEntry(image, 283, 1, 1, "Inside", 284, 1, 2, 0x06, 0, 0xe3, 283);
	std::copy_n("in", 2, image.begin() + 284 * BlockSize);
	put16(image, entryOffset(2, 0) + 33, 23);

	std::copy_n("seed", 4, image.begin() + 5 * BlockSize);
	indexPointer(image, 6, 0, 7);
	indexPointer(image, 6, 1, 0);
	indexPointer(image, 6, 2, 8);
	std::fill_n(image.begin() + 7 * BlockSize, BlockSize, 'A');
	std::fill_n(image.begin() + 8 * BlockSize, BlockSize, 'B');

	indexPointer(image, 9, 0, 10);
	indexPointer(image, 9, 1, 268);
	for (unsigned i = 0; i < 256; ++i)
	{
		indexPointer(image, 10, i, 12 + i);
		std::fill_n(image.begin() + (12 + i) * BlockSize, BlockSize, uint8_t(i));
	}
	indexPointer(image, 268, 0, 269);
	std::fill_n(image.begin() + 269 * BlockSize, BlockSize, 0xa5);

	miniEntry(image, 270, 0, 1, 271, 1, 4);
	finderRecord(image, 270, 0, 2, "SECOND-HALF-ONLY");
	miniEntry(image, 270, 256, 2, 300, 130, 65537);
	std::copy_n("data", 4, image.begin() + 271 * BlockSize);
	for (unsigned i = 0; i < 129; ++i)
	{
		indexPointer(image, 300, i, 301 + i);
		std::fill_n(image.begin() + (301 + i) * BlockSize, BlockSize, uint8_t(0x40 + i));
	}
	miniEntry(image, 280, 0, 1, 281, 1, 5);
	finderRecord(image, 280, 0, 1, "FIRST-HALF-INFO!");
	finderRecord(image, 280, 1, 2, "SECOND-HALF-INFO");
	miniEntry(image, 280, 256, 1, 282, 1, 5);
	std::copy_n("small", 5, image.begin() + 281 * BlockSize);
	std::copy_n("fork!", 5, image.begin() + 282 * BlockSize);

	directoryHeader(image, 273, 0x0e, "Folder", 2);
	fileEntry(image, 273, 1, 0x0d, "Nested", 274, 1, 512, 0x0f, 0, 0xe3, 273);
	fileEntry(image, 273, 2, 1, "Child", 275, 1, 5, 0x06, 0, 0xe3, 273);
	std::copy_n("child", 5, image.begin() + 275 * BlockSize);
	directoryHeader(image, 274, 0x0e, "Nested", 273);
	fileEntry(image, 274, 1, 1, "Deep", 276, 1, 4, 0x06, 0, 0xe3, 274);
	std::copy_n("deep", 4, image.begin() + 276 * BlockSize);
	std::fill_n(image.begin() + 277 * BlockSize, BlockSize, 'P');
	std::fill_n(image.begin() + 278 * BlockSize, BlockSize, 'Q');

	std::set<uint16_t> used{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 268, 269, 270, 271,
		273, 274, 275, 276, 277, 278, 280, 281, 282, 283, 284, 300};
	for (uint16_t block = 12; block <= 267; ++block) used.insert(block);
	for (uint16_t block = 301; block <= 429; ++block) used.insert(block);
	markUsed(image, used);
	return image;
}

Bytes readAll(const std::shared_ptr<Reader>& reader)
{
	check(reader->length() <= 2 * 1024 * 1024, "unexpected test fork size");
	Bytes output(reader->length());
	if (!output.empty())
		check(reader->read(output.data(), output.size(), 0) == int32_t(output.size()), "short ProDOS fork read");
	return output;
}

template<typename Error, typename Function>
void expectError(Function function, const std::string& description)
{
	try { function(); }
	catch (const Error&) { return; }
	throw std::runtime_error(description);
}

class TempImage
{
public:
	explicit TempImage(const Bytes& data)
	{
		const int descriptor = mkstemp(&m_path[0]);
		check(descriptor >= 0, "cannot create temporary ProDOS file");
		size_t done = 0;
		while (done < data.size())
		{
			const ssize_t count = write(descriptor, data.data() + done, data.size() - done);
			if (count < 0 && errno == EINTR) continue;
			if (count <= 0) break;
			done += count;
		}
		close(descriptor);
		check(done == data.size(), "cannot write temporary ProDOS file");
	}
	~TempImage() { unlink(m_path.c_str()); }
	const char* path() const { return m_path.c_str(); }
private:
	std::string m_path = testTempPath("prodos-test-XXXXXX");
};

Bytes wrap2IMG(const Bytes& disk)
{
	Bytes output(64 + disk.size());
	std::copy_n(reinterpret_cast<const uint8_t*>("2IMGTEST"), 8, output.begin());
	put16(output, 8, 64);
	put16(output, 10, 1);
	put32(output, 12, 1);
	put32(output, 20, disk.size() / BlockSize);
	put32(output, 24, 64);
	put32(output, 28, disk.size());
	std::copy(disk.begin(), disk.end(), output.begin() + 64);
	return output;
}

uint32_t diskCopyChecksum(const Bytes& bytes)
{
	uint32_t checksum = 0;
	for (size_t i = 0; i < bytes.size(); i += 2)
	{
		checksum += uint32_t(bytes[i]) << 8 | bytes[i + 1];
		checksum = checksum >> 1 | checksum << 31;
	}
	return checksum;
}

Bytes diskCopy(const Bytes& disk)
{
	Bytes output(84 + disk.size());
	output[0] = 6;
	std::copy_n(reinterpret_cast<const uint8_t*>("ProDOS"), 6, output.begin() + 1);
	for (unsigned byte = 0; byte < 4; ++byte)
	{
		output[64 + byte] = disk.size() >> (24 - byte * 8);
		output[72 + byte] = diskCopyChecksum(disk) >> (24 - byte * 8);
	}
	output[82] = 1;
	std::copy(disk.begin(), disk.end(), output.begin() + 84);
	return output;
}

Bytes applePartitionMap(const Bytes& volume)
{
	const uint32_t start = 8;
	Bytes output((start + TotalBlocks) * BlockSize);
	Block0 block0{};
	block0.sbSig = htobe16(BLOCK0_SIGNATURE);
	block0.sbBlkSize = htobe16(BlockSize);
	block0.sbBlkCount = htobe32(start + TotalBlocks);
	std::memcpy(output.data(), &block0, sizeof(block0));
	DPME entry{};
	entry.dpme_signature = htobe16(DPME_SIGNATURE);
	entry.dpme_map_entries = htobe32(2);
	entry.dpme_pblock_start = htobe32(1);
	entry.dpme_pblocks = htobe32(start - 1);
	entry.dpme_lblocks = entry.dpme_pblocks;
	std::strcpy(entry.dpme_name, "Partition map");
	std::strcpy(entry.dpme_type, "Apple_partition_map");
	std::memcpy(output.data() + BlockSize, &entry, sizeof(entry));
	entry.dpme_pblock_start = htobe32(start);
	entry.dpme_pblocks = htobe32(TotalBlocks);
	entry.dpme_lblocks = entry.dpme_pblocks;
	std::strcpy(entry.dpme_name, "ProDOS");
	std::strcpy(entry.dpme_type, "Apple_PRODOS");
	std::memcpy(output.data() + 2 * BlockSize, &entry, sizeof(entry));
	std::copy(volume.begin(), volume.end(), output.begin() + start * BlockSize);
	return output;
}

void verifyVolume(const std::shared_ptr<ReadOnlyVolume>& volume)
{
	check(std::string(volume->filesystemKind()) == "prodos" && volume->volumeName() == "Test.Volume",
		"ProDOS kind and case-preserved volume name");
	uint64_t total = 0, free = 0;
	volume->usage(total, free);
	check(total == uint64_t(TotalBlocks) * BlockSize && free < total, "ProDOS bitmap usage");
	const auto root = volume->listDirectory("/");
	check(root.count("Seed.File") && root.count("Sparse") && root.count("Large.Tree") &&
		root.count("Folder") && root.count("More11") && !root.count("Deleted"),
		"ProDOS multi-block directory, deleted entry, and case bits");
	check(volume->stat("/").st_ino == 2 && volume->stat("/").st_nlink == 2 &&
		volume->stat("/").st_mtime > 1577836800, "ProDOS root inode, links, and post-2000 date");
	check(readAll(volume->openFile("/seed.file")) == Bytes({'s', 'e', 'e', 'd'}),
		"case-insensitive ProDOS lookup");

	Bytes sparse = readAll(volume->openFile("/Sparse"));
	check(sparse.size() == 1031 && std::all_of(sparse.begin(), sparse.begin() + 512,
		[](uint8_t c) { return c == 'A'; }) &&
		std::all_of(sparse.begin() + 512, sparse.begin() + 1024, [](uint8_t c) { return c == 0; }) &&
		std::all_of(sparse.begin() + 1024, sparse.end(), [](uint8_t c) { return c == 'B'; }),
		"sapling sparse block");
	const Bytes tree = readAll(volume->openFile("/Large.Tree"));
	check(tree.size() > 128 * 1024 && tree[0] == 0 && tree[255 * 512] == 255 && tree.back() == 0xa5,
		"tree file above 128 KB");
	check(readAll(volume->openFile("/Large.Rsrc")) == Bytes({'d', 'a', 't', 'a'}),
		"extended data fork");
	const Bytes largeResource = readAll(volume->openFile("/Large.Rsrc" + ForkSuffix));
	check(largeResource.size() == 65537 && largeResource.front() == 0x40,
		"extended resource fork literal path");
	const Bytes sidecar = readAll(volume->openFile("/._Large.Rsrc"));
	check(sidecar.size() == largeResource.size() + 38 && sidecar[0] == 0 && sidecar[1] == 5,
		"extended resource fork AppleDouble sidecar");
	check(volume->getXattr("/Small.Rsrc", ResourceFork) == Bytes({'f', 'o', 'r', 'k', '!'}),
		"small extended resource-fork attribute");
	const Bytes storedFinder = volume->getXattr("/Small.Rsrc", FinderInfo);
	check(storedFinder.size() == 32 && storedFinder[0] == 'F' && storedFinder[15] == '!' &&
		storedFinder[16] == 'S' && storedFinder[31] == 'O',
		"stored extended Finder information");
	const Bytes secondHalf = volume->getXattr("/Large.Rsrc", FinderInfo);
	check(secondHalf.size() == 32 && std::equal(secondHalf.begin(), secondHalf.begin() + 8,
		reinterpret_cast<const uint8_t*>("p\x06\x12\x34pdos")) &&
		std::count(secondHalf.begin() + 8, secondHalf.begin() + 16, 0) == 8 && secondHalf[16] == 'S' && secondHalf[31] == 'Y', "a lone second Finder record");
	// parent_pointer is the block that holds the entry, here the second one of the volume directory
	check(readAll(volume->openFile("/Later/Inside")) == Bytes({'i', 'n'}) &&
		volume->listDirectory("/Later").count("Inside"), "subdirectory with its entry in a later directory block");
	const Bytes mappedText = volume->getXattr("/Seed.File", FinderInfo);
	check(std::equal(mappedText.begin(), mappedText.begin() + 8,
		reinterpret_cast<const uint8_t*>("TEXTpdos")), "documented text Finder mapping");
	const Bytes mappedGeneral = volume->getXattr("/Sparse", FinderInfo);
	check(mappedGeneral[0] == 'p' && mappedGeneral[1] == 0x06 && mappedGeneral[2] == 0x12 &&
		mappedGeneral[3] == 0x34, "documented general Finder mapping");

	check(readAll(volume->openFile("/Folder/Child")) == Bytes({'c', 'h', 'i', 'l', 'd'}) &&
		readAll(volume->openFile("/Folder/Nested/Deep")) == Bytes({'d', 'e', 'e', 'p'}),
		"two levels of ProDOS subdirectories");
	const struct stat seed = volume->stat("/Seed.File");
	check(seed.st_size == 4 && seed.st_blocks == 1 && seed.st_ino == 5 && seed.st_mtime == 946684740,
		"ProDOS size, block use, inode, and 1999 date");
	check(seed.st_nlink == 1 && (seed.st_mode & 0777) == 0644, "ProDOS access mode and links");
	check(volume->stat("/Sparse").st_ino == 6 && volume->stat("/Folder").st_ino == 273,
		"stable key-block inode numbers");
	const Bytes pascal = readAll(volume->openFile("/Pascal.Area"));
	check(pascal.size() == 600 && pascal.front() == 'P' && pascal.back() == 'Q',
		"Pascal area exposed as a contiguous plain file");
	const Bytes mappedSystem = volume->getXattr("/Pascal.Area", FinderInfo);
	check(std::equal(mappedSystem.begin(), mappedSystem.begin() + 8,
		reinterpret_cast<const uint8_t*>("PSYSpdos")), "documented system Finder mapping");
}

void verifyContainers(const Bytes& raw)
{
	for (const Bytes& bytes : {raw, wrap2IMG(raw), diskCopy(raw)})
	{
		TempImage file(bytes);
		DiskImage image;
		openDiskImage(file.path(), image);
		verifyVolume(image.openVolume());
		check(partitionScheme(image).empty(), "unpartitioned ProDOS scheme");
	}
	TempImage partitioned(applePartitionMap(raw));
	DiskImage image;
	openDiskImage(partitioned.path(), image);
	check(partitionScheme(image) == "Apple_partition_scheme", "Apple_PRODOS partition detection");
	verifyVolume(image.openVolume());
}

std::string finderText(const Bytes& image, const std::string& path)
{
	const Bytes finder = openProDOSVolume(std::make_shared<MemoryReader>(image))->getXattr(path, FinderInfo);
	check(finder.size() == 32, "Finder information size");
	return std::string(finder.begin(), finder.end());
}

// GS/OS Reference, tables 15-1 and 15-2: whatever the directory says must be readable from the Finder information.
void verifyTypes(const Bytes& source)
{
	const struct { uint8_t type; uint16_t auxiliary; const char* finder; } cases[] = {
		{0x04, 0x0000, "TEXTpdos"}, {0x04, 0x0050, "p\x04\x00\x50pdos"},
		{0xff, 0x0000, "PSYSpdos"}, {0xff, 0x2000, "p\xff\x20\x00pdos"},
		{0xb3, 0x0000, "p\xb3\x00\x00pdos"}, {0xb3, 0xdb03, "p\xb3\xdb\x03pdos"},
		{0xb0, 0x0003, "p\xb0\x00\x03pdos"}, {0x00, 0x0000, "p\x00\x00\x00pdos"},
	};
	for (const auto& one : cases)
	{
		Bytes image = source;
		image[entryOffset(2, 1) + 16] = one.type;
		put16(image, entryOffset(2, 1) + 31, one.auxiliary);
		check(finderText(image, "/Seed.File") == std::string(one.finder, 8) + std::string(24, '\0'), "exact ProDOS type");
		check((openProDOSVolume(std::make_shared<MemoryReader>(image))->stat("/Seed.File").st_mode & 0777) == (one.type == 0xb3 ? 0755 : 0644),
			"only an application can be executed");
	}

	Bytes image = source;
	image[entryOffset(2, 6) + 16] = 0xb3;
	put16(image, entryOffset(2, 6) + 31, 0xdb03);
	finderRecord(image, 280, 0, 1, "PS16pdosFLAGPLAC");
	check(finderText(image, "/Small.Rsrc") == std::string("p\xb3\xdb\x03pdosFLAGPLACSECOND-HALF-INFO"),
		"a stored record with the creator pdos gets the exact type and keeps the rest");
	finderRecord(image, 280, 0, 1, "PS16ABCDFLAGPLAC");
	check(finderText(image, "/Small.Rsrc") == "PS16ABCDFLAGPLACSECOND-HALF-INFO",
		"a stored record with another creator is not changed");
}

void verifyDamage(const Bytes& source)
{
	const auto open = [](const Bytes& bytes) {
		return openProDOSVolume(std::make_shared<MemoryReader>(bytes));
	};
	auto bad = source;
	put16(bad, entryOffset(2, 1) + 17, TotalBlocks);
	auto volume = open(bad);
	check(volume->listDirectory("/").count("Seed.File"), "bad key leaves directory readable");
	expectError<io_error>([&] { volume->openFile("/Seed.File"); }, "outside seedling key accepted");

	bad = source;
	put16(bad, 2 * BlockSize + 2, 2);
	expectError<io_error>([&] { open(bad); }, "directory chain loop accepted");
	bad = source;
	put16(bad, 2 * BlockSize + 2, TotalBlocks);
	expectError<io_error>([&] { open(bad); }, "outside directory-chain pointer accepted");
	bad = source;
	put16(bad, entryOffset(2, 7) + 17, 2);
	volume = open(bad);
	expectError<io_error>([&] { volume->listDirectory("/Folder"); }, "directory-parent loop accepted");
	bad = source;
	put16(bad, entryOffset(2, 7) + 17, TotalBlocks);
	volume = open(bad);
	expectError<io_error>([&] { volume->listDirectory("/Folder"); }, "outside directory key accepted");
	bad = source;
	bad[entryOffset(2, 0) + 31] = 0;
	expectError<io_error>([&] { open(bad); }, "zero entry length accepted");
	bad = source;
	bad[entryOffset(2, 0) + 32] = 0;
	expectError<io_error>([&] { open(bad); }, "zero entries per block accepted");
	bad = source;
	bad[entryOffset(2, 0) + 32] = 14;
	expectError<io_error>([&] { open(bad); }, "too many entries per block accepted");

	bad = source;
	indexPointer(bad, 6, 0, TotalBlocks);
	volume = open(bad);
	expectError<io_error>([&] { volume->openFile("/Sparse"); }, "outside index pointer accepted");
	bad = source;
	indexPointer(bad, 9, 0, TotalBlocks);
	volume = open(bad);
	expectError<io_error>([&] { volume->openFile("/Large.Tree"); }, "outside master-index pointer accepted");
	bad = source;
	put24(bad, entryOffset(2, 1) + 21, 513);
	volume = open(bad);
	expectError<io_error>([&] { volume->openFile("/Seed.File"); }, "oversized seedling EOF accepted");
	bad = source;
	put16(bad, entryOffset(2, 0) + 35, TotalBlocks);
	expectError<io_error>([&] { open(bad); }, "outside bitmap accepted");
	bad = source;
	put16(bad, entryOffset(2, 1) + 33, 1 << 5);
	volume = open(bad);
	check(volume->stat("/Seed.File").st_mtime == 0, "invalid ProDOS date is not reported");
	bad = source;
	bad[entryOffset(2, 1) + 30] = 0;
	volume = open(bad);
	check((volume->stat("/Seed.File").st_mode & 0777) == 0, "ProDOS read access bit is honored");
	bad[entryOffset(2, 1) + 16] = 0xb3;
	volume = open(bad);
	check((volume->stat("/Seed.File").st_mode & 0777) == 0, "an application that cannot be read cannot be executed");
	const struct { uint8_t access; mode_t file, application, folder; } permissions[] = {
		{0xe3, 0644, 0755, 0755}, {0xc3, 0644, 0755, 0755}, {0x21, 0444, 0555, 0555}, {0x01, 0444, 0555, 0555}, {0x02, 0200, 0200, 0200},
	};
	for (const auto& one : permissions)
	{
		bad = source;
		bad[entryOffset(2, 1) + 30] = bad[entryOffset(2, 0) + 30] = one.access;
		volume = open(bad);
		check((volume->stat("/Seed.File").st_mode & 0777) == one.file, "write permission of a file");
		check((volume->stat("/").st_mode & 0777) == one.folder, "write permission of the volume");
		bad[entryOffset(2, 1) + 16] = 0xb3;
		check((open(bad)->stat("/Seed.File").st_mode & 0777) == one.application, "write permission of an application");
	}
	bad = source;
	bad[entryOffset(3, 0)] = 0x11;
	bad[entryOffset(3, 0) + 1] = '/';
	volume = open(bad);
	const auto safeNames = volume->listDirectory("/");
	check(safeNames.count("?") && !safeNames.count("") && !safeNames.count("/"),
		"unsafe ProDOS name is sanitized");
	bad = source;
	bad[entryOffset(3, 0)] = 0x65;
	volume = open(bad);
	check(volume->listDirectory("/").count("More0"), "unsupported storage remains visible");
	expectError<io_error>([&] { volume->openFile("/More0"); }, "unsupported storage reported success");

	bad = source;
	bad[280 * BlockSize] = 4;
	volume = open(bad);
	check(volume->listDirectory("/").count("Small.Rsrc"), "bad extended file hides directory");
	expectError<io_error>([&] { volume->openFile("/Small.Rsrc"); }, "bad extended mini type accepted");
	bad = source;
	put16(bad, entryOffset(2, 6) + 17, TotalBlocks);
	volume = open(bad);
	expectError<io_error>([&] { volume->openFile("/Small.Rsrc"); }, "outside extended key accepted");
	bad = source;
	put16(bad, 280 * BlockSize + 257, TotalBlocks);
	volume = open(bad);
	expectError<io_error>([&] { volume->openFile("/Small.Rsrc" + ForkSuffix); },
		"bad extended fork pointer accepted");

	bad = source;
	put16(bad, entryOffset(2, 0) + 37, TotalBlocks + 1);
	expectError<io_error>([&] { open(bad); }, "volume larger than image accepted");
}
}

int main()
{
	try
	{
		const Bytes volume = makeVolume();
		verifyContainers(volume);
		verifyTypes(volume);
		verifyDamage(volume);
	}
	catch (const std::exception& error)
	{
		std::cerr << "FAIL: " << error.what() << std::endl;
		return 1;
	}
	std::cout << "PASS" << std::endl;
	return 0;
}
