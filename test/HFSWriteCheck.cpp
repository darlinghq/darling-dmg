// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "HFSWriteCheck.h"
#include "unichar.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
#include <vector>

namespace
{
using Bytes = std::vector<uint8_t>;
using Record = std::pair<Bytes, Bytes>;
using Records = std::vector<Record>;

void require(bool condition, const char* message)
{
	if (!condition)
		throw std::runtime_error(message);
}

uint64_t number(const Bytes& data, size_t offset, size_t size)
{
	require(offset <= data.size() && size <= data.size() - offset, "field outside record");
	uint64_t result = 0;
	for (size_t i = 0; i < size; ++i)
		result = result * 256 + data[offset + i];
	return result;
}

uint16_t u16(const Bytes& data, size_t offset) { return number(data, offset, 2); }
uint32_t u32(const Bytes& data, size_t offset) { return number(data, offset, 4); }

bool set(const Bytes& data, uint32_t i)
{
	require(i / 8 < data.size(), "bit outside map");
	return data[i / 8] & (128 >> (i % 8));
}

Bytes read(Reader& image, uint64_t offset, uint32_t size)
{
	require(size <= INT32_MAX && offset <= image.length() && size <= image.length() - offset,
		"read outside disk");
	Bytes result(size);
	require(image.read(result.data(), size, offset) == int32_t(size), "short disk read");
	return result;
}

std::vector<uint16_t> name(const Bytes& key, size_t place, bool folded)
{
	const uint16_t length = u16(key, place);
	require(key.size() == place + 2 + 2U * length, "invalid name length");
	std::vector<uint16_t> units;
	for (size_t i = 0; i < length; ++i)
	{
		uint16_t ch = u16(key, place + 2 + i * 2);
		if (folded)
		{
			ch = foldHFSPlus(ch);
			if (!ch)
				continue;
		}
		units.push_back(ch);
	}
	return units;
}

struct Fork
{
	uint64_t length;
	uint32_t expected, covered = 0;
	std::vector<std::pair<uint32_t, uint32_t>> extents;

	Fork(uint64_t length, uint32_t expected) : length(length), expected(expected) {}
};

class Check
{
public:
	Check(Reader& image, uint64_t offset, uint64_t size)
		: image(image), offset(offset), size(size), header(read(image, offset + 1024, 512)),
		  blockSize(u32(header, 40)), blocks(u32(header, 44))
	{
		require(size >= 1536 && (u16(header, 0) == 0x482b || u16(header, 0) == 0x4858), "missing HFS+ header");
		require(header == read(image, offset + size - 1024, 512), "alternate header differs");
		require((u32(header, 4) & 0xa900) == 0x0100, "volume header is dirty, locked or journaled");
		require(blockSize >= 512 && !(blockSize & (blockSize - 1)) &&
			uint64_t(blocks) * blockSize == size && blocks <= 1073741824, "invalid volume geometry");
		used.resize((uint64_t(blocks) + 7) / 8);
		const uint32_t last = (1024 + blockSize - 1) / blockSize;
		claim(0, (1536 + blockSize - 1) / blockSize);
		claim(blocks - last, last);
	}
	void run();
private:
	void claim(uint32_t begin, uint32_t count)
	{
		require(begin < blocks && count <= blocks - begin, "extent outside volume");
		for (uint32_t i = begin; i < begin + count; ++i)
		{
			require(!set(used, i), "overlapping extents");
			used[i / 8] |= 128 >> (i % 8);
		}
		assigned += count;
	}

	void addExtents(Fork& fork, const Bytes& record, size_t start)
	{
		bool ended = false;
		for (size_t i = 0; i < 8; ++i)
		{
			const uint32_t block = u32(record, start + 8 * i), count = u32(record, start + 8 * i + 4);
			if (!count)
			{
				require(!block, "nonzero empty extent");
				ended = true;
				continue;
			}
			require(!ended && block && count <= fork.expected - fork.covered, "invalid extent descriptor");
			claim(block, count);
			fork.covered += count;
			fork.extents.emplace_back(block, count);
		}
	}

	Fork file(const Bytes& record, size_t at)
	{
		Fork fork(number(record, at, 8), u32(record, at + 12));
		require(fork.length <= uint64_t(fork.expected) * blockSize && fork.expected <= blocks, "invalid fork size");
		addExtents(fork, record, at + 16);
		return fork;
	}

