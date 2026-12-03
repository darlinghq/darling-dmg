/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * Read path of the cached readers: how many reads reach the backing reader, and what the cache keeps.
 */
#include "CacheZone.h"
#include "CachedReader.h"
#include "MemoryReader.h"
#include "DMGPartition.h"
#include "dmg.h"
#include "be.h"
#include <bzlib.h>
#include <zlib.h>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <vector>

static int g_failures = 0;

#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); g_failures++; } } while (0)

static std::vector<uint8_t> randomData(size_t size)
{
	std::mt19937 gen(12345);
	std::vector<uint8_t> data(size);
	for (auto& b : data)
		b = gen() & 0xff;
	return data;
}

// A memory reader that remembers the reads it was asked for, and can advise blocks of a fixed size
class RecordingReader : public MemoryReader
{
public:
	struct Read { uint64_t offset; int32_t count; };

	RecordingReader(const std::vector<uint8_t>& data, uint64_t adviseBlock = 0)
	: MemoryReader(data.data(), data.size()), m_adviseBlock(adviseBlock) {}

	int32_t read(void* buf, int32_t count, uint64_t offset) override
	{
		reads.push_back({ offset, count });
		return MemoryReader::read(buf, count, offset);
	}

	void adviseOptimalBlock(uint64_t offset, uint64_t& blockStart, uint64_t& blockEnd) override
	{
		if (!m_adviseBlock)
			return MemoryReader::adviseOptimalBlock(offset, blockStart, blockEnd);
		blockStart = offset - offset % m_adviseBlock;
		blockEnd = std::min<uint64_t>(blockStart + m_adviseBlock, length());
	}

	std::vector<Read> reads;
private:
	uint64_t m_adviseBlock;
};

// An advised block that ends inside a 4 KB cache block must not leave a half-filled block in the cache
static void testPartialBlocksAreNotCached()
{
	const uint64_t advised = 150000; // not a multiple of the cache block size
	const std::vector<uint8_t> data = randomData(1500000);
	auto backing = std::make_shared<RecordingReader>(data, advised);
	CacheZone zone(100000);
	CachedReader reader(backing, &zone, "partial");
	std::vector<uint8_t> buf(data.size());

	// The first advised block ends inside the cache block 36
	CHECK(reader.read(buf.data(), 1000, 0) == 1000);
	CHECK(reader.read(buf.data(), int32_t(data.size()), 0) == int32_t(data.size()));
	CHECK(memcmp(buf.data(), data.data(), data.size()) == 0);

	// Same for reads that start inside such a block
	CHECK(reader.read(buf.data(), 20000, 140000) == 20000);
	CHECK(memcmp(buf.data(), data.data() + 140000, 20000) == 0);
}

// Adjacent default-sized (4 KB) blocks are fetched from the backing reader in one read
static void testAdjacentBlocksAreMerged()
{
	const std::vector<uint8_t> data = randomData(3*1024*1024 + 777);
	auto backing = std::make_shared<RecordingReader>(data);
	CacheZone zone(100000);
	CachedReader reader(backing, &zone, "merged");
	std::vector<uint8_t> buf(data.size());

	CHECK(reader.read(buf.data(), 128*1024, 0) == 128*1024);
	CHECK(memcmp(buf.data(), data.data(), 128*1024) == 0);
	CHECK(backing->reads.size() == 1);
	CHECK(backing->reads[0].offset == 0 && backing->reads[0].count == 128*1024);

	// Unaligned request: the blocks around it are read, in one piece
	backing->reads.clear();
	CHECK(reader.read(buf.data(), 100000, 1000000) == 100000);
	CHECK(memcmp(buf.data(), data.data() + 1000000, 100000) == 0);
	CHECK(backing->reads.size() == 1);
	CHECK(backing->reads[0].offset == 999424 && backing->reads[0].count == 102400);

	// The blocks were cached one by one, so reading them again needs nothing from the backing reader
	backing->reads.clear();
	CHECK(reader.read(buf.data(), 4096, 1004096) == 4096);
	CHECK(memcmp(buf.data(), data.data() + 1004096, 4096) == 0);
	CHECK(backing->reads.empty());

	// A request of several megabytes is not read in one piece, but in pieces that follow each other
	CacheZone zone2(100000);
	CachedReader reader2(backing, &zone2, "large");
	backing->reads.clear();
	CHECK(reader2.read(buf.data(), int32_t(data.size()), 0) == int32_t(data.size()));
	CHECK(memcmp(buf.data(), data.data(), data.size()) == 0);
	CHECK(backing->reads.size() == 4);
	uint64_t next = 0;
	for (const auto& r : backing->reads)
	{
		CHECK(r.offset == next);
		CHECK(r.count > 0 && r.count <= 1024*1024);
		next += r.count;
	}
	CHECK(next == data.size());
}

