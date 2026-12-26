// SPDX-License-Identifier: GPL-3.0-or-later

#include "ClassicHFSStorage.h"
#include "MemoryReader.h"
#include "be.h"
#include "exceptions.h"
#include "hfs.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

namespace
{
using ClassicHFS::Extent;
using ClassicHFS::ForkInfo;
using ClassicHFS::Storage;

constexpr uint32_t blockSize = 1024;
constexpr uint32_t allocationBase = 2048;
constexpr uint16_t totalBlocks = 24;
constexpr size_t mdbOffset = 1024;
constexpr size_t nodeSize = 512;
int failures = 0;

void check(bool condition, const char* message)
{
	if (!condition)
	{
		std::fprintf(stderr, "FAIL: %s\n", message);
		++failures;
	}
}

template <typename Test>
void expectIOError(Test test, const char* message)
{
	try
	{
		test();
		check(false, message);
	}
	catch (const io_error&)
	{
	}
}

template <typename Test>
void expectIOErrorMessage(Test test, const char* expected, const char* message)
{
	try
	{
		test();
		check(false, message);
	}
	catch (const io_error& error)
	{
		check(std::strcmp(error.what(), expected) == 0, message);
	}
}

void put16(uint8_t* position, uint16_t value)
{
	value = htobe16(value);
	std::memcpy(position, &value, sizeof(value));
}

void put32(uint8_t* position, uint32_t value)
{
	value = htobe32(value);
	std::memcpy(position, &value, sizeof(value));
}

struct OverflowRecord
{
	uint32_t cnid;
	uint8_t forkType;
	uint16_t logicalStart;
	std::array<Extent, 3> extents;
};

const OverflowRecord catalogExtra{4, 0x00, 3, {{{8, 1}}}};
const OverflowRecord dataExtra{17, 0x00, 3, {{{16, 1}, {18, 1}}}};
const OverflowRecord resourceExtra{17, 0xff, 3, {{{17, 1}, {19, 1}}}};
const ForkInfo dataFork{4 * blockSize + 15, 5 * blockSize, {{{10, 1}, {12, 1}, {14, 1}}}};
const ForkInfo resourceFork{4 * blockSize + 21, 5 * blockSize, {{{11, 1}, {13, 1}, {15, 1}}}};

uint8_t blockPattern(unsigned block)
{
	return 'A' + block;
}

// Original synthetic image of the MDB and classic tree layout in Inside Macintosh: Files.
// https://developer.apple.com/library/archive/documentation/mac/pdf/Files/File_Manager.pdf
std::vector<uint8_t> volumeBytes(std::initializer_list<OverflowRecord> extents)
{
	std::vector<uint8_t> image(allocationBase + totalBlocks * blockSize, 0);
	HFSMasterDirectoryBlock mdb{};
	mdb.drSigWord = htobe16(HFS_SIGNATURE);
	mdb.drVBMSt = htobe16(3);
	mdb.drAlBlkSiz = htobe32(blockSize);
	mdb.drAlBlSt = htobe16(allocationBase / nodeSize);
	mdb.drNmAlBlks = htobe16(totalBlocks);
	mdb.drFreeBks = htobe16(7);
	mdb.drVN[0] = 4;
	std::memcpy(mdb.drVN + 1, "Test", mdb.drVN[0]);
	mdb.drXTFlSize = htobe32(blockSize);
	mdb.drXTExtRec[0] = {0, htobe16(1)};
	mdb.drCTFlSize = htobe32(4 * blockSize);
	mdb.drCTExtRec[0] = {htobe16(2), htobe16(1)};
	mdb.drCTExtRec[1] = {htobe16(4), htobe16(1)};
	mdb.drCTExtRec[2] = {htobe16(6), htobe16(1)};
	std::memcpy(image.data() + mdbOffset, &mdb, sizeof(mdb));
	for (uint16_t block = 0; block < 20; ++block)
		image[3 * nodeSize + block / 8] |= 0x80 >> (block % 8);

	for (uint16_t block = 1; block < totalBlocks; ++block)
	{
		uint8_t* start = image.data() + allocationBase + block * blockSize;
		std::fill_n(start, blockSize, blockPattern(block));
	}

	uint8_t* header = image.data() + allocationBase;
	header[8] = 1;
	put16(header + 10, 3);
	const uint16_t root = extents.size() == 0 ? 0 : 1;
	put16(header + 14, root);
	put32(header + 16, root);
	put32(header + 20, extents.size());
	put32(header + 24, root);
	put32(header + 28, root);
	put16(header + 32, nodeSize);
	put16(header + 34, 7);
	put32(header + 36, 2);
	put32(header + 40, 1 - root);
	put16(header + 510, 14);
	put16(header + 508, 120);
	put16(header + 506, 248);
	put16(header + 504, 504);

	uint8_t* leaf = header + nodeSize;
	leaf[8] = 0xff;
	leaf[9] = 1;
	put16(leaf + 10, extents.size());
	uint16_t offset = 14;
	size_t offsetSlot = 510;
	for (const OverflowRecord& record : extents)
	{
		put16(leaf + offsetSlot, offset);
		offsetSlot -= 2;
		uint8_t* bytes = leaf + offset;
		bytes[0] = 7;
		bytes[1] = record.forkType;
		put32(bytes + 2, record.cnid);
		put16(bytes + 6, record.logicalStart);
		size_t extentOffset = 8;
		for (const Extent& extent : record.extents)
		{
			put16(bytes + extentOffset, extent.startBlock);
			put16(bytes + extentOffset + 2, extent.blockCount);
			extentOffset += 4;
		}
		offset += extentOffset;
	}
	put16(leaf + offsetSlot, offset);
	return image;
}

void testFragmentedForks()
{
	std::shared_ptr<Reader> data;
	std::shared_ptr<Reader> resource;
	{
		Storage storage(std::make_shared<MemoryReader>(volumeBytes({catalogExtra, dataExtra, resourceExtra})));
		check(storage.volumeNameBytes() == "Test" && storage.blockSize() == blockSize &&
				storage.totalBlocks() == totalBlocks && storage.freeBlocks() == 7, "MDB geometry and name");
		data = storage.openFork(17, false, dataFork);
		resource = storage.openFork(17, true, resourceFork);
		auto catalog = storage.catalogReader();
		uint8_t bytes[2]{};
		check(catalog->read(bytes, sizeof(bytes), 3 * blockSize - 1) == 2 &&
				bytes[0] == blockPattern(6) && bytes[1] == blockPattern(8), "catalog overflow crossing");
	}

	std::vector<uint8_t> bytes(data->length());
	check(data->read(bytes.data(), bytes.size(), 0) == int32_t(bytes.size()), "read entire fork after Storage destruction");
	const std::array<unsigned, 5> dataBlocks{{10, 12, 14, 16, 18}};
	for (size_t offset = 0; offset < bytes.size(); ++offset)
		if (bytes[offset] != blockPattern(dataBlocks[offset / blockSize]))
		{
			check(false, "data fork content across extents");
			break;
		}
	check(data->read(bytes.data(), 3, data->length() - 1) == 1 && bytes[0] == blockPattern(18), "read clamped to exact EOF");
	check(data->read(bytes.data(), 2, blockSize - 1) == 2 &&
			bytes[0] == blockPattern(10) && bytes[1] == blockPattern(12), "nonsequential read crossing inline extents");
	check(data->read(bytes.data(), 1, data->length()) == 0 &&
			data->read(bytes.data(), 1, std::numeric_limits<uint64_t>::max()) == 0 &&
			data->read(nullptr, 0, 0) == 0, "zero and at-or-beyond EOF reads");
	check(resource->read(bytes.data(), 2, 3 * blockSize - 1) == 2 &&
			bytes[0] == blockPattern(15) && bytes[1] == blockPattern(17), "resource fork uses its own overflow key");
	expectIOError([&] { data->read(bytes.data(), -1, 0); }, "negative read length");
}

void testInvalidExtents()
{
	Storage storage(std::make_shared<MemoryReader>(volumeBytes({})));
	const ForkInfo empty{};
	auto file = storage.openFork(20, false, empty);
	uint8_t byte = 0;
	check(file->length() == 0 && file->read(&byte, 1, 0) == 0, "empty fork with empty overflow tree");
	expectIOError([&] { storage.openFork(17, false, dataFork); }, "missing overflow key");
	ForkInfo bad = dataFork;
	bad.extents[0].startBlock = totalBlocks;
	expectIOError([&] { storage.openFork(17, false, bad); }, "extent outside allocation geometry");
	bad = dataFork;
	bad.extents[1].blockCount = 0;
	expectIOError([&] { storage.openFork(17, false, bad); }, "nonzero inline extent after unused entry");
	bad = dataFork;
	bad.physicalSize = bad.logicalSize - 1;
	expectIOError([&] { storage.openFork(17, false, bad); }, "logical fork size past its physical EOF");

	for (uint16_t invalidStart : {uint16_t(2), uint16_t(4)})
	{
		auto misplaced = dataExtra;
		misplaced.logicalStart = invalidStart;
		Storage invalid(std::make_shared<MemoryReader>(volumeBytes({misplaced})));
		expectIOError([&] { invalid.openFork(17, false, dataFork); }, "overflow extent overlap or gap");
	}
	Storage duplicate(std::make_shared<MemoryReader>(volumeBytes({dataExtra, dataExtra})));
	expectIOError([&] { duplicate.openFork(17, false, dataFork); }, "duplicate overflow key");
	auto noProgress = dataExtra;
	noProgress.extents = {};
	Storage stalled(std::make_shared<MemoryReader>(volumeBytes({noProgress})));
	expectIOError([&] { stalled.openFork(17, false, dataFork); }, "nonprogressing overflow record");
}

class ShortReader : public MemoryReader
{
public:
	explicit ShortReader(std::vector<uint8_t> image) : MemoryReader(std::move(image)) {}

