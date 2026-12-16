/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * Read path of the cached readers: how many reads reach the backing reader, and what the cache keeps.
 */
#include "CacheZone.h"
#include "CachedReader.h"
#include "MemoryReader.h"
#include "DMGPartition.h"
#ifdef COMPILE_WITH_LZFSE
#include "DMGDecompressor.h"
#include <lzfse.h>
#endif
#include "HFSZlibReader.h"
#include "dmg.h"
#include "be.h"
#include <bzlib.h>
#include <zlib.h>
#include <algorithm>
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

#ifdef COMPILE_WITH_LZFSE
static void testLZFSEDecompressesRangesWithOneRead()
{
	const auto plain = randomData(192 * 1024);
	std::vector<uint8_t> image(plain.size() + 1024);
	const size_t compressedSize = lzfse_encode_buffer(image.data(), image.size(),
			plain.data(), plain.size(), nullptr);
	CHECK(compressedSize != 0);
	image.resize(compressedSize);

	struct Range { int32_t count; int64_t offset; int32_t returned; };
	const Range ranges[] = {
		{8192, 0, 8192},
		{8192, 120001, 8192},
		{8192, int64_t(plain.size() - 13), 13},
		{8192, int64_t(plain.size() + 1), 0},
	};
	for (const auto& range : ranges)
	{
		auto disk = std::make_shared<RecordingReader>(image);
		std::unique_ptr<DMGDecompressor> decoder(DMGDecompressor::create(RunType::LZFSE, disk));
		std::vector<uint8_t> slice(range.count);
		int32_t result = -1;
		try
		{
			result = decoder->decompress(slice.data(), range.count, range.offset);
		}
		catch (const std::exception&)
		{
			// Check each range separately so a failure does not hide the other cases.
		}
		CHECK(result == range.returned);
		if (result > 0)
			CHECK(memcmp(slice.data(), plain.data() + range.offset, result) == 0);
		CHECK(disk->reads.size() == 1);
	}
}
#endif

// decmpfs (HFS+ compression) data is read from the parent reader in large pieces, not 512 bytes at a time
static void testHFSZlibReaderReadsLargePieces()
{
	const uint32_t RUN = 64*1024;
	const int runs = 4;
	const uint64_t size = runs * RUN - 1000; // the last run is a short one
	std::vector<uint8_t> plain(size);
	std::mt19937 gen(4242);
	for (size_t i = 0; i < plain.size(); i++)
		plain[i] = (i / RUN == 2) ? (gen() & 0xff) : (gen() & 0x07); // run 2 does not compress

	std::vector<std::vector<uint8_t>> stored;
	for (int i = 0; i < runs; i++)
	{
		const size_t length = std::min<uint64_t>(RUN, size - i * RUN);
		if (i == 2)
		{
			// Stored as is, after a marker byte
			std::vector<uint8_t> raw(1, 0xff);
			raw.insert(raw.end(), plain.begin() + i * RUN, plain.begin() + i * RUN + length);
			stored.push_back(raw);
		}
		else
		{
			uLongf zlen = compressBound(length);
			std::vector<uint8_t> z(zlen);
			CHECK(compress2(z.data(), &zlen, plain.data() + i * RUN, length, 6) == Z_OK);
			z.resize(zlen);
			CHECK(z.size() > 8000 && z.size() < RUN / 2);
			stored.push_back(z);
		}
	}

	// A table of (offset, length) of every run, then the runs; little endian
	std::vector<uint8_t> image(4 + 8 * (runs + 1));
	auto put32 = [&](size_t at, uint32_t v) { for (int b = 0; b < 4; b++) image[at + b] = (v >> (8 * b)) & 0xff; };
	put32(0, runs);
	for (int i = 0; i < runs; i++)
	{
		put32(4 + 8 * i, image.size());
		put32(8 + 8 * i, stored[i].size());
		image.insert(image.end(), stored[i].begin(), stored[i].end());
	}

	auto backing = std::make_shared<RecordingReader>(image);
	HFSZlibReader reader(backing, size);
	std::vector<uint8_t> buf(size);

	// Everything, in pieces smaller than a run: one read of the image per compressed run (and the table), and one
	// per piece in the run that is stored as is
	size_t pos = 0;
	while (pos < size)
	{
		const int32_t n = std::min({ uint64_t(10000), uint64_t(size - pos), uint64_t(RUN - pos % RUN) }); // reads do not cross runs
		CHECK(reader.read(buf.data() + pos, n, pos) == n);
		pos += n;
	}
	CHECK(buf == plain);
	CHECK(backing->reads.size() <= 2 + 2 * runs + 7);

	// Reads from the middle of a run, which skip forward in it, and back
	backing->reads.clear();
	for (size_t offset : { size_t(70000), size_t(3000), size_t(RUN + 100), size_t(5 * RUN / 2 + 3) , size_t(200000) })
	{
		CHECK(reader.read(buf.data(), 700, offset) == 700);
		CHECK(memcmp(buf.data(), plain.data() + offset, 700) == 0);
	}
	CHECK(backing->reads.size() <= 3 * runs);
}

