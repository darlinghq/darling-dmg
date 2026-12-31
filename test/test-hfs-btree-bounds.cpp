// SPDX-License-Identifier: GPL-3.0-or-later

// B-trees whose sizes and offsets would lead a reader outside a node, to the
// wrong node, or round in circles. Build with -fsanitize=address,undefined to see such reads. An
// argument runs one case only.

#include "CacheZone.h"
#include "HFSAttributeBTree.h"
#include "HFSBTree.h"
#include "HFSBTreeNode.h"
#include "HFSCatalogBTree.h"
#include "HFSExtentsOverflowBTree.h"
#include "HFSVolume.h"
#include "exceptions.h"
#include "hfs-btree-image.h"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <functional>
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
	uint32_t child = 2;
	uint16_t depth = 2;

	std::vector<uint8_t> build() const
	{
		std::vector<uint8_t> tree(3 * std::max<size_t>(nodeSize, NodeSize));

		tree[8] = uint8_t(NodeKind::kBTHeaderNode);
		uint8_t* header = &tree[sizeof(BTNodeDescriptor)];
		put16(header + offsetof(BTHeaderRec, nodeSize), nodeSize);
		put32(header + offsetof(BTHeaderRec, rootNode), 1);
		put16(header + offsetof(BTHeaderRec, treeDepth), depth);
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
			put32(root + record.offset + 2 + record.keyLength, child);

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
		volatile char first = *node->getRecordData<char>(i, 1);
		(void) first;
	}
}

using Bytes = std::vector<uint8_t>;

// One more record for node 1, at the given offset, cut off where the offsets begin
void addRecord(Bytes& tree, const Bytes& record, uint16_t offset)
{
	uint8_t* root = &tree[NodeSize];
	const uint16_t count = root[11] + 1;
	put16(root + 10, count);
	for (size_t i = 0; i < record.size() && offset + i < NodeSize - 2 * count; i++)
		root[offset + i] = record[i];
	put16(root + NodeSize - 2 * count, offset);
}

// A tree whose root (node 1) holds one record. An index root has one leaf (node 2),
// which holds no record.
Bytes oneRecord(const Bytes& record, uint16_t offset = 14, bool index = false)
{
	Bytes tree(3 * NodeSize);
	tree[8] = uint8_t(NodeKind::kBTHeaderNode);
	uint8_t* header = &tree[sizeof(BTNodeDescriptor)];
	put16(header + offsetof(BTHeaderRec, nodeSize), NodeSize);
	put32(header + offsetof(BTHeaderRec, rootNode), 1);
	put16(header + offsetof(BTHeaderRec, treeDepth), index ? 2 : 1);

	tree[NodeSize + 8] = uint8_t(index ? NodeKind::kBTIndexNode : NodeKind::kBTLeafNode);
	addRecord(tree, record, offset);
	tree[2 * NodeSize + 8] = uint8_t(NodeKind::kBTLeafNode);
	return tree;
}

// A record of another folder or file (99) whose key length leads out of the node
Bytes damagedRecord(size_t numberAt)
{
	Bytes record(16);
	put16(&record[0], 0xfff0);
	put32(&record[numberAt], 99);
	return record;
}

// The key of the root folder "A", then data of a folder or file record (folder ID 2)
Bytes catalogRecord(uint16_t type, uint16_t nameLength = 1, uint16_t keyLength = 8)
{
	Bytes record(2 + keyLength + sizeof(HFSPlusCatalogFolder));
	put16(&record[0], keyLength);
	put32(&record[2], kHFSRootParentID);
	put16(&record[6], nameLength);
	put16(&record[8], 'A');
	put16(&record[2 + keyLength], type);
	put32(&record[2 + keyLength + 8], kHFSRootFolderID);
	return record;
}

// The inline attribute "x" of file 5 with the value "v"
Bytes attributeRecord(uint16_t nameLength = 1)
{
	Bytes record(16 + 16 + 2);
	put16(&record[0], 14);
	put32(&record[4], 5);
	put16(&record[12], nameLength);
	put16(&record[14], 'x');
	put32(&record[16], kHFSPlusAttrInlineData);
	put32(&record[16 + 12], 1);
	record[16 + 16] = 'v';
	return record;
}