// Blocks advised by the backing reader are never cut: every read starts and ends on a block boundary
static void testMergedReadsKeepAdvisedBoundaries()
{
	const uint64_t advised = 150000;
	const std::vector<uint8_t> data = randomData(1500000);
	auto backing = std::make_shared<RecordingReader>(data, advised);
	CacheZone zone(100000);
	CachedReader reader(backing, &zone, "advised");
	std::vector<uint8_t> buf(500000);

	CHECK(reader.read(buf.data(), 400000, 120000) == 400000);
	CHECK(memcmp(buf.data(), data.data() + 120000, 400000) == 0);
	CHECK(backing->reads.size() == 1);
	for (const auto& r : backing->reads)
	{
		CHECK(r.offset % advised == 0);
		CHECK((r.offset + r.count) % advised == 0 || r.offset + r.count == data.size());
	}
	CHECK(backing->reads[0].offset == 0 && backing->reads[0].count == 600000);

	// More than the cap: split between advised blocks
	CacheZone zone2(100000);
	CachedReader reader2(backing, &zone2, "advised2");
	backing->reads.clear();
	CHECK(reader2.read(buf.data(), 500000, 0) == 500000);
	CHECK(backing->reads.size() == 1);
	std::vector<uint8_t> all(data.size());
	backing->reads.clear();
	CHECK(reader2.read(all.data(), int32_t(data.size()), 0) == int32_t(data.size()));
	CHECK(memcmp(all.data(), data.data(), data.size()) == 0);
	for (const auto& r : backing->reads)
	{
		CHECK(r.offset % advised == 0);
		CHECK((r.offset + r.count) % advised == 0 || r.offset + r.count == data.size());
		CHECK(r.count <= 1024*1024);
	}
}

// Compressed DMG runs are read from the image in large pieces, not a few KB at a time
static void testCompressedRunsAreReadInLargePieces()
{
	const uint32_t runSectors = 2048; // 1 MB uncompressed per run
	std::vector<uint8_t> plain(2 * runSectors * 512);
	std::mt19937 gen(777);
	for (auto& b : plain)
		b = gen() & 0x0f; // compresses to about half

	std::vector<uint8_t> image;
	uint64_t compLength[2];
	{
		uLongf zlen = compressBound(runSectors * 512);
		std::vector<uint8_t> z(zlen);
		CHECK(compress2(z.data(), &zlen, plain.data(), runSectors * 512, 6) == Z_OK);
		compLength[0] = zlen;
		image.insert(image.end(), z.begin(), z.begin() + zlen);

		unsigned int blen = runSectors * 512 + runSectors * 512 / 100 + 600;
		std::vector<uint8_t> b(blen);
		CHECK(BZ2_bzBuffToBuffCompress(reinterpret_cast<char*>(b.data()), &blen,
				reinterpret_cast<char*>(plain.data()) + runSectors * 512, runSectors * 512, 9, 0, 0) == BZ_OK);
		compLength[1] = blen;
		image.insert(image.end(), b.begin(), b.begin() + blen);
	}
	CHECK(compLength[0] > 256*1024 && compLength[1] > 256*1024);

	const size_t tableSize = sizeof(BLKXTable) + 3 * sizeof(BLKXRun);
	BLKXTable* table = static_cast<BLKXTable*>(operator new(tableSize)); // DMGPartition frees it with operator delete
	memset(table, 0, tableSize);
	table->fUDIFBlocksSignature = htobe32(0x6d697368);
	table->infoVersion = htobe32(1);
	table->sectorCount = htobe64(2 * runSectors);
	table->blocksRunCount = htobe32(3);
	const RunType types[2] = { RunType::Zlib, RunType::Bzip2 };
	uint64_t compOffset = 0;
	for (int i = 0; i < 2; i++)
	{
		table->runs[i].type = htobe32(uint32_t(types[i]));
		table->runs[i].sectorStart = htobe64(i * runSectors);
		table->runs[i].sectorCount = htobe64(runSectors);
		table->runs[i].compOffset = htobe64(compOffset);
		table->runs[i].compLength = htobe64(compLength[i]);
		compOffset += compLength[i];
	}
	table->runs[2].type = htobe32(uint32_t(RunType::Terminator));
	table->runs[2].sectorStart = htobe64(2 * runSectors);

	auto disk = std::make_shared<RecordingReader>(image);
	DMGPartition partition(disk, table);
	std::vector<uint8_t> buf(plain.size());

	// Every run is decompressed whole
	CHECK(partition.read(buf.data(), int32_t(plain.size()), 0) == int32_t(plain.size()));
	CHECK(buf == plain);
	CHECK(disk->reads.size() <= (compLength[0] + compLength[1]) / (64*1024) + 4);

	// From the middle of a run
	disk->reads.clear();
	CHECK(partition.read(buf.data(), 5000, 100000) == 5000);
	CHECK(memcmp(buf.data(), plain.data() + 100000, 5000) == 0);
	CHECK(partition.read(buf.data(), 5000, 1024*1024 + 300000) == 5000);
	CHECK(memcmp(buf.data(), plain.data() + 1024*1024 + 300000, 5000) == 0);
	CHECK(disk->reads.size() <= (compLength[0] + compLength[1]) / (64*1024) + 4);
}

int main()
{
	testPartialBlocksAreNotCached();
	testAdjacentBlocksAreMerged();
	testMergedReadsKeepAdvisedBoundaries();
	testCompressedRunsAreReadInLargePieces();

	if (g_failures)
	{
		fprintf(stderr, "%d check(s) failed\n", g_failures);
		return 1;
	}
	printf("ok\n");
	return 0;
}