	int32_t read(void* buffer, int32_t count, uint64_t offset) override
	{
		if (offset == allocationBase + 10 * blockSize)
			return MemoryReader::read(buffer, count - 1, offset);
		return MemoryReader::read(buffer, count, offset);
	}
};

void testInvalidGeometryAndShortReads()
{
	auto image = volumeBytes({});
	image.resize(mdbOffset + 10);
	expectIOError([&] { Storage storage(std::make_shared<MemoryReader>(image)); }, "short MDB");
	image = volumeBytes({});
	image[mdbOffset + offsetof(HFSMasterDirectoryBlock, drVN)] = 28;
	expectIOError([&] { Storage storage(std::make_shared<MemoryReader>(image)); }, "overlong Pascal name");
	image = volumeBytes({});
	put32(image.data() + mdbOffset + offsetof(HFSMasterDirectoryBlock, drAlBlkSiz), 513);
	expectIOError([&] { Storage storage(std::make_shared<MemoryReader>(image)); }, "allocation size is not a sector multiple");
	image = volumeBytes({});
	put16(image.data() + mdbOffset + offsetof(HFSMasterDirectoryBlock, drFreeBks), totalBlocks + 1);
	expectIOError([&] { Storage storage(std::make_shared<MemoryReader>(image)); }, "free block count exceeds volume size");
	image = volumeBytes({});
	put16(image.data() + mdbOffset + offsetof(HFSMasterDirectoryBlock, drVBMSt), 0xffff);
	Storage completeWithUnusualBitmap(std::make_shared<MemoryReader>(image));
	check(completeWithUnusualBitmap.totalBlocks() == totalBlocks,
		"complete volume does not need its bitmap to validate a missing tail");
	image = volumeBytes({});
	image.resize(allocationBase + 20 * blockSize);
	Storage shortened(std::make_shared<MemoryReader>(image));
	check(shortened.totalBlocks() == totalBlocks, "unused tail and alternate MDB may be absent");
	image.pop_back();
	expectIOErrorMessage([&] { Storage storage(std::make_shared<MemoryReader>(image)); },
		"Classic HFS image is shorter than an allocated block; it may be a Disk Copy image whose resource fork is missing",
		"short image explains the missing Disk Copy resource fork");
	image = volumeBytes({});
	put32(image.data() + mdbOffset + offsetof(HFSMasterDirectoryBlock, drXTFlSize), blockSize + 512);
	expectIOError([&] { Storage storage(std::make_shared<MemoryReader>(image)); }, "overflow tree needs extents beyond the MDB");

	Storage storage(std::make_shared<ShortReader>(volumeBytes({catalogExtra, dataExtra, resourceExtra})));
	auto reader = storage.openFork(17, false, dataFork);
	uint8_t byte = 0;
	expectIOError([&] { reader->read(&byte, 1, 0); }, "short physical read inside a valid fork");
}

class SparseReader : public MemoryReader
{
public:
	static constexpr uint32_t largeAllocationBase = 19 * nodeSize;
	static constexpr uint32_t allocationBlockSize = 131072;
	static constexpr uint32_t allocationBlockCount = 65535;
	static constexpr uint32_t startBlock = 32768;
	static constexpr uint64_t seekOffset = 0x90001234;
	static constexpr uint64_t physicalOffset = largeAllocationBase + uint64_t(startBlock) * allocationBlockSize + seekOffset;

