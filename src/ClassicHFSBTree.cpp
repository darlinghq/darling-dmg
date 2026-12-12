// SPDX-License-Identifier: GPL-3.0-or-later

#include "ClassicHFSBTree.h"
#include "be.h"
#include "exceptions.h"
#include <cstring>
#include <limits>
#include <unordered_set>
#include <utility>

namespace ClassicHFS
{
namespace
{
constexpr size_t NodeSize = 512;
constexpr size_t DescriptorSize = sizeof(BTNodeDescriptor);

template<typename T>
T readBigEndian(const uint8_t* bytes)
{
	T value;
	std::memcpy(&value, bytes, sizeof(value));
	return be(value);
}

class NodeRecords
{
public:
	explicit NodeRecords(const std::array<uint8_t, NodeSize>& node) : m_node(node)
	{
		std::memcpy(&descriptor, node.data(), DescriptorSize);
		count = be(descriptor.numRecords);
		if (size_t(count) + 1 > (NodeSize - DescriptorSize) / sizeof(uint16_t))
			throw io_error("Invalid classic HFS B-tree record count");

		const size_t tableStart = NodeSize - (size_t(count) + 1) * sizeof(uint16_t);
		size_t previous = offset(0);
		if (previous < DescriptorSize || previous > tableStart || previous % 2)
			throw io_error("Invalid classic HFS B-tree first record offset");
		for (size_t i = 1; i <= count; ++i)
		{
			const size_t next = offset(i);
			if (next <= previous || next > tableStart || next % 2)
				throw io_error("Invalid classic HFS B-tree record offsets");
			previous = next;
		}
	}

	Bytes record(size_t index) const
	{
		const size_t begin = offset(index);
		return {m_node.data() + begin, offset(index + 1) - begin};
	}

	BTNodeDescriptor descriptor;
	uint16_t count;

private:
	size_t offset(size_t index) const
	{
		return readBigEndian<uint16_t>(m_node.data() + NodeSize - (index + 1) * sizeof(uint16_t));
	}

