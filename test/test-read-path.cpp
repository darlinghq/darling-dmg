/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * Read path of the cached readers: how many reads reach the backing reader, and what the cache keeps.
 */
#include "CacheZone.h"
#include "CachedReader.h"
#include "MemoryReader.h"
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

int main()
{
	testPartialBlocksAreNotCached();
	testAdjacentBlocksAreMerged();
	testMergedReadsKeepAdvisedBoundaries();

	if (g_failures)
	{
		fprintf(stderr, "%d check(s) failed\n", g_failures);
		return 1;
	}
	printf("ok\n");
	return 0;
}
