// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_MFS_STORAGE_H
#define DARLING_DMG_MFS_STORAGE_H

#include "Reader.h"
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace MFS
{
struct ForkInfo
{
	uint16_t firstBlock = 0;
	uint32_t logicalSize = 0;
	uint32_t physicalSize = 0;
};

struct Entry
{
	uint8_t flags = 0;
	uint32_t fileID = 0;
	uint64_t inode = 0;
	uint32_t created = 0;
	uint32_t modified = 0;
	std::array<uint8_t, 32> finderInfo{};
	ForkInfo dataFork;
	ForkInfo resourceFork;
	std::string nameBytes;

	bool hasFinderInfo() const;
	const ForkInfo& fork(bool resource) const { return resource ? resourceFork : dataFork; }
};

class Storage
{
public:
	explicit Storage(std::shared_ptr<Reader> reader);

	const std::string& volumeNameBytes() const { return m_volumeName; }
	uint32_t created() const { return m_created; }
	uint32_t backedUp() const { return m_backedUp; }
	uint32_t blockSize() const { return m_blockSize; }
	uint32_t totalBlocks() const { return m_totalBlocks; }
	uint32_t freeBlocks() const { return m_freeBlocks; }
	uint32_t fileCount() const { return m_fileCount; }
	const std::vector<Entry>& entries() const { return m_entries; }
	std::shared_ptr<Reader> openFork(const ForkInfo& fork) const;

private:
	uint16_t allocationEntry(uint16_t block) const;

	std::shared_ptr<Reader> m_reader;
	std::string m_volumeName;
	uint64_t m_allocationBase = 0;
	uint32_t m_created = 0;
	uint32_t m_backedUp = 0;
	uint32_t m_blockSize = 0;
	uint32_t m_totalBlocks = 0;
	uint32_t m_freeBlocks = 0;
	uint32_t m_fileCount = 0;
	std::vector<uint8_t> m_allocationMap;
	std::vector<Entry> m_entries;
};
}

#endif
