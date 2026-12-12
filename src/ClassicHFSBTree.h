// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DARLING_DMG_CLASSIC_HFS_BTREE_H
#define DARLING_DMG_CLASSIC_HFS_BTREE_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include "Reader.h"

namespace ClassicHFS
{
struct Bytes
{
	const uint8_t* data;
	size_t size;
};

class BTree
{
public:
	using KeyPrefix = std::function<uint32_t(Bytes)>;
	using Visitor = std::function<bool(Bytes, Bytes)>;

	explicit BTree(std::shared_ptr<Reader> fork);
	void visitPrefix(uint32_t target, const KeyPrefix& keyPrefix, const Visitor& visit) const;

private:
	using Node = std::array<uint8_t, 512>;
	Node readNode(uint32_t number) const;

	std::shared_ptr<Reader> m_fork;
	uint32_t m_root = 0;
	uint32_t m_firstLeaf = 0;
	uint32_t m_lastLeaf = 0;
	uint32_t m_totalNodes = 0;
	uint16_t m_depth = 0;
	uint16_t m_maxKeyLength = 0;
};
}

#endif