// Two extents of the data fork of file 5
Bytes extentRecord()
{
	Bytes record(12 + 8 * sizeof(HFSPlusExtentDescriptor));
	put16(&record[0], 10);
	put32(&record[4], 5);
	for (int extent = 0; extent < 2; extent++)
	{
		put32(&record[12 + 8 * extent], 100 + extent);
		put32(&record[16 + 8 * extent], 1);
	}
	return record;
}

void require(bool condition)
{
	if (!condition)
		throw std::logic_error("wrong result");
}

// An HFS+ volume with no more than an empty extents tree
std::shared_ptr<HFSVolume> emptyVolume()
{
	Bytes image(5 * NodeSize);
	HFSPlusVolumeHeader header{};
	uint8_t* bytes = reinterpret_cast<uint8_t*>(&header);
	put16(bytes + offsetof(HFSPlusVolumeHeader, signature), HFSP_SIGNATURE);
	put32(bytes + offsetof(HFSPlusVolumeHeader, blockSize), NodeSize);
	put32(bytes + offsetof(HFSPlusVolumeHeader, extentsFile.logicalSize) + 4, NodeSize);
	put32(bytes + offsetof(HFSPlusVolumeHeader, extentsFile.extents), 4); // first block
	put32(bytes + offsetof(HFSPlusVolumeHeader, extentsFile.extents) + 4, 1); // block count
	std::memcpy(&image[1024], &header, sizeof(header));

	uint8_t* tree = &image[4 * NodeSize];
	tree[8] = uint8_t(NodeKind::kBTHeaderNode);
	put16(tree + sizeof(BTNodeDescriptor) + offsetof(BTHeaderRec, nodeSize), NodeSize);
	return std::make_shared<HFSVolume>(std::make_shared<MemoryReader>(image));
}

void catalog(const Bytes& tree)
{
	auto volume = emptyVolume();
	CacheZone zone(64);
	HFSCatalogBTree catalog(std::make_shared<MemoryFork>(tree), volume.get(), &zone);
	HFSPlusCatalogFileOrFolder root;
	require(catalog.stat("", &root) == 0 && catalog.volumeName() == "A");
}

void listing(const Bytes& tree)
{
	auto volume = emptyVolume();
	CacheZone zone(64);
	HFSCatalogBTree catalog(std::make_shared<MemoryFork>(tree), volume.get(), &zone);
	std::map<std::string, std::shared_ptr<HFSPlusCatalogFileOrFolder>> contents;
	require(catalog.listDirectory("/", contents) == 0 && contents.size() == 1 && contents.count("B"));
}

void attributes(const Bytes& tree, bool byName)
{
	CacheZone zone(64);
	HFSAttributeBTree attributes(std::make_shared<MemoryFork>(tree), &zone);
	std::vector<uint8_t> value;
	if (byName)
		require(attributes.getattr(5, "x", value) && value.size() == 1);
	else
		require(attributes.names(5, 1) == std::vector<std::string>{"x"} && attributes.names(5, 0).empty());
}

