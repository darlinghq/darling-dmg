// SPDX-License-Identifier: GPL-3.0-or-later

// Index records whose node number is not on a four-byte boundary. Build with
// -fsanitize=undefined -fno-sanitize-recover to check how they are loaded.

#include "CacheZone.h"
#include "HFSBTree.h"
#include "HFSBTreeNode.h"
#include "HFSFork.h"
#include "MemoryReader.h"
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace
{
constexpr uint16_t NodeSize = 512;

class MemoryFork : public HFSFork
{
public:
	explicit MemoryFork(std::vector<uint8_t> data) : HFSFork(nullptr, HFSPlusForkData{}), m_data(std::move(data)) {}
	int32_t read(void* buf, int32_t count, uint64_t offset) override { return m_data.read(buf, count, offset); }
	uint64_t length() override { return m_data.length(); }
private:
	MemoryReader m_data;
};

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

// Node 0 is the header, node 1 the root index node, nodes 2 and 3 its leaves.
// The two keys of the index node are keyLength times 'a' and times 'm'.
std::vector<uint8_t> makeTree(uint16_t keyLength)
{
	std::vector<uint8_t> tree(4 * NodeSize);

	tree[8] = uint8_t(NodeKind::kBTHeaderNode);
	BTHeaderRec header{};
	put16(reinterpret_cast<uint8_t*>(&header) + offsetof(BTHeaderRec, nodeSize), NodeSize);
	put32(reinterpret_cast<uint8_t*>(&header) + offsetof(BTHeaderRec, rootNode), 1);
	memcpy(&tree[sizeof(BTNodeDescriptor)], &header, sizeof(header));

	uint8_t* index = &tree[NodeSize];
	index[8] = uint8_t(NodeKind::kBTIndexNode);
	put16(index + 10, 2);
	uint16_t offset = sizeof(BTNodeDescriptor);
	for (uint32_t record = 0; record < 2; ++record)
	{
		put16(index + NodeSize - 2 * (record + 1), offset);
		put16(index + offset, keyLength);
		memset(index + offset + 2, record ? 'm' : 'a', keyLength);
		put32(index + offset + 2 + keyLength, 2 + record);
		offset += 2 + keyLength + 4;
	}

	for (uint32_t leaf = 2; leaf < 4; ++leaf)
	{
		put32(&tree[leaf * NodeSize], 100 + leaf); // forward link, to tell the leaves apart
		tree[leaf * NodeSize + 8] = uint8_t(NodeKind::kBTLeafNode);
	}
	return tree;
}

int firstByte(const HFSBTree::Key* indexKey, const HFSBTree::Key* desiredKey)
{
	return int(indexKey->data[0]) - int(desiredKey->data[0]);
}
}

int main()
{
	int failures = 0;

	// 6: an even length, as in a sound catalog; the node numbers are two bytes off.
	// 7: an odd length; the second record and both node numbers are at odd offsets.
	for (uint16_t keyLength : {6, 7})
	{
		CacheZone zone(16);
		const std::string tag = "tree" + std::to_string(keyLength);
		HFSBTree tree(std::make_shared<MemoryFork>(makeTree(keyLength)), &zone, tag.c_str());

		for (uint32_t record = 0; record < 2; ++record)
		{
			alignas(HFSBTree::Key) char key[3] = {0, 1, record ? 'z' : 'b'};
			auto leaf = tree.findLeafNode(reinterpret_cast<HFSBTree::Key*>(key), firstByte);
			if (!leaf || leaf->forwardLink() != 102 + record)
			{
				std::fprintf(stderr, "Key length %u, record %u: wrong leaf\n", keyLength, record);
				++failures;
			}
		}
	}

	return failures ? 1 : 0;
}