static bool cached(CacheZone& zone, const char* tag, uint64_t block)
{
	uint8_t byte;
	return zone.get(tag, block, &byte, 0, 1) == 1;
}

// Storing a block that is cached already changes nothing, except that the block counts as used just now
static void testStoringACachedBlockOnlyTouchesIt()
{
	std::vector<uint8_t> block(CacheZone::BLOCK_SIZE, 0x5a);
	CacheZone zone(3);

	zone.store("f", 1, block.data(), block.size());
	zone.store("f", 2, block.data(), block.size());
	zone.store("f", 3, block.data(), block.size());
	zone.store("f", 1, block.data(), block.size());
	zone.store("f", 1, block.data(), block.size());
	CHECK(zone.size() == 3);

	// 2 is the least recently used block now
	zone.store("f", 4, block.data(), block.size());
	CHECK(zone.size() == 3);
	CHECK(!cached(zone, "f", 2));
	CHECK(cached(zone, "f", 1));
	CHECK(cached(zone, "f", 3));
	CHECK(cached(zone, "f", 4));

	// Reading a block counts as using it too
	CHECK(cached(zone, "f", 3));
	zone.store("g", 1, block.data(), block.size());
	CHECK(!cached(zone, "f", 1));
	CHECK(cached(zone, "f", 3));

	// Blocks of different files do not mix
	CHECK(cached(zone, "g", 1));
	CHECK(!cached(zone, "h", 1));
}

// A zone gives back what was stored, with a partial block padded by zeros
static void testStoredDataIsReturned()
{
	const std::vector<uint8_t> data = randomData(CacheZone::BLOCK_SIZE);
	CacheZone zone(10);
	uint8_t out[CacheZone::BLOCK_SIZE];

	zone.store("f", 7, data.data(), data.size());
	CHECK(zone.get("f", 7, out, 100, 1000) == 1000);
	CHECK(memcmp(out, data.data() + 100, 1000) == 0);
	CHECK(zone.get("f", 7, out, 4000, 1000) == 96);
	CHECK(memcmp(out, data.data() + 4000, 96) == 0);

	zone.store("f", 8, data.data(), 10);
	CHECK(zone.get("f", 8, out, 0, CacheZone::BLOCK_SIZE) == CacheZone::BLOCK_SIZE);
	CHECK(memcmp(out, data.data(), 10) == 0);
	CHECK(out[10] == 0 && out[CacheZone::BLOCK_SIZE - 1] == 0);
}

// Readers with the same tag share what is cached in a zone, readers with different tags do not
static void testReadersShareCacheByTag()
{
	const std::vector<uint8_t> data = randomData(100000);
	auto backing = std::make_shared<RecordingReader>(data);
	CacheZone zone(1000);
	std::vector<uint8_t> buf(data.size());

	CHECK(zone.tagId("a") == zone.tagId("a"));
	CHECK(zone.tagId("a") != zone.tagId("b"));

	CachedReader first(backing, &zone, "same");
	CHECK(first.read(buf.data(), int32_t(data.size()), 0) == int32_t(data.size()));
	CHECK(memcmp(buf.data(), data.data(), data.size()) == 0);
	CHECK(backing->reads.size() == 1);

	backing->reads.clear();
	CachedReader second(backing, &zone, "same");
	CHECK(second.read(buf.data(), int32_t(data.size()), 0) == int32_t(data.size()));
	CHECK(memcmp(buf.data(), data.data(), data.size()) == 0);
	CHECK(backing->reads.empty());

	CachedReader other(backing, &zone, "other");
	CHECK(other.read(buf.data(), int32_t(data.size()), 0) == int32_t(data.size()));
	CHECK(backing->reads.size() == 1);
}

int main()
{
	testPartialBlocksAreNotCached();
	testAdjacentBlocksAreMerged();
	testMergedReadsKeepAdvisedBoundaries();
	testCompressedRunsAreReadInLargePieces();
#ifdef COMPILE_WITH_LZFSE
	testLZFSEDecompressesRangesWithOneRead();
#endif
	testHFSZlibReaderReadsLargePieces();
	testStoringACachedBlockOnlyTouchesIt();
	testStoredDataIsReturned();
	testReadersShareCacheByTag();

	if (g_failures)
	{
		fprintf(stderr, "%d check(s) failed\n", g_failures);
		return 1;
	}
	printf("ok\n");
	return 0;
}
