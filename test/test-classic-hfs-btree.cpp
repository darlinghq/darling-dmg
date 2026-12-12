// SPDX-License-Identifier: GPL-3.0-or-later

#include "ClassicHFSBTree.h"
#include "MemoryReader.h"
#include "exceptions.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <utility>
#include <vector>

using ClassicHFS::BTree;
using ClassicHFS::Bytes;

namespace
{
using Node = std::array<uint8_t, 512>;
using Record = std::vector<uint8_t>;

int failures = 0;

void check(bool condition, const char* message)
{
	if (!condition)
	{
		std::fprintf(stderr, "%s\n", message);
		++failures;
	}
}

void put16(uint8_t* bytes, uint16_t value)
{
	bytes[0] = uint8_t(value >> 8);
	bytes[1] = uint8_t(value);
}

void put32(uint8_t* bytes, uint32_t value)
{
	put16(bytes, uint16_t(value >> 16));
	put16(bytes + 2, uint16_t(value));
}

uint32_t prefix(Bytes key)
{
	if (key.size < 4)
		throw io_error("Short test key");
	return (uint32_t(key.data[0]) << 24) | (uint32_t(key.data[1]) << 16) |
			(uint32_t(key.data[2]) << 8) | uint32_t(key.data[3]);
}

Node node(uint8_t kind, uint8_t height, uint32_t next, uint32_t back, const std::vector<Record>& records)
{
	Node bytes{};
	put32(bytes.data(), next);
	put32(bytes.data() + 4, back);
	bytes[8] = kind;
	bytes[9] = height;
	put16(bytes.data() + 10, records.size());
	size_t offset = 14;
	size_t slot = 510;
	for (const auto& record : records)
	{
		put16(bytes.data() + slot, offset);
		std::copy(record.begin(), record.end(), bytes.begin() + offset);
		offset += record.size();
		slot -= 2;
	}
	put16(bytes.data() + slot, offset);
	return bytes;
}

Node header(uint16_t depth, uint32_t root, uint32_t leafRecords, uint32_t firstLeaf, uint32_t lastLeaf,
		uint32_t totalNodes)
{
	Record info(106);
	put16(info.data(), depth);
	put32(info.data() + 2, root);
	put32(info.data() + 6, leafRecords);
	put32(info.data() + 10, firstLeaf);
	put32(info.data() + 14, lastLeaf);
	put16(info.data() + 18, 512);
	put16(info.data() + 20, 9);
	put32(info.data() + 22, totalNodes);
	Record map(256);
	map[0] = uint8_t(0xff << (8 - totalNodes));
	return node(1, 0, 0, 0, {info, Record(128), map});
}

Record pointer(uint32_t key, uint32_t child)
{
	Record bytes(14, 0xa5);
	bytes[0] = 4;
	put32(bytes.data() + 1, key);
	put32(bytes.data() + 10, child);
	return bytes;
}

Record value(uint32_t key, uint8_t marker, bool oddLength = false)
{
	Record bytes(8, 0xa5);
	bytes[0] = oddLength ? 5 : 4;
	put32(bytes.data() + 1, key);
	bytes[6] = 0x12;
	bytes[7] = marker;
	return bytes;
}

std::vector<Node> severalLeaves()
{
	return {
		header(2, 1, 8, 2, 6, 7),
		node(0, 2, 0, 0, {pointer(1, 2), pointer(4, 3), pointer(4, 4), pointer(8, 5), pointer(15, 6)}),
		node(0xff, 1, 3, 0, {value(1, 1), value(4, 2, true)}),
		node(0xff, 1, 4, 2, {value(4, 3)}),
		node(0xff, 1, 5, 3, {value(4, 4, true), value(6, 5)}),
		node(0xff, 1, 6, 4, {value(8, 6), value(15, 7)}),
		node(0xff, 1, 0, 5, {value(15, 8)})
	};
}

std::vector<uint8_t> imageBytes(const std::vector<Node>& nodes)
{
	std::vector<uint8_t> bytes;
	for (const auto& node : nodes)
		bytes.insert(bytes.end(), node.begin(), node.end());
	return bytes;
}

class CountingReader : public MemoryReader
{
public:
	explicit CountingReader(std::vector<uint8_t> data) : MemoryReader(std::move(data)) {}

