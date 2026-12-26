/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * A UDIF image of the older form: no XML property list, the block tables are 'blkx' resources of a resource fork
 * that the koly block points to (fUDIFRsrcForkOffset, fUDIFRsrcForkLength), and the partition names are the
 * resource names.
 */
#include "DMGDisk.h"
#include "ResourceFork.h"
#include "be.h"
#include "exceptions.h"
#include "MemoryReader.h"
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

struct Res
{
	const char* type;
	int16_t id;
	std::string name;
	std::vector<uint8_t> data;
};

static void put16(std::vector<uint8_t>& v, uint32_t x) { v.push_back(x >> 8); v.push_back(x); }
static void put32(std::vector<uint8_t>& v, uint32_t x) { put16(v, x >> 16); put16(v, x); }
static void set16(std::vector<uint8_t>& v, size_t at, uint16_t x) { v.at(at) = x >> 8; v.at(at + 1) = x; }
static void set32(std::vector<uint8_t>& v, size_t at, uint32_t x) { set16(v, at, x >> 16); set16(v, at + 2, x); }
static uint32_t get32(const std::vector<uint8_t>& v, size_t at)
{
	return uint32_t(v.at(at)) << 24 | uint32_t(v.at(at + 1)) << 16 |
		uint32_t(v.at(at + 2)) << 8 | v.at(at + 3);
}

// Inside Macintosh: More Macintosh Toolbox, 1-121: header, resource data, map (type list, reference lists, names).
// Each entry of `resources` has a type of its own.
static std::vector<uint8_t> resourceFork(const std::vector<Res>& resources)
{
	std::vector<uint8_t> data, types, references, names;

	put16(types, resources.size() - 1);
	const size_t referencesAt = 2 + 8 * resources.size();
	for (const Res& r : resources)
	{
		types.insert(types.end(), r.type, r.type + 4);
		put16(types, 0);
		put16(types, referencesAt + references.size());
		put16(references, uint16_t(r.id));
		put16(references, r.name.empty() ? 0xffff : names.size());
		put32(references, 0x50000000u | data.size()); // with resource attributes set
		put32(references, 0);
		if (!r.name.empty())
		{
			names.push_back(r.name.size());
			names.insert(names.end(), r.name.begin(), r.name.end());
		}
		put32(data, r.data.size());
		data.insert(data.end(), r.data.begin(), r.data.end());
	}

	std::vector<uint8_t> map(16 + 4 + 2 + 2, 0);
	put16(map, 28);
	put16(map, 28 + types.size() + references.size());
	map.insert(map.end(), types.begin(), types.end());
	map.insert(map.end(), references.begin(), references.end());
	map.insert(map.end(), names.begin(), names.end());

	std::vector<uint8_t> fork;
	put32(fork, 256);
	put32(fork, 256 + data.size());
	put32(fork, data.size());
	put32(fork, map.size());
	fork.resize(256, 0);
	fork.insert(fork.end(), data.begin(), data.end());
	fork.insert(fork.end(), map.begin(), map.end());
	return fork;
}

static bool readsAs(const std::shared_ptr<Reader>& reader, const std::vector<uint8_t>& expected)
{
	if (!reader || reader->length() != expected.size())
		return false;
	std::vector<uint8_t> actual(expected.size());
	return reader->read(actual.data(), actual.size(), 0) == int32_t(actual.size()) && actual == expected;
}

