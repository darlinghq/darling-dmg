// SPDX-License-Identifier: GPL-3.0-or-later

// For tests which build an HFS+ B-tree in memory.

#ifndef HFS_BTREE_IMAGE_H
#define HFS_BTREE_IMAGE_H

#include "HFSFork.h"
#include "MemoryReader.h"
#include <cstdint>
#include <utility>
#include <vector>

// A fork whose content is given, without a volume
class MemoryFork : public HFSFork
{
public:
	explicit MemoryFork(std::vector<uint8_t> data) : HFSFork(nullptr, HFSPlusForkData{}), m_data(std::move(data)) {}
	int32_t read(void* buf, int32_t count, uint64_t offset) override { return m_data.read(buf, count, offset); }
	uint64_t length() override { return m_data.length(); }
private:
	MemoryReader m_data;
};

inline void put16(uint8_t* bytes, uint16_t value)
{
	bytes[0] = uint8_t(value >> 8);
	bytes[1] = uint8_t(value);
}

inline void put32(uint8_t* bytes, uint32_t value)
{
	put16(bytes, uint16_t(value >> 16));
	put16(bytes + 2, uint16_t(value));
}

#endif
