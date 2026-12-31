// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_HFS_WRITE_TREE_H
#define DARLING_DMG_HFS_WRITE_TREE_H

#include "hfsplus.h"
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <vector>

namespace HFSWrite
{
using Bytes = std::vector<uint8_t>;

uint16_t get16(const Bytes& bytes, size_t offset);
uint32_t get32(const Bytes& bytes, size_t offset);
void put16(Bytes& bytes, size_t offset, uint16_t value);
void put32(Bytes& bytes, size_t offset, uint32_t value);
void check(bool valid, const char* message);

struct Record
{
	Bytes key, value;
};

class Tree
{
public:
	using Compare = std::function<int(const Bytes&, const Bytes&)>;
	using Read = std::function<void(void*, int32_t, uint64_t)>;
	using Write = std::function<void(const void*, int32_t, uint64_t)>;
	using Grow = std::function<uint32_t(uint32_t, uint32_t)>;
	enum class WritePhase { NewNodes, ChangedNodes, Header, EraseNodes };

	Tree(uint16_t nodeSize, uint16_t maxKey, uint32_t allocationBlock, bool variableKeys,
		KeyCompareType keyCompareType, Compare compare);
	uint64_t length() const;
	uint32_t nodeSize() const { return m_nodeSize; }
	void setGrow(Grow grow) { m_grow = std::move(grow); }
	void reserve(uint32_t count);
	void saveChanges(WritePhase phase, const Write& write) const;
	void published();
	bool hasRetiredNodes() const;
	void load(uint64_t length, const Read& read);
	void save(const Write& write) const;

	void begin();
	void commit();
	void rollback();
	const Record* find(const Bytes& key) const;
	void scan(const Bytes& from, const std::function<bool(const Record&)>& visit) const;
	void insert(Record record);
	void replace(Record record);
	void erase(const Bytes& key);

private:
	struct Node
	{
		uint32_t back = 0, forward = 0;
		uint8_t height = 0;
		bool map = false;
		std::vector<Record> records;
	};
	struct State
	{
		uint32_t root = 0, first = 0, last = 0, leaves = 0, used = 1;
	};
	enum class Change { Insert, Replace, Erase };
	void change(const Bytes& key, Change type, Record record);
	uint32_t modify(uint32_t number, const Bytes& key, Change type, Record& record);
	uint32_t child(const Record& record) const;
	uint32_t leafFor(const Bytes& key) const;
	Record index(uint32_t number) const;
	uint32_t allocate(uint8_t height);
	void changeRecord(Change type, Record record, const Bytes& key);
	void recordChange(uint32_t number);
	void writeNode(uint32_t number, const Write& write) const;
	void writeMap(size_t index, const Write& write) const;
	void writeHeader(const Write& write) const;
	void release(uint32_t number);
	void touch(uint32_t number);
	size_t chooseChild(const Node& node, const Bytes& key) const;
	size_t lower(const Node& node, const Bytes& key) const;
	size_t usedBytes(const Record& record) const;
	uint32_t split(uint32_t number);
	void checkStructure() const;
	Bytes pack(const BTNodeDescriptor& desc, const std::vector<Bytes>& records) const;
	std::vector<Bytes> unpack(const Bytes& bytes, uint16_t count) const;

	Compare m_compare;
	Grow m_grow;
	uint16_t m_nodeSize, m_maxKey;
	uint32_t m_alignment;
	bool m_variable;
	KeyCompareType m_keyCompareType;
	State m_state, m_before;
	size_t m_oldSize = 0, m_oldMaps = 0;
	bool m_edit = false;
	std::vector<uint32_t> m_maps;
	std::vector<std::unique_ptr<Node>> m_nodes;
	std::map<uint32_t, std::unique_ptr<Node>> m_undo;
	std::set<uint32_t> m_free, m_changed;
	std::set<size_t> m_changedMaps;
	std::vector<bool> m_written;
	Bytes m_mapBits;
	bool m_headerChanged = true;
};
}
#endif
