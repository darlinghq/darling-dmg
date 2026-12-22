// SPDX-License-Identifier: GPL-3.0-or-later

// B-trees whose sizes and offsets would lead a reader outside a node, or to the
// wrong node. Build with -fsanitize=address,undefined to see such reads. An
// argument runs one case only.

#include "CacheZone.h"
#include "HFSBTree.h"
#include "HFSBTreeNode.h"
#include "exceptions.h"
#include "hfs-btree-image.h"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
constexpr uint16_t NodeSize = 512;

struct Record
{
	uint16_t offset;
	uint16_t keyLength;
};

// Node 0 is the header, node 1 the root, node 2 a leaf without records.
struct Tree
{
	uint16_t nodeSize = NodeSize;
	NodeKind rootKind = NodeKind::kBTIndexNode;
	uint16_t recordCount = 1;
	Record record = {14, 6};

	std::vector<uint8_t> build() const
	{
		std::vector<uint8_t> tree(3 * std::max<size_t>(nodeSize, NodeSize));

		tree[8] = uint8_t(NodeKind::kBTHeaderNode);
		uint8_t* header = &tree[sizeof(BTNodeDescriptor)];
		put16(header + offsetof(BTHeaderRec, nodeSize), nodeSize);
		put32(header + offsetof(BTHeaderRec, rootNode), 1);
		if (nodeSize < 256)
			return tree; // no room for nodes after the header

		// Nodes of the size in the header, sound or not, so that only the header can tell
		uint8_t* root = &tree[nodeSize];
		root[8] = uint8_t(rootKind);
		put16(root + 10, recordCount);
		put16(root + nodeSize - 2, record.offset);
		if (record.offset + 2 <= nodeSize)
			put16(root + record.offset, record.keyLength);
		if (record.offset + 2 + record.keyLength + 4 <= nodeSize)
			put32(root + record.offset + 2 + record.keyLength, 2);

		tree[2 * nodeSize + 8] = uint8_t(NodeKind::kBTLeafNode);
		return tree;
	}
};

int allRecords(const HFSBTree::Key*, const HFSBTree::Key*)
{
	return -1;
}

// Looks up a key, then reads the records of the node which was found
void walk(const Tree& shape, const std::string& name)
{
	CacheZone zone(64);
	HFSBTree tree(std::make_shared<MemoryFork>(shape.build()), &zone, name.c_str());

	alignas(HFSBTree::Key) char key[3] = {0, 1, 'z'};
	auto node = tree.findLeafNode(reinterpret_cast<HFSBTree::Key*>(key), allRecords);
	if (!node)
		throw std::logic_error("no node found");
	for (int i = 0; i < node->recordCount(); i++)
	{
		volatile char first = *node->getRecordData<char>(i);
		(void) first;
	}
}

// A reader of any size which holds empty leaf nodes and notes where it was read
class FarReader : public Reader
{
public:
	int32_t read(void* buf, int32_t count, uint64_t offset) override
	{
		lastOffset = offset;
		std::memset(buf, 0, count);
		static_cast<uint8_t*>(buf)[8] = uint8_t(NodeKind::kBTLeafNode);
		return count;
	}
	uint64_t length() override { return uint64_t(1) << 48; }
	uint64_t lastOffset = 0;
};
}

int main(int argc, char** argv)
{
	int failures = 0, run = 0;
	const auto wanted = [&](const std::string& name) {
		if (argc > 1 && name != argv[1])
			return false;
		++run;
		return true;
	};
	// refusal: the message wanted of an unsound tree, or nullptr for any
	const auto check = [&](const std::string& name, const Tree& shape, bool sound, const char* refusal) {
		if (!wanted(name))
			return;
		std::string outcome = "accepted";
		try
		{
			walk(shape, name);
		}
		catch (const io_error& e)
		{
			outcome = std::string("refused: ") + e.what();
		}
		const bool ok = sound ? outcome == "accepted"
				: outcome != "accepted" && (!refusal || outcome == std::string("refused: ") + refusal);
		std::fprintf(stderr, "%s %s: %s\n", ok ? "ok  " : "FAIL", name.c_str(), outcome.c_str());
		failures += !ok;
	};
	const auto expect = [&](const std::string& name, const Tree& shape, bool sound) {
		check(name, shape, sound, nullptr);
	};

	for (uint16_t size : {512, 4096, 32768})
	{
		Tree tree;
		tree.nodeSize = size;
		expect("node-size-" + std::to_string(size), tree, true);
	}
	for (uint16_t size : {0, 8, 256, 1000, 1023, 1536, 49152})
	{
		Tree tree;
		tree.nodeSize = size;
		const std::string message = "Invalid BTree node size: " + std::to_string(size);
		check("node-size-" + std::to_string(size), tree, false, message.c_str());
	}

	expect("sound-records", Tree(), true);
	{
		Tree tree;
		// The lookup halves the count: the offset of record 257 would be just before the node
		tree.recordCount = 514;
		expect("record-count", tree, false);
	}
	{
		Tree tree;
		tree.recordCount = 0; // the one offset is that of the free space
		expect("empty-index-node", tree, false);
	}
	{
		Tree tree;
		tree.record.offset = 0xfff0;
		expect("record-offset", tree, false);
	}
	{
		Tree tree;
		tree.rootKind = NodeKind::kBTLeafNode;
		tree.record.offset = NodeSize - 1;
		expect("record-offset-at-end", tree, false);
	}
	{
		Tree tree;
		tree.rootKind = NodeKind::kBTLeafNode;
		tree.record.keyLength = 0xfff0;
		expect("key-length", tree, false);
	}
	{
		Tree tree;
		tree.record = {500, 8}; // the node number would end two bytes past the node
		expect("child-number", tree, false);
	}

	if (wanted("far-node"))
	{
		auto reader = std::make_shared<FarReader>();
		const uint32_t index = 0x800001; // 512 bytes times this is above 4 GB
		HFSBTreeNode node(reader, index, NodeSize);
		const bool ok = reader->lastOffset == uint64_t(NodeSize) * index;
		std::fprintf(stderr, "%s far-node: read at offset %llu\n", ok ? "ok  " : "FAIL",
				static_cast<unsigned long long>(reader->lastOffset));
		failures += !ok;
	}

	return failures || !run ? 1 : 0;
}