	int32_t read(void* buf, int32_t count, uint64_t offset) override
	{
		reads.push_back(offset / 512);
		return MemoryReader::read(buf, count - (offset == shortReadAt), offset);
	}

	std::vector<uint64_t> reads;
	uint64_t shortReadAt = UINT64_MAX;
};

std::vector<uint8_t> lookup(const BTree& tree, uint32_t target, bool firstOnly = false)
{
	std::vector<uint8_t> output;
	tree.visitPrefix(target, prefix, [&](Bytes key, Bytes data) {
		check(prefix(key) == target, "Lookup returned a record for the wrong prefix");
		check(data.size == 2 && data.data[0] == 0x12, "Lookup used the wrong record payload offset");
		if (data.size == 2)
			output.push_back(data.data[1]);
		return !firstOnly;
	});
	return output;
}

void expectInvalid(std::vector<Node> nodes, const char* message, uint32_t target = 4)
{
	bool rejected = false;
	try
	{
		const BTree tree(std::make_shared<MemoryReader>(imageBytes(nodes)));
		lookup(tree, target);
	}
	catch (const io_error&)
	{
		rejected = true;
	}
	check(rejected, message);
}
}

int main()
{
	const BTree empty(std::make_shared<MemoryReader>(imageBytes({header(0, 0, 0, 0, 0, 1)})));
	check(lookup(empty, 4).empty(), "Lookup reported records in an empty tree");

	const auto oneLeaf = node(0xff, 1, 0, 0, {value(4, 2), Record(2), value(4, 3, true)});
	const BTree single(std::make_shared<MemoryReader>(imageBytes({header(1, 1, 2, 1, 1, 2), oneLeaf})));
	check(lookup(single, 4) == std::vector<uint8_t>({2, 3}), "Single-leaf lookup mishandled padding or a deleted record");

	const auto disk = std::make_shared<CountingReader>(imageBytes(severalLeaves()));
	const BTree tree(disk);
	check(lookup(tree, 4) == std::vector<uint8_t>({2, 3, 4}), "Equal index separators skipped matching records");
	check(lookup(tree, 0).empty(), "Lookup below the first prefix returned a record");
	check(lookup(tree, 17).empty(), "Lookup above the last prefix returned a record");

	disk->reads.clear();
	check(lookup(tree, 4, true) == std::vector<uint8_t>({2}), "Visitor did not stop after the first match");
	check(disk->reads == std::vector<uint64_t>({1, 2}), "Early visitor exit still read further nodes");
	disk->reads.clear();
	check(lookup(tree, 15) == std::vector<uint8_t>({7, 8}), "Late prefix lookup returned the wrong data");
	check(disk->reads == std::vector<uint64_t>({1, 5, 6}), "Late prefix lookup did not start at the index-selected leaf");

	auto malformed = severalLeaves();
	put16(malformed[2].data() + 508, 511);
	expectInvalid(malformed, "Accepted a record that overlaps the offset table");
	malformed = severalLeaves();
	put32(malformed[1].data() + 24, 7);
	expectInvalid(malformed, "Accepted an out-of-range child node");
	malformed = severalLeaves();
	put32(malformed[3].data() + 4, 0);
	expectInvalid(malformed, "Accepted an invalid leaf backlink");
	malformed = severalLeaves();
	malformed[4] = node(0xff, 1, 5, 5, {value(6, 4)});
	malformed[5] = node(0xff, 1, 4, 4, {value(6, 5)});
	expectInvalid(malformed, "Accepted a cycle in the leaf chain", 7);

	disk->shortReadAt = 2 * 512;
	bool rejected = false;
	try
	{
		lookup(tree, 4);
	}
	catch (const io_error&)
	{
		rejected = true;
	}
	check(rejected, "Accepted a short leaf read");
	return failures ? 1 : 0;
}