	explicit SparseReader(std::vector<uint8_t> image) : MemoryReader(std::move(image)) {}

	uint64_t length() override
	{
		return largeAllocationBase + uint64_t(allocationBlockCount) * allocationBlockSize;
	}

	int32_t read(void* buffer, int32_t count, uint64_t offset) override
	{
		if (offset == physicalOffset)
		{
			std::memset(buffer, 42, count);
			return count;
		}
		return MemoryReader::read(buffer, count, offset);
	}
};

void testLargeOffsets()
{
	auto source = volumeBytes({});
	std::vector<uint8_t> image(SparseReader::largeAllocationBase + blockSize);
	std::copy_n(source.begin(), mdbOffset + sizeof(HFSMasterDirectoryBlock), image.begin());
	std::copy_n(source.begin() + allocationBase, blockSize,
		image.begin() + SparseReader::largeAllocationBase);
	put32(image.data() + mdbOffset + offsetof(HFSMasterDirectoryBlock, drAlBlkSiz), SparseReader::allocationBlockSize);
	put16(image.data() + mdbOffset + offsetof(HFSMasterDirectoryBlock, drNmAlBlks), SparseReader::allocationBlockCount);
	put16(image.data() + mdbOffset + offsetof(HFSMasterDirectoryBlock, drAlBlSt),
		SparseReader::largeAllocationBase / nodeSize);
	Storage storage(std::make_shared<SparseReader>(std::move(image)));
	const uint32_t length = 20000 * SparseReader::allocationBlockSize;
	const ForkInfo fork{length, length, {{{SparseReader::startBlock, 20000}}}};
	auto file = storage.openFork(20, false, fork);
	uint8_t byte = 0;
	check(file->read(&byte, 1, SparseReader::seekOffset) == 1 && byte == 42, "large logical and physical read offsets");
}

void testUnsigned512ByteBlocksAndShortTail()
{
	constexpr uint16_t blocks = 38897;
	constexpr uint32_t base = 13 * nodeSize;
	auto source = volumeBytes({});
	std::vector<uint8_t> image(base + nodeSize);
	std::copy_n(source.begin(), mdbOffset + sizeof(HFSMasterDirectoryBlock), image.begin());
	std::copy_n(source.begin() + allocationBase, nodeSize, image.begin() + base);
	put32(image.data() + mdbOffset + offsetof(HFSMasterDirectoryBlock, drAlBlkSiz), nodeSize);
	put16(image.data() + mdbOffset + offsetof(HFSMasterDirectoryBlock, drNmAlBlks), blocks);
	put16(image.data() + mdbOffset + offsetof(HFSMasterDirectoryBlock, drFreeBks), blocks - 1);
	put16(image.data() + mdbOffset + offsetof(HFSMasterDirectoryBlock, drAlBlSt), base / nodeSize);
	put32(image.data() + mdbOffset + offsetof(HFSMasterDirectoryBlock, drXTFlSize), nodeSize);
	put32(image.data() + base + 36, 1);
	put32(image.data() + base + 40, 0);
	std::fill(image.begin() + 3 * nodeSize, image.begin() + base, 0);
	image[3 * nodeSize] = 0x80;

	Storage storage(std::make_shared<MemoryReader>(image));
	check(storage.totalBlocks() == blocks && storage.blockSize() == nodeSize,
		"unsigned classic HFS block count with 512-byte allocation blocks");

	image[3 * nodeSize] = 0;
	const uint32_t last = blocks - 1;
	image[3 * nodeSize + last / 8] |= 0x80 >> (last % 8);
	expectIOErrorMessage([&] { Storage missing(std::make_shared<MemoryReader>(image)); },
		"Classic HFS image is shorter than an allocated block; it may be a Disk Copy image whose resource fork is missing",
		"allocated block beyond a short raw image is explained");
}
}

int main()
{
	try
	{
		testFragmentedForks();
		testInvalidExtents();
		testInvalidGeometryAndShortReads();
		testLargeOffsets();
		testUnsigned512ByteBlocksAndShortTail();
	}
	catch (const std::exception& error)
	{
		std::fprintf(stderr, "Unexpected exception: %s\n", error.what());
		return 1;
	}
	return failures == 0 ? 0 : 1;
}