	const std::array<uint8_t, NodeSize>& m_node;
};

struct KeyedRecord
{
	Bytes key;
	Bytes data;
};

KeyedRecord splitRecord(Bytes record, uint16_t maxKeyLength, bool index)
{
	const size_t keyLength = record.data[0];
	const size_t keySlot = index ? maxKeyLength : keyLength;
	// The one-byte length precedes the key slot. The payload starts on an even boundary.
	const size_t dataOffset = (1 + keySlot + 1) & ~size_t(1);
	if (keyLength > maxKeyLength || dataOffset >= record.size)
		throw io_error("Invalid classic HFS B-tree record key");
	return {{record.data + 1, keyLength}, {record.data + dataOffset, record.size - dataOffset}};
}
}

BTree::BTree(std::shared_ptr<Reader> fork) : m_fork(std::move(fork))
{
	const auto node = readNode(0);
	const NodeRecords header(node);
	if (header.descriptor.kind != NodeKind::kBTHeaderNode || header.descriptor.height || header.count != 3)
		throw io_error("Invalid classic HFS B-tree header node");

	const auto info = header.record(0);
	// Classic HFS shares these initial header fields with HFS Plus.
	if (info.size < offsetof(BTHeaderRec, reserved1) ||
			readBigEndian<uint16_t>(info.data + offsetof(BTHeaderRec, nodeSize)) != NodeSize)
		throw io_error("Invalid classic HFS B-tree header record");
	m_depth = readBigEndian<uint16_t>(info.data + offsetof(BTHeaderRec, treeDepth));
	m_root = readBigEndian<uint32_t>(info.data + offsetof(BTHeaderRec, rootNode));
	m_firstLeaf = readBigEndian<uint32_t>(info.data + offsetof(BTHeaderRec, firstLeafNode));
	m_lastLeaf = readBigEndian<uint32_t>(info.data + offsetof(BTHeaderRec, lastLeafNode));
	m_maxKeyLength = readBigEndian<uint16_t>(info.data + offsetof(BTHeaderRec, maxKeyLength));
	m_totalNodes = readBigEndian<uint32_t>(info.data + offsetof(BTHeaderRec, totalNodes));
	const auto leafRecords = readBigEndian<uint32_t>(info.data + offsetof(BTHeaderRec, leafRecords));
	const auto freeNodes = readBigEndian<uint32_t>(info.data + offsetof(BTHeaderRec, freeNodes));
	if (!m_totalNodes || m_totalNodes > m_fork->length() / NodeSize || freeNodes >= m_totalNodes ||
			m_depth >= m_totalNodes || m_depth > std::numeric_limits<uint8_t>::max() ||
			!m_maxKeyLength || m_maxKeyLength > std::numeric_limits<uint8_t>::max())
		throw io_error("Invalid classic HFS B-tree geometry");

	if (!m_depth)
	{
		if (m_root || m_firstLeaf || m_lastLeaf || leafRecords)
			throw io_error("Invalid empty classic HFS B-tree");
	}
	else if (!m_root || m_root >= m_totalNodes || !m_firstLeaf || m_firstLeaf >= m_totalNodes ||
			!m_lastLeaf || m_lastLeaf >= m_totalNodes || !leafRecords ||
			(m_depth == 1 && (m_root != m_firstLeaf || m_root != m_lastLeaf)))
	{
		throw io_error("Invalid classic HFS B-tree root or leaves");
	}
}

BTree::Node BTree::readNode(uint32_t number) const
{
	if (number && number >= m_totalNodes)
		throw io_error("Classic HFS B-tree node is out of bounds");
	Node node;
	if (m_fork->read(node.data(), node.size(), uint64_t(number) * NodeSize) != int32_t(node.size()))
		throw io_error("Short classic HFS B-tree node read");
	return node;
}

void BTree::visitPrefix(uint32_t target, const KeyPrefix& keyPrefix, const Visitor& visit) const
{
	if (!m_depth)
		return;

	uint32_t number = m_root;
	for (uint16_t height = m_depth; height > 1; --height)
	{
		const auto node = readNode(number);
		const NodeRecords index(node);
		if (index.descriptor.kind != NodeKind::kBTIndexNode || index.descriptor.height != height || !index.count)
			throw io_error("Invalid classic HFS B-tree index node");

		uint32_t priorPrefix = 0;
		for (size_t i = 0; i < index.count; ++i)
		{
			const auto entry = splitRecord(index.record(i), m_maxKeyLength, true);
			if (!entry.key.size || entry.data.size < sizeof(uint32_t))
				throw io_error("Invalid classic HFS B-tree index record");
			const uint32_t child = readBigEndian<uint32_t>(entry.data.data);
			if (!child || child >= m_totalNodes)
				throw io_error("Invalid classic HFS B-tree child node");

			const uint32_t prefix = keyPrefix(entry.key);
			if (prefix < priorPrefix)
				throw io_error("Unordered classic HFS B-tree index records");
			priorPrefix = prefix;
			// With equal separators the preceding child can still contain matching records.
			if (i == 0 || prefix < target)
				number = child;
		}
	}

	uint32_t previousLeaf = 0;
	uint32_t priorPrefix = 0;
	std::unordered_set<uint32_t> visited;
	while (number)
	{
		if (!visited.insert(number).second)
			throw io_error("Repeated classic HFS B-tree leaf node");
		const auto node = readNode(number);
		const NodeRecords leaf(node);
		if (leaf.descriptor.kind != NodeKind::kBTLeafNode || leaf.descriptor.height != 1 || !leaf.count)
			throw io_error("Invalid classic HFS B-tree leaf node");

		const uint32_t back = be(leaf.descriptor.bLink);
		const uint32_t next = be(leaf.descriptor.fLink);
		if (back >= m_totalNodes || next >= m_totalNodes ||
				(previousLeaf && back != previousLeaf) || (number == m_firstLeaf) != (back == 0) ||
				(number == m_lastLeaf) != (next == 0))
			throw io_error("Invalid classic HFS B-tree leaf chain");

		for (size_t i = 0; i < leaf.count; ++i)
		{
			const Bytes record = leaf.record(i);
			// Classic catalog leaf records with zero-length keys have been deleted.
			if (!record.data[0])
				continue;
			const auto entry = splitRecord(record, m_maxKeyLength, false);
			const uint32_t prefix = keyPrefix(entry.key);
			if (prefix < priorPrefix)
				throw io_error("Unordered classic HFS B-tree leaf records");
			priorPrefix = prefix;
			if (prefix > target || (prefix == target && !visit(entry.key, entry.data)))
				return;
		}
		previousLeaf = number;
		number = next;
	}
}
}
