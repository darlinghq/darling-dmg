// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DARLING_DMG_CLASSIC_HFS_STORAGE_H
#define DARLING_DMG_CLASSIC_HFS_STORAGE_H

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include "ClassicHFSBTree.h"
#include "Reader.h"

namespace ClassicHFS
{
struct Extent
{
	uint16_t startBlock;
	uint16_t blockCount;
};

struct ForkInfo
{
	uint32_t logicalSize;
	uint32_t physicalSize;
	std::array<Extent, 3> extents;
};

class Storage
{
public:
	explicit Storage(std::shared_ptr<Reader> reader);
	const std::string& volumeNameBytes() const { return m_volumeName; }
	uint32_t blockSize() const { return m_blockSize; }
	uint32_t totalBlocks() const { return m_totalBlocks; }
	uint32_t freeBlocks() const { return m_freeBlocks; }
	uint32_t fileCount() const { return m_fileCount; }
	uint32_t folderCount() const { return m_folderCount; }
	std::shared_ptr<Reader> catalogReader() const;
	std::shared_ptr<Reader> openFork(uint32_t cnid, bool resourceFork, const ForkInfo& fork) const;

private:
	std::shared_ptr<Reader> m_reader;
	std::string m_volumeName;
	uint64_t m_allocationBase = 0;
	uint32_t m_blockSize = 0;
	uint32_t m_totalBlocks = 0;
	uint32_t m_freeBlocks = 0;
	uint32_t m_fileCount = 0;
	uint32_t m_folderCount = 0;
	ForkInfo m_catalog{};
	std::unique_ptr<BTree> m_overflow;
};
}

#endif