static int checkResourceForkCompatibility()
{
	int failures = 0;
	const uint32_t text = 0x54455854;
	const std::vector<uint8_t> duplicate = resourceFork({
		{ "TEXT", 7, "first", { 'o', 'n', 'e' } },
		{ "TEXT", 7, "second", { 't', 'w', 'o' } }
	});
	ResourceFork duplicates(std::make_shared<MemoryReader>(duplicate));
	if (!readsAs(duplicates.getResource(text, 7), { 'o', 'n', 'e' }))
	{
		fprintf(stderr, "FAIL duplicate resource did not keep the first entry\n");
		++failures;
	}

	auto deferredError = [&](std::vector<uint8_t> fork, bool badName, const char* description) {
		const size_t typeList = get32(fork, 4) + 28;
		const size_t reference = typeList + 10;
		if (badName)
			set16(fork, reference + 2, 0xfffe);
		else
			set32(fork, reference + 4, 0x00ffffff);
		try
		{
			ResourceFork resources(std::make_shared<MemoryReader>(fork));
			try
			{
				resources.getResource(text, 1);
				fprintf(stderr, "FAIL %s was accepted when requested\n", description);
				++failures;
			}
			catch (const io_error&)
			{
			}
		}
		catch (const std::exception& error)
		{
			fprintf(stderr, "FAIL %s rejected the whole fork: %s\n", description, error.what());
			++failures;
		}
	};
	deferredError(resourceFork({ { "TEXT", 1, "", { 'x' } } }), false, "bad resource data");
	deferredError(resourceFork({ { "TEXT", 1, "name", { 'x' } } }), true, "bad resource name");
	return failures;
}

int main()
{
	std::vector<uint8_t> file(8 * 512, 0);
	for (size_t i = 0; i < file.size(); i++)
		file[i] = uint8_t(i * 7);
	const std::vector<uint8_t> content = file;

	std::vector<uint8_t> blkx(sizeof(BLKXTable) + 2 * sizeof(BLKXRun), 0);
	BLKXTable* table = reinterpret_cast<BLKXTable*>(blkx.data());
	table->fUDIFBlocksSignature = htobe32(0x6d697368);
	table->infoVersion = htobe32(1);
	table->sectorCount = htobe64(8);
	table->blocksRunCount = htobe32(2);
	table->runs[0].type = htobe32(uint32_t(RunType::Raw));
	table->runs[0].sectorCount = htobe64(8);
	table->runs[0].compLength = htobe64(content.size());
	table->runs[1].type = htobe32(uint32_t(RunType::Terminator));
	table->runs[1].sectorStart = htobe64(8);

	const std::vector<uint8_t> fork = resourceFork({ { "blkx", 0, "Single Volume (Apple_HFS : 0)", blkx },
		{ "TEXT", -1, "", { 'h', 'i' } }, { "TEXT", -1, "duplicate", { 'n', 'o' } } });

	UDIFResourceFile koly;
	memset(&koly, 0, sizeof(koly));
	koly.fUDIFSignature = htobe32(UDIF_SIGNATURE);
	koly.fUDIFVersion = htobe32(4);
	koly.fUDIFHeaderSize = htobe32(512);
	koly.fUDIFDataForkLength = htobe64(file.size());
	koly.fUDIFRsrcForkOffset = htobe64(file.size());
	koly.fUDIFRsrcForkLength = htobe64(fork.size());
	koly.fUDIFSectorCount = htobe64(8);
	file.insert(file.end(), fork.begin(), fork.end());
	file.resize(file.size() + 512, 0);
	memcpy(&file[file.size() - 512], &koly, sizeof(koly));

	int failures = 0;
	failures += checkResourceForkCompatibility();
	try
	{
		DMGDisk disk(std::make_shared<MemoryReader>(file.data(), file.size()));
		const auto& parts = disk.partitions();
		if (parts.size() != 1 || parts[0].name != "Single Volume" || parts[0].type != "Apple_HFS" || parts[0].size != 8 * 512)
		{
			fprintf(stderr, "FAIL: %zu partitions, or not the one of the blkx resource\n", parts.size());
			return 1;
		}
		std::vector<uint8_t> read(content.size());
		if (disk.readerForPartition(0)->read(read.data(), read.size(), 0) != int32_t(read.size()) || read != content)
		{
			fprintf(stderr, "FAIL: the partition does not read back\n");
			failures++;
		}
		std::vector<uint8_t> text;
		if (!disk.resource("TEXT", -1, text) || text != std::vector<uint8_t>{ 'h', 'i' })
		{
			fprintf(stderr, "FAIL: resource TEXT -1\n");
			failures++;
		}
	}
	catch (const std::exception& e)
	{
		fprintf(stderr, "FAIL: %s\n", e.what());
		return 1;
	}
	if (!failures)
		printf("ok image with a resource fork and no property list\n");
	return failures;
}