	Bytes contents(const Fork& fork, uint64_t at, size_t size)
	{
		require(fork.covered == fork.expected && at <= fork.length && size <= fork.length - at &&
			uint64_t(size) <= 128 * 1024 * 1024, "invalid fork read");
		Bytes result(size);
		size_t done = 0;
		for (const auto& extent : fork.extents)
		{
			if (done == size)
				break;
			const uint64_t bytes = uint64_t(extent.second) * blockSize;
			if (at >= bytes)
			{
				at -= bytes;
				continue;
			}
			const size_t amount = std::min<uint64_t>(size - done, bytes - at);
			const uint64_t start = offset + extent.first * uint64_t(blockSize) + at;
			require(image.read(result.data() + done, amount, start) == int32_t(amount), "short fork read");
			done += amount;
			at = 0;
		}
		require(done == size, "fork missing extents");
		return result;
	}

	using Less = std::function<bool(const Bytes&, const Bytes&)>;
	Records tree(const Fork& fork, const Less& less);

	Reader& image;
	const uint64_t offset, size;
	const Bytes header;
	const uint32_t blockSize, blocks;
	Bytes used;
	uint32_t assigned = 0;
};

Records Check::tree(const Fork& fork, const Less& less)
{
	// TN1150. Parse on-disk node descriptors and record offset tables directly.
	const auto prefix = contents(fork, 0, 120);
	const uint16_t nodeSize = u16(prefix, 32);
	require(nodeSize >= 512 && !(nodeSize & (nodeSize - 1)), "invalid node size");
	const uint32_t total = u32(prefix, 36), free = u32(prefix, 40);
	require(total && free < total && uint64_t(total) * nodeSize == fork.length &&
		fork.length <= 256 * 1024 * 1024, "invalid node count");
	auto getNode = [&](uint32_t i) {
		require(i < total, "node outside B-tree");
		return contents(fork, uint64_t(i) * nodeSize, nodeSize);
	};
	auto records = [&](const Bytes& node) {
		const uint16_t count = u16(node, 10);
		const size_t table = nodeSize - (size_t(count) + 1) * 2;
		require(count && count <= (nodeSize - 16) / 2 && u16(node, nodeSize - 2) == 14, "bad record table");
		std::vector<Bytes> result;
		size_t start = 14;
		for (size_t i = 0; i < count; ++i)
		{
			const auto end = u16(node, nodeSize - 2 * (i + 2));
			require(start < end && end <= table && !(end & 1), "record outside node");
			result.emplace_back(node.begin() + start, node.begin() + end);
			start = end;
		}
		return result;
	};

	const auto first = getNode(0);
	const auto head = records(first);
	require(first[8] == 1 && first[9] == 0 && !u32(first, 4) && head.size() == 3 &&
		head[0].size() == 106 && head[1].size() == 128 && head[2].size() == nodeSize - 256, "bad header records");
	Bytes map = head[2];
	std::vector<bool> seen(total);
	seen[0] = true;
	uint32_t seenCount = 1;
	uint32_t link = u32(first, 0);
	while (link)
	{
		require(link < total && !seen[link] && map.size() * 8 < total, "map node loop");
		seen[link] = true;
		++seenCount;
		const auto node = getNode(link);
		const auto values = records(node);
		require(node[8] == 2 && node[9] == 0 && !u32(node, 4) &&
			values.size() == 1 && values[0].size() == nodeSize - 20, "bad map record");
		map.insert(map.end(), values[0].begin(), values[0].end());
		link = u32(node, 0);
	}
	require(map.size() * 8 >= total, "map does not cover tree");
	Records leaves;
	std::array<uint32_t, 33> left{}, next{}, right{};
	std::function<Bytes(uint32_t, uint16_t)> walk = [&](uint32_t index, uint16_t height) {
		require(index && index < total && height && height <= 32 && !seen[index], "invalid node reference");
		seen[index] = true;
		++seenCount;
		const auto node = getNode(index);
		const auto rows = records(node);
		require(node[9] == height && node[8] == (height == 1 ? 255 : 0), "invalid node height");
		require(u32(node, 4) == right[height] && (!right[height] || next[height] == index), "broken sibling link");
		if (!left[height])
			left[height] = index;
		right[height] = index;
		next[height] = u32(node, 0);
		Bytes firstKey, previous;
		for (const auto& row : rows)
		{
			const size_t width = u16(row, 0) + 2;
			require(width > 2 && width < row.size() && width - 2 <= u16(prefix, 34) &&
				!(width & 1), "invalid key field");
			Bytes key(row.begin(), row.begin() + width);
			require(previous.empty() || less(previous, key), "keys out of order");
			if (firstKey.empty())
				firstKey = key;
			previous = key;
			if (height > 1)
			{
				require(width + 4 == row.size() && walk(u32(row, width), height - 1) == key,
					"bad separator key");
			}
			else
			{
				require(leaves.empty() || less(leaves.back().first, key), "leaf keys out of order");
				leaves.emplace_back(std::move(key), Bytes(row.begin() + width, row.end()));
			}
		}
		return firstKey;
	};
	const uint32_t root = u32(prefix, 16);
	if (root)
		walk(root, u16(prefix, 14));
	else
		require(!u16(prefix, 14), "empty tree has depth");
	for (uint32_t n : next)
		require(!n, "last sibling has forward link");
	require(left[1] == u32(prefix, 24) && right[1] == u32(prefix, 28) &&
		leaves.size() == u32(prefix, 20) && seenCount + free == total, "incorrect tree counts");
	for (size_t i = 0; i < map.size() * 8; ++i)
		require(set(map, i) == (i < total && seen[i]), "B-tree bitmap differs from reachable nodes");
	return leaves;
}

void Check::run()
{
	Fork allocation = file(header, 112);
	const Fork overflow = file(header, 192);
	Fork catalog = file(header, 272);
	Fork attrs = file(header, 352);
	require(!number(header, 432, 8) && !u32(header, 444), "unexpected startup fork");

	using ExtentKey = std::tuple<uint32_t, uint8_t, uint32_t>;
	auto extKey = [](const Bytes& key) {
		require(key.size() == 12 && !key[3] && (key[2] == 0 || key[2] == 255), "bad extent key");
		return ExtentKey(u32(key, 4), key[2], u32(key, 8));
	};
	std::map<ExtentKey, Bytes> extra;
	for (auto& row : tree(overflow, [&](const Bytes& a, const Bytes& b) { return extKey(a) < extKey(b); }))
		extra.emplace(extKey(row.first), std::move(row.second));
	const auto complete = [&](Fork& fork, uint32_t id, uint8_t kind) {
		while (fork.covered < fork.expected)
		{
			const auto it = extra.find(ExtentKey(id, kind, fork.covered));
			require(it != extra.end() && it->second.size() == 64, "missing overflow extent");
			const uint32_t prior = fork.covered;
			addExtents(fork, it->second, 0);
			require(fork.covered > prior, "empty overflow extent");
			extra.erase(it);
		}
	};
	complete(allocation, 6, 0);
	complete(catalog, 4, 0);
	complete(attrs, 8, 0);

	const bool binary = u16(header, 0) == 0x4858;
	auto catKey = [&](const Bytes& key) { return std::make_pair(u32(key, 2), name(key, 6, !binary)); };
	const Records entries = tree(catalog, [&](const Bytes& a, const Bytes& b) { return catKey(a) < catKey(b); });
	struct File
	{
		uint32_t parent, valence, folderCount, flags;
		bool folder;
		std::vector<uint16_t> spelling;
	};
	std::map<uint32_t, File> files;
	std::map<uint32_t, std::tuple<uint32_t, uint16_t, std::vector<uint16_t>>> threads;
	std::map<uint32_t, uint32_t> valences, folderCounts;
	uint32_t fileCount = 0, folderCount = 0;
	for (const auto& row : entries)
	{
		const auto& key = row.first;
		const auto& value = row.second;
		const auto parent = u32(key, 2);
		const auto spelling = name(key, 6, false);
		const uint16_t type = u16(value, 0);
		if (type == 3 || type == 4)
		{
			require(spelling.empty() && !u16(value, 2), "bad catalog thread");
			require(threads.emplace(parent, std::make_tuple(u32(value, 4), type, name(value, 8, false))).second,
				"duplicate catalog thread");
			continue;
		}
		const bool folder = type == 1;
		require((folder && value.size() == 88) || (type == 2 && value.size() == 248), "bad catalog entry");
		const uint32_t id = u32(value, 8);
		require(!spelling.empty() && id < u32(header, 64) &&
			files.emplace(id, File{parent, u32(value, 4), u32(value, 84), u16(value, 2), folder, spelling}).second,
			"bad catalog ID");
		if (id == 2)
		{
			require(folder && parent == 1, "bad root folder");
			continue;
		}
		++valences[parent];
		if (folder)
		{
			++folderCount;
			++folderCounts[parent];
			continue;
		}
		++fileCount;
		for (const auto kind : {uint8_t(0), uint8_t(255)})
		{
			auto data = file(value, kind ? 168 : 88);
			complete(data, id, kind);
		}
	}
	require(extra.empty() && files.count(2) && files.size() == threads.size() &&
		fileCount == u32(header, 32) && folderCount == u32(header, 36), "incorrect volume counts");
	std::set<uint32_t> connected{2};
	for (const auto& pair : files)
	{
		const auto id = pair.first;
		std::set<uint32_t> traversed;
		for (uint32_t current = id; !connected.count(current);)
		{
			const auto walk = files.find(current);
			require(walk != files.end() && traversed.insert(current).second, "catalog ancestry is disconnected");
			current = walk->second.parent;
		}
		connected.insert(traversed.begin(), traversed.end());
		const File& entry = pair.second;
		require(!entry.folder || (entry.valence == valences[id] && (!binary || entry.folderCount == folderCounts[id])),
			"incorrect directory valence");
		require(id == 2 || (files.count(entry.parent) && files.at(entry.parent).folder), "missing parent");
		const auto thread = threads.find(id);
		require(thread != threads.end() && thread->second ==
			std::make_tuple(entry.parent, uint16_t(entry.folder ? 3 : 4), entry.spelling), "thread does not match entry");
	}

	using AttributeKey = std::tuple<uint32_t, std::vector<uint16_t>, uint32_t>;
	auto attributeKey = [](const Bytes& key) {
		require(!u16(key, 2), "bad attribute key");
		return AttributeKey(u32(key, 4), name(key, 12, false), u32(key, 8));
	};
	std::set<uint32_t> hasAttrs;
	AttributeKey last;
	Fork attr(0, 0);
	for (const auto& row : tree(attrs, [&](const Bytes& a, const Bytes& b) { return attributeKey(a) < attributeKey(b); }))
	{
		const auto key = attributeKey(row.first);
		const auto& data = row.second;
		const uint32_t start = std::get<2>(key), type = u32(data, 0);
		const uint32_t id = std::get<0>(key);
		require(files.count(id) && !std::get<1>(key).empty(), "attribute without owner");
		hasAttrs.insert(id);
		if (start)
		{
			require(type == 0x30 && data.size() == 72 && start == attr.covered &&
				id == std::get<0>(last) && std::get<1>(key) == std::get<1>(last), "bad attribute continuation");
			addExtents(attr, data, 8);
			continue;
		}
		require(attr.covered == attr.expected, "attribute fork has missing extents");
		last = key;
		if (type == 0x10)
			require(data.size() >= 16ULL + u32(data, 12) && data.size() <= 17ULL + u32(data, 12), "bad inline attribute");
		else
		{
			require(type == 0x20 && data.size() == 88, "bad attribute fork");
			attr = file(data, 8);
		}
	}
	require(attr.covered == attr.expected, "attribute fork has missing extents");
	for (const auto& pair : files)
		require(bool(pair.second.flags & 4) == bool(hasAttrs.count(pair.first)), "bad catalog attribute flag");

	const auto bitmap = contents(allocation, 0, used.size());
	require(bitmap == used && blocks - assigned == u32(header, 48) && u32(header, 52) < blocks,
		"volume bitmap or free space count disagrees with extents");
}
}

void checkHFSImage(Reader& image, uint64_t start, uint64_t length)
{
	require(start <= image.length() && length <= image.length() - start && length >= 1536, "volume outside disk");
	Check(image, start, length).run();
}

#ifdef HFS_WRITE_CHECK_MAIN
#include "FileReader.h"
#include <iostream>

int main(int argc, char** argv)
{
	try
	{
		require(argc == 2 || argc == 4, "usage: HFSWriteCheck image [offset length]");
		FileReader disk(argv[1]);
		checkHFSImage(disk, argc == 4 ? std::stoull(argv[2]) : 0, argc == 4 ? std::stoull(argv[3]) : disk.length());
		return 0;
	}
	catch (const std::exception& e)
	{
		std::cerr << e.what() << '\n';
		return 1;
	}
}
#endif
