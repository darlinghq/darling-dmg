// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "HFSWriteTree.h"
#include "WritableStore.h"
#include "be.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>

namespace HFSWrite
{
namespace
{
// Keep a damaged special file from requiring an unbounded allocation.
constexpr uint64_t TreeLimit = 256 * 1024 * 1024;
constexpr uint32_t RecordLimit = 1024 * 1024;
constexpr size_t HeaderUserBytes = 128;
constexpr size_t NodeSpace = sizeof(BTNodeDescriptor) + 2;
constexpr uint32_t BigKeys = 2, VariableKeys = 4;
}

void check(bool valid, const char* message)
{
	if (!valid)
		throw StorageError(EROFS, message);
}

uint16_t get16(const Bytes& bytes, size_t offset)
{
	check(offset <= bytes.size() && bytes.size() - offset >= 2, "Short HFS+ field");
	return uint16_t(bytes[offset]) << 8 | bytes[offset + 1];
}

uint32_t get32(const Bytes& bytes, size_t offset)
{
	check(offset <= bytes.size() && bytes.size() - offset >= 4, "Short HFS+ field");
	return uint32_t(bytes[offset]) << 24 | uint32_t(bytes[offset + 1]) << 16 |
		uint32_t(bytes[offset + 2]) << 8 | bytes[offset + 3];
}

void put16(Bytes& bytes, size_t offset, uint16_t value)
{
	check(offset <= bytes.size() && bytes.size() - offset >= 2, "Short HFS+ field");
	bytes[offset] = value >> 8;
	bytes[offset + 1] = value;
}

void put32(Bytes& bytes, size_t offset, uint32_t value)
{
	put16(bytes, offset, value >> 16);
	put16(bytes, offset + 2, value);
}

Tree::Tree(uint16_t nodeSize, uint16_t maxKey, uint32_t allocationBlock, bool variableKeys,
	KeyCompareType keyCompareType, Compare compare)
	: m_compare(std::move(compare)), m_nodeSize(nodeSize), m_maxKey(maxKey),
	  m_alignment(std::max<uint32_t>(1, allocationBlock / nodeSize)), m_variable(variableKeys),
	  m_keyCompareType(keyCompareType), m_mapBits(nodeSize - 256)
{
	m_mapBits[0] = 0x80;
	reserve(m_alignment);
}

uint64_t Tree::length() const
{
	return uint64_t(m_nodes.size()) * m_nodeSize;
}

void Tree::begin()
{
	m_before = m_state;
	m_oldSize = m_nodes.size();
	m_oldMaps = m_maps.size();
	m_edit = true;
}

void Tree::touch(uint32_t number)
{
	if (m_edit && !m_undo.count(number))
		m_undo.emplace(number, m_nodes[number] ? std::unique_ptr<Node>(new Node(*m_nodes[number])) : nullptr);
}

void Tree::recordChange(uint32_t number)
{
	const uint8_t mask = 0x80 >> (number % 8);
	auto& map = m_mapBits[number / 8];
	const bool used = bool(m_nodes[number]);
	if (bool(map & mask) != used)
	{
		if (used)
			map |= mask;
		else
			map &= ~mask;
		const size_t headerBytes = m_nodeSize - 256;
		if (number / 8 < headerBytes)
			m_headerChanged = true;
		else
			m_changedMaps.insert((number / 8 - headerBytes) / (m_nodeSize - 20));
	}
	m_changed.insert(number);
}

void Tree::commit()
{
	for (const auto& entry : m_undo)
	{
		const auto& before = entry.second;
		const auto& after = m_nodes[entry.first];
		if (!before && !after)
			continue;
		if (before && after && before->back == after->back && before->forward == after->forward &&
			before->height == after->height && before->records.size() == after->records.size() &&
			std::equal(before->records.begin(), before->records.end(), after->records.begin(),
				[](const Record& a, const Record& b) { return a.key == b.key && a.value == b.value; }))
			continue;
		recordChange(entry.first);
	}
	for (size_t i = m_oldMaps; i < m_maps.size(); ++i)
	{
		m_changedMaps.insert(i);
		if (i)
			m_changedMaps.insert(i - 1);
	}
	m_headerChanged |= m_oldSize != m_nodes.size() || m_oldMaps != m_maps.size() ||
		m_before.root != m_state.root || m_before.first != m_state.first || m_before.last != m_state.last ||
		m_before.leaves != m_state.leaves || m_before.used != m_state.used;
	m_undo.clear();
	m_edit = false;
}

void Tree::rollback()
{
	for (auto& previous : m_undo)
	{
		const uint32_t number = previous.first;
		if (number < m_oldSize)
		{
			if (previous.second || m_written[number])
				m_free.erase(number);
			else
				m_free.insert(number);
			m_nodes[number] = std::move(previous.second);
		}
	}
	m_free.erase(m_free.lower_bound(m_oldSize), m_free.end());
	m_nodes.resize(m_oldSize);
	m_written.resize(m_oldSize);
	m_maps.resize(m_oldMaps);
	m_mapBits.resize(m_nodeSize - 256 + m_maps.size() * (m_nodeSize - 20));
	m_state = m_before;
	m_undo.clear();
	m_edit = false;
}

void Tree::reserve(uint32_t count)
{
	if (count <= m_nodes.size())
		return;
	if (uint64_t(count) * m_nodeSize > TreeLimit || count % m_alignment)
		throw StorageError(ENOSPC, "HFS+ B-tree exceeds the writable size limit");

	// TN1150. Each map node extends the bitmap in the header node.
	const uint32_t old = m_nodes.size();
	m_nodes.resize(count);
	m_written.resize(count);
	for (uint32_t i = std::max(1U, old); i < count; ++i)
	{
		if (i != m_mapBits.size() * 8)
		{
			m_free.insert(i);
			continue;
		}
		m_mapBits.resize(m_mapBits.size() + m_nodeSize - 20);
		touch(i);
		m_maps.push_back(i);
		m_nodes[i].reset(new Node);
		m_nodes[i]->map = true;
		++m_state.used;
		if (!m_edit)
		{
			recordChange(i);
			m_changedMaps.insert(m_maps.size() - 1);
			if (m_maps.size() > 1)
				m_changedMaps.insert(m_maps.size() - 2);
		}
	}
	if (!m_edit)
		m_headerChanged = true;
}

uint32_t Tree::allocate(uint8_t height)
{
	while (m_free.empty())
	{
		const uint32_t current = m_nodes.size();
		const uint32_t extra = std::max(m_alignment, current / (4 * m_alignment) * m_alignment);
		const uint32_t limit = TreeLimit / m_nodeSize;
		const uint32_t desired = std::min(current + extra, limit);
		if (desired == current)
			throw StorageError(ENOSPC, "HFS+ B-tree exceeds the writable size limit");
		const uint32_t count = m_grow ? m_grow(desired, current + m_alignment) : desired;
		check(count > current && count <= desired, "Invalid HFS+ tree growth");
		reserve(count);
	}
	const uint32_t number = *m_free.begin();
	touch(number);
	m_nodes[number].reset(new Node);
	m_free.erase(m_free.begin());
	m_nodes[number]->height = height;
	++m_state.used;
	return number;
}

void Tree::release(uint32_t number)
{
	touch(number);
	m_nodes[number].reset();
	--m_state.used;
	// A node still reachable in the last published tree cannot hold new records.
	if (!m_written[number])
		m_free.insert(number);
}

size_t Tree::lower(const Node& node, const Bytes& key) const
{
	return std::lower_bound(node.records.begin(), node.records.end(), key,
		[&](const Record& item, const Bytes& wanted) { return m_compare(item.key, wanted) < 0; }) - node.records.begin();
}

size_t Tree::chooseChild(const Node& node, const Bytes& key) const
{
	const auto found = std::upper_bound(node.records.begin(), node.records.end(), key,
		[&](const Bytes& wanted, const Record& item) { return m_compare(wanted, item.key) < 0; });
	return found == node.records.begin() ? 0 : (found - node.records.begin() - 1);
}

uint32_t Tree::child(const Record& record) const
{
	return get32(record.value, 0);
}

uint32_t Tree::leafFor(const Bytes& key) const
{
	uint32_t number = m_state.root;
	while (number && m_nodes[number]->height > 1)
	{
		const Node& node = *m_nodes[number];
		number = child(node.records[chooseChild(node, key)]);
	}
	return number;
}

const Record* Tree::find(const Bytes& key) const
{
	const uint32_t leaf = leafFor(key);
	if (!leaf)
		return nullptr;
	const auto& node = *m_nodes[leaf];
	const size_t position = lower(node, key);
	if (position == node.records.size() || m_compare(node.records[position].key, key))
		return nullptr;
	return &node.records[position];
}

void Tree::scan(const Bytes& from, const std::function<bool(const Record&)>& visit) const
{
	uint32_t leaf = leafFor(from);
	if (!leaf)
		return;
	size_t position = lower(*m_nodes[leaf], from);
	while (leaf)
	{
		const Node& node = *m_nodes[leaf];
		for (; position < node.records.size(); ++position)
			if (!visit(node.records[position]))
				return;
		leaf = node.forward;
		position = 0;
	}
}

Record Tree::index(uint32_t number) const
{
	Record record{m_nodes[number]->records.front().key, Bytes(4)};
	put32(record.value, 0, number);
	return record;
}

size_t Tree::usedBytes(const Record& record) const
{
	return ((record.key.size() + record.value.size() + 1) & ~size_t(1)) + 2;
}

uint32_t Tree::split(uint32_t number)
{
	const Node& left = *m_nodes[number];
	size_t total = 0;
	for (const auto& record : left.records)
		total += usedBytes(record);
	if (total + NodeSpace <= m_nodeSize)
		return 0;

	size_t middle = 0, bytes = 0, distance = total;
	for (size_t i = 1; i < left.records.size(); ++i)
	{
		bytes += usedBytes(left.records[i - 1]);
		const size_t largest = std::max(bytes, total - bytes);
		if (largest + NodeSpace <= m_nodeSize && largest < distance)
		{
			distance = largest;
			middle = i;
		}
	}
	if (!middle)
		throw StorageError(ENOSPC, "Cannot split HFS+ B-tree node");
	const uint32_t rightNumber = allocate(left.height);
	Node& right = *m_nodes[rightNumber];
	auto& records = m_nodes[number]->records;
	right.records.assign(std::make_move_iterator(records.begin() + middle), std::make_move_iterator(records.end()));
	records.resize(middle);
	right.forward = left.forward;
	right.back = number;
	if (right.forward)
	{
		touch(right.forward);
		m_nodes[right.forward]->back = rightNumber;
	}
	m_nodes[number]->forward = rightNumber;
	if (m_state.last == number)
		m_state.last = rightNumber;
	return rightNumber;
}

uint32_t Tree::modify(uint32_t number, const Bytes& key, Change type, Record& record)
{
	Node& node = *m_nodes[number];
	touch(number);
	if (node.height == 1)
	{
		const size_t at = lower(node, key);
		if (type == Change::Insert)
			node.records.insert(node.records.begin() + at, std::move(record));
		else if (type == Change::Replace)
			node.records[at] = std::move(record);
		else
			node.records.erase(node.records.begin() + at);
	}
	else
	{
		const size_t at = chooseChild(node, key);
		const uint32_t left = child(node.records[at]);
		const uint32_t right = modify(left, key, type, record);
		if (m_nodes[left])
			node.records[at] = index(left);
		else
			node.records.erase(node.records.begin() + at);
		if (right)
			node.records.insert(node.records.begin() + at + 1, index(right));
	}
	if (!node.records.empty())
		return split(number);

	// TN1150. Unlink an empty node before returning its number to the map.
	if (node.back)
	{
		touch(node.back);
		m_nodes[node.back]->forward = node.forward;
	}
	if (node.forward)
	{
		touch(node.forward);
		m_nodes[node.forward]->back = node.back;
	}
	if (m_state.first == number)
		m_state.first = node.forward;
	if (m_state.last == number)
		m_state.last = node.back;
	release(number);
	return 0;
}

void Tree::change(const Bytes& key, Change type, Record record)
{
	const bool exists = find(key);
	if (type == Change::Insert && m_state.leaves == RecordLimit)
		throw StorageError(ENOSPC, "HFS+ B-tree exceeds the writable record limit");
	if (exists == (type == Change::Insert))
		throw StorageError(exists ? EEXIST : ENOENT, "HFS+ B-tree record");
	if (type != Change::Erase &&
		(record.key.size() < 2 || record.key.size() > size_t(m_maxKey) + 2 ||
			usedBytes(record) > (m_nodeSize - NodeSpace) / 2))
		throw StorageError(E2BIG, "HFS+ B-tree record exceeds node capacity");
	if (!m_state.root)
	{
		m_state.root = allocate(1);
		m_state.first = m_state.last = m_state.root;
	}
	const uint32_t oldRoot = m_state.root;
	const uint32_t right = modify(oldRoot, key, type, record);
	if (!m_nodes[oldRoot])
		m_state.root = 0;
	else if (right)
	{
		const uint8_t height = m_nodes[oldRoot]->height;
		check(height < 32, "HFS+ B-tree is too deep");
		m_state.root = allocate(height + 1);
		m_nodes[m_state.root]->records = {index(oldRoot), index(right)};
	}
	else
	{
		while (m_nodes[m_state.root]->height > 1 && m_nodes[m_state.root]->records.size() == 1)
		{
			const uint32_t redundant = m_state.root;
			m_state.root = child(m_nodes[redundant]->records.front());
			release(redundant);
		}
	}
	if (type == Change::Insert)
		++m_state.leaves;
	else if (type == Change::Erase)
		--m_state.leaves;
}

void Tree::changeRecord(Change type, Record record, const Bytes& key)
{
	if (m_edit)
	{
		change(key, type, std::move(record));
		return;
	}
	begin();
	try
	{
		change(key, type, std::move(record));
	}
	catch (...)
	{
		rollback();
		throw;
	}
	commit();
}

void Tree::insert(Record record)
{
	const Bytes key = record.key;
	changeRecord(Change::Insert, std::move(record), key);
}

void Tree::replace(Record record)
{
	const Bytes key = record.key;
	changeRecord(Change::Replace, std::move(record), key);
}

void Tree::erase(const Bytes& key)
{
	changeRecord(Change::Erase, {}, key);
}

Bytes Tree::pack(const BTNodeDescriptor& desc, const std::vector<Bytes>& records) const
{
	Bytes data(m_nodeSize);
	memcpy(data.data(), &desc, sizeof(desc));
	size_t position = sizeof(desc);
	for (size_t i = 0; i < records.size(); ++i)
	{
		put16(data, data.size() - 2 * (i + 1), position);
		const auto& item = records[i];
		const size_t limit = data.size() - 2 * (records.size() + 1);
		check(position <= limit && item.size() <= limit - position, "HFS+ B-tree node overflow");
		memcpy(data.data() + position, item.data(), item.size());
		position += item.size();
	}
	put16(data, data.size() - 2 * (records.size() + 1), position);
	return data;
}

std::vector<Bytes> Tree::unpack(const Bytes& bytes, uint16_t count) const
{
	check(count && size_t(count) * 2 + NodeSpace <= bytes.size(), "Invalid HFS+ B-tree record count");
	const size_t offsets = bytes.size() - (size_t(count) + 1) * 2;
	size_t begin = get16(bytes, bytes.size() - 2);
	check(begin == sizeof(BTNodeDescriptor), "Invalid first HFS+ B-tree record");
	std::vector<Bytes> records;
	records.reserve(count);
	for (size_t i = 0; i < count; ++i)
	{
		const size_t end = get16(bytes, bytes.size() - (i + 2) * 2);
		check(end > begin && end <= offsets && !(end & 1), "Invalid HFS+ B-tree record offset");
		records.emplace_back(bytes.begin() + begin, bytes.begin() + end);
		begin = end;
	}
	return records;
}

void Tree::writeNode(uint32_t i, const Write& write) const
{
	const auto& node = m_nodes[i];
	if (!node)
	{
		const Bytes empty(m_nodeSize);
		write(empty.data(), empty.size(), uint64_t(i) * m_nodeSize);
		return;
	}
	std::vector<Bytes> records;
	records.reserve(node->records.size());
	for (const auto& record : node->records)
	{
		records.push_back(record.key);
		auto& bytes = records.back();
		bytes.insert(bytes.end(), record.value.begin(), record.value.end());
		if (bytes.size() & 1)
			bytes.push_back(0);
	}
	const BTNodeDescriptor desc{be(node->forward), be(node->back),
		node->height == 1 ? NodeKind::kBTLeafNode : NodeKind::kBTIndexNode,
		node->height, be(uint16_t(records.size())), 0};
	const Bytes bytes = pack(desc, records);
	write(bytes.data(), bytes.size(), uint64_t(i) * m_nodeSize);
}

void Tree::writeMap(size_t i, const Write& write) const
{
	const size_t mapSize = m_nodeSize - 20;
	const auto begin = m_mapBits.begin() + (m_nodeSize - 256) + i * mapSize;
	const BTNodeDescriptor desc{be(i + 1 < m_maps.size() ? m_maps[i + 1] : 0U),
		0, NodeKind::kBTMapNode, 0, be(uint16_t(1)), 0};
	const Bytes bytes = pack(desc, {Bytes(begin, begin + mapSize)});
	write(bytes.data(), bytes.size(), uint64_t(m_maps[i]) * m_nodeSize);
}

void Tree::writeHeader(const Write& write) const
{
	BTHeaderRec header{};
	header.treeDepth = be(uint16_t(m_state.root ? m_nodes[m_state.root]->height : 0));
	header.rootNode = be(m_state.root);
	header.leafRecords = be(m_state.leaves);
	header.firstLeafNode = be(m_state.first);
	header.lastLeafNode = be(m_state.last);
	header.nodeSize = be(m_nodeSize);
	header.maxKeyLength = be(m_maxKey);
	header.totalNodes = be(uint32_t(m_nodes.size()));
	header.freeNodes = be(uint32_t(m_nodes.size() - m_state.used));
	header.clumpSize = be(uint32_t(std::max(m_alignment, uint32_t(m_nodes.size()) / (4 * m_alignment) * m_alignment) * m_nodeSize));
	header.keyCompareType = m_keyCompareType;
	header.attributes = be(BigKeys | (m_variable ? VariableKeys : 0));
	Bytes headerRecord(sizeof(header));
	memcpy(headerRecord.data(), &header, sizeof(header));

	const BTNodeDescriptor desc{be(m_maps.empty() ? 0U : m_maps.front()), 0,
		NodeKind::kBTHeaderNode, 0, be(uint16_t(3)), 0};
	const Bytes bytes = pack(desc, {std::move(headerRecord), Bytes(HeaderUserBytes), Bytes(m_mapBits.begin(), m_mapBits.begin() + m_nodeSize - 256)});
	write(bytes.data(), bytes.size(), 0);
}

void Tree::save(const Write& write) const
{
	for (uint32_t i = 1; i < m_nodes.size(); ++i)
		if (!m_nodes[i] || !m_nodes[i]->map)
			writeNode(i, write);
	for (size_t i = 0; i < m_maps.size(); ++i)
		writeMap(i, write);
	writeHeader(write);
}

void Tree::saveChanges(WritePhase phase, const Write& write) const
{
	switch (phase)
	{
		case WritePhase::NewNodes:
			for (uint32_t i : m_changed)
				if (m_nodes[i] && !m_nodes[i]->map && !m_written[i])
					writeNode(i, write);
			break;
		case WritePhase::ChangedNodes:
		{
			// A left node may start pointing to a new right sibling. Write the new
			// sibling first, then the existing leaf chain, then its index nodes.
			std::array<std::vector<uint32_t>, 33> levels;
			for (uint32_t i : m_changed)
				if (m_nodes[i] && !m_nodes[i]->map && m_written[i])
					levels[m_nodes[i]->height].push_back(i);
			for (const auto& level : levels)
				for (uint32_t i : level)
					writeNode(i, write);
			break;
		}
		case WritePhase::Header:
			for (size_t i : m_changedMaps)
				writeMap(i, write);
			if (m_headerChanged)
				writeHeader(write);
			break;
		case WritePhase::EraseNodes:
			for (uint32_t i : m_changed)
				if (!m_nodes[i] && m_written[i])
					writeNode(i, write);
			break;
	}
}

bool Tree::hasRetiredNodes() const
{
	return std::any_of(m_changed.begin(), m_changed.end(), [&](uint32_t i) { return !m_nodes[i] && m_written[i]; });
}

void Tree::published()
{
	for (uint32_t i : m_changed)
	{
		m_written[i] = bool(m_nodes[i]);
		if (!m_nodes[i])
			m_free.insert(i);
	}
	m_changed.clear();
	m_changedMaps.clear();
	m_headerChanged = false;
}

void Tree::load(uint64_t length, const Read& read)
{
	check(length >= m_nodeSize && length <= TreeLimit && length % m_nodeSize == 0,
		"Unsupported HFS+ B-tree fork length");
	Bytes bytes(m_nodeSize);
	read(bytes.data(), bytes.size(), 0);
	BTNodeDescriptor descriptor;
	memcpy(&descriptor, bytes.data(), sizeof(descriptor));
	check(descriptor.kind == NodeKind::kBTHeaderNode && !descriptor.bLink && !descriptor.height &&
		be(descriptor.numRecords) == 3, "Invalid HFS+ B-tree header node");
	const auto records = unpack(bytes, 3);
	check(records[0].size() == sizeof(BTHeaderRec) && records[1].size() == HeaderUserBytes &&
		records[2].size() == m_nodeSize - 256, "Invalid HFS+ B-tree header records");
	BTHeaderRec header;
	memcpy(&header, records[0].data(), sizeof(header));
	const uint32_t count = be(header.totalNodes);
	check(be(header.nodeSize) == m_nodeSize && be(header.maxKeyLength) == m_maxKey &&
		count == length / m_nodeSize && count % m_alignment == 0 &&
		be(header.attributes) == (BigKeys | (m_variable ? VariableKeys : 0)) &&
		header.keyCompareType == m_keyCompareType, "Unsupported HFS+ B-tree header");

	m_nodes.clear();
	m_nodes.resize(count);
	m_maps.clear();
	Bytes map = records[2];
	uint32_t next = be(descriptor.fLink);
	while (next)
	{
		check(next < count && !m_nodes[next] && map.size() * 8 < count, "Invalid HFS+ B-tree map link");
		read(bytes.data(), bytes.size(), uint64_t(next) * m_nodeSize);
		memcpy(&descriptor, bytes.data(), sizeof(descriptor));
		check(descriptor.kind == NodeKind::kBTMapNode && !descriptor.height && !descriptor.bLink &&
			be(descriptor.numRecords) == 1, "Invalid HFS+ B-tree map node");
		const Bytes values = unpack(bytes, 1).front();
		check(values.size() == m_nodeSize - 20, "Invalid HFS+ B-tree map record");
		map.insert(map.end(), values.begin(), values.end());
		m_maps.push_back(next);
		m_nodes[next].reset(new Node);
		m_nodes[next]->map = true;
		next = be(descriptor.fLink);
	}
	check(map.size() * 8 >= count && (map[0] & 0x80), "Incomplete HFS+ B-tree map");
	m_state.used = 1;
	m_free.clear();
	m_written.assign(count, false);
	m_changed.clear();
	m_changedMaps.clear();
	m_headerChanged = false;
	uint32_t keys = 0;
	for (uint32_t i = 1; i < count; ++i)
	{
		if (!(map[i / 8] & (0x80 >> (i % 8))))
		{
			check(!m_nodes[i], "HFS+ B-tree map node marked free");
			m_free.insert(i);
			continue;
		}
		++m_state.used;
		m_written[i] = true;
		if (m_nodes[i])
			continue;
		read(bytes.data(), bytes.size(), uint64_t(i) * m_nodeSize);
		memcpy(&descriptor, bytes.data(), sizeof(descriptor));
		check(descriptor.height >= 1 && descriptor.height <= 32 &&
			descriptor.kind == (descriptor.height == 1 ? NodeKind::kBTLeafNode : NodeKind::kBTIndexNode),
			"Invalid HFS+ B-tree node type");
		m_nodes[i].reset(new Node);
		Node& node = *m_nodes[i];
		node.height = descriptor.height;
		node.back = be(descriptor.bLink);
		node.forward = be(descriptor.fLink);
		const uint16_t entries = be(descriptor.numRecords);
		check(entries <= RecordLimit + count - keys, "HFS+ B-tree exceeds the writable record limit");
		keys += entries;
		for (const Bytes& record : unpack(bytes, entries))
		{
			const size_t keySize = size_t(get16(record, 0)) + 2;
			check(!(keySize & 1) && keySize > 2 && keySize <= size_t(m_maxKey) + 2 &&
				keySize < record.size(), "Invalid HFS+ B-tree key length");
			check(node.height == 1 || record.size() - keySize == 4, "Invalid HFS+ B-tree index size");
			node.records.push_back({Bytes(record.begin(), record.begin() + keySize),
				Bytes(record.begin() + keySize, record.end())});
			const auto& key = node.records.back().key;
			m_compare(key, key);
		}
	}
	for (size_t bit = count; bit < map.size() * 8; ++bit)
		check(!(map[bit / 8] & (0x80 >> (bit % 8))), "HFS+ node map has out-of-range bits");
	check(count - m_state.used == be(header.freeNodes) && be(header.leafRecords) <= RecordLimit,
		"Invalid HFS+ B-tree node or record count");
	m_state.root = be(header.rootNode);
	m_state.first = be(header.firstLeafNode);
	m_state.last = be(header.lastLeafNode);
	m_state.leaves = be(header.leafRecords);
	check(m_state.root < count && (!m_state.root || m_nodes[m_state.root]) &&
		be(header.treeDepth) == (m_state.root ? m_nodes[m_state.root]->height : 0),
		"Invalid HFS+ B-tree root");
	m_mapBits = std::move(map);
	checkStructure();
}

void Tree::checkStructure() const
{
	std::vector<bool> visited(m_nodes.size());
	uint32_t last[33]{};
	uint32_t leaves = 0, first = 0;
	std::function<void(uint32_t, uint8_t)> walk = [&](uint32_t number, uint8_t height) {
		check(number && number < m_nodes.size() && !visited[number] && m_nodes[number] &&
			!m_nodes[number]->map && m_nodes[number]->height == height, "Invalid HFS+ B-tree child");
		visited[number] = true;
		const Node& node = *m_nodes[number];
		const uint32_t previous = last[height];
		check(node.back == previous && (!previous || (m_nodes[previous]->forward == number &&
			m_compare(m_nodes[previous]->records.back().key, node.records.front().key) < 0)),
			"Invalid HFS+ B-tree sibling order");
		last[height] = number;
		for (size_t i = 0; i < node.records.size(); ++i)
		{
			const auto& record = node.records[i];
			check(!i || m_compare(node.records[i - 1].key, record.key) < 0, "Invalid HFS+ B-tree key order");
			if (height > 1)
			{
				const uint32_t link = child(record);
				walk(link, height - 1);
				check(record.key == m_nodes[link]->records.front().key, "Invalid HFS+ B-tree index key");
			}
		}
		if (height == 1)
		{
			leaves += node.records.size();
			if (!first)
				first = number;
		}
	};
	if (m_state.root)
		walk(m_state.root, m_nodes[m_state.root]->height);
	for (uint32_t i = 1; i < m_nodes.size(); ++i)
		check(!m_nodes[i] || m_nodes[i]->map || visited[i], "Unreachable HFS+ B-tree node");
	for (uint32_t number : last)
		check(!number || !m_nodes[number]->forward, "Invalid last HFS+ B-tree sibling");
	check(leaves == m_state.leaves && first == m_state.first && last[1] == m_state.last,
		"Invalid HFS+ B-tree leaf counts");
}
}