void extents(const Bytes& tree)
{
	CacheZone zone(64);
	HFSExtentsOverflowBTree extents(std::make_shared<MemoryFork>(tree), &zone);
	std::vector<HFSPlusExtentDescriptor> found;
	extents.findExtentsForFile(5, false, 0, found);
	require(found.size() == 2);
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
	const auto check = [&](const std::string& name, const std::function<void()>& read, bool sound, const char* refusal) {
		if (!wanted(name))
			return;
		std::string outcome = "accepted";
		try
		{
			read();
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
		check(name, [&] { walk(shape, name); }, sound, nullptr);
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
		const std::string name = "node-size-" + std::to_string(size);
		check(name, [&] { walk(tree, name); }, false, message.c_str());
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
		tree.record = {500, 2}; // the fixed fields of a key there end past the node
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
		tree.record = {490, 18}; // the node number would end two bytes past the node
		expect("child-number", tree, false);
	}

	check("catalog-sound", [] { catalog(oneRecord(catalogRecord(1))); }, true, nullptr);
	check("catalog-other-parent-name", [] {
		// first in the node, so that the search for the root folder passes it
		Bytes tree = oneRecord(damagedRecord(2), 150);
		addRecord(tree, catalogRecord(1), 14);
		catalog(tree);
	}, true, nullptr);
	check("catalog-other-parent-list", [] {
		Bytes file = catalogRecord(2); // "B" in the root folder
		file.resize(2 + 8 + sizeof(HFSPlusCatalogFile));
		put32(&file[2], kHFSRootFolderID);
		put16(&file[8], 'B');
		Bytes tree = oneRecord(catalogRecord(1));
		addRecord(tree, file, 120);
		addRecord(tree, damagedRecord(2), 400);
		listing(tree);
	}, true, nullptr);
	check("attribute-other-file", [] {
		// first in the node, so that the lookup by name passes it
		Bytes tree = oneRecord(damagedRecord(4), 100);
		addRecord(tree, attributeRecord(), 14);
		attributes(tree, false);
		attributes(tree, true);
	}, true, nullptr);
	check("extent-other-file", [] {
		Bytes tree = oneRecord(extentRecord());
		addRecord(tree, damagedRecord(4), 100);
		extents(tree);
	}, true, nullptr);

	check("extent-other-file-index", [] {
		// the search compares the damaged key and goes down through the record before it
		Bytes index(16);
		put16(&index[0], 10);
		put32(&index[4], 3);
		put32(&index[12], 2); // the child
		Bytes tree = oneRecord(index, 14, true);
		addRecord(tree, damagedRecord(4), 100);
		const Bytes leaf = oneRecord(extentRecord());
		std::copy(leaf.begin() + NodeSize, leaf.begin() + 2 * NodeSize, tree.begin() + 2 * NodeSize);
		extents(tree);
	}, true, nullptr);

	// index keys so close to the end that the comparators read their number past the node.
	// The extents comparator looks at the fork type first, so its key starts earlier.
	check("catalog-key-at-end", [] { catalog(oneRecord(Bytes(2), 508, true)); }, false, "BTree record outside its node");
	check("extent-key-at-end", [] { extents(oneRecord(Bytes(2), 506, true)); }, false, "BTree record outside its node");
	{
		Tree tree;
		tree.child = 100; // past the end of the tree
		expect("child-past-tree", tree, false);
	}

	{
		Tree tree;
		// two levels, whatever the header says
		tree.depth = 1;
		expect("tree-depth-low", tree, true);
		tree.depth = 33;
		expect("tree-depth-high", tree, true);
	}
	{
		Tree tree;
		tree.child = 1; // the root
		check("index-cycle", [&] { walk(tree, "index-cycle"); }, false, "BTree deeper than 32 levels");
	}

	// A folder record which ends where the offsets begin: shorter than a file record
	check("catalog-folder-at-end", [] { catalog(oneRecord(catalogRecord(1), 508 - 98)); }, true, nullptr);
	check("catalog-record-type", [] { catalog(oneRecord(catalogRecord(1, 1, 16), 494)); }, false, "BTree record outside its node");
	check("catalog-folder-cut", [] { catalog(oneRecord(catalogRecord(1), 440)); }, false, "BTree record outside its node");
	check("catalog-file-cut", [] { catalog(oneRecord(catalogRecord(2), 300)); }, false, "BTree record outside its node");

	check("catalog-name", [] { catalog(oneRecord(catalogRecord(1, 400))); }, false, "Catalog name longer than its key");
	check("attribute-sound", [] {
		attributes(oneRecord(attributeRecord()), false);
		attributes(oneRecord(attributeRecord()), true);
	}, true, nullptr);
	check("attribute-name", [] { attributes(oneRecord(attributeRecord(400)), false); }, false, "Attribute name longer than its key");
	check("attribute-name-lookup", [] { attributes(oneRecord(attributeRecord(400)), true); }, false, "Attribute name longer than its key");
	// the name lies within the key, but the key does not lie within the node
	check("attribute-key-length", [] {
		Bytes record = attributeRecord(400);
		put16(&record[0], 0xfff0);
		attributes(oneRecord(record), true);
	}, false, "BTree record outside its node");
	check("attribute-key-at-end", [] { attributes(oneRecord(Bytes(2), 508, true), false); }, false,
			"BTree record outside its node");
	check("attribute-index-name", [] {
		Bytes record = attributeRecord(400);
		put32(&record[16], 2); // the child
		attributes(oneRecord(record, 14, true), true);
	}, false, "Attribute name longer than its key");

	check("extent-sound", [] { extents(oneRecord(extentRecord())); }, true, nullptr);
	check("extent-record-cut", [] { extents(oneRecord(extentRecord(), 490)); }, false, "BTree record outside its node");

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
