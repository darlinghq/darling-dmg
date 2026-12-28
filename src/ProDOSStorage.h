// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_PRODOS_STORAGE_H
#define DARLING_DMG_PRODOS_STORAGE_H

#include "Reader.h"
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ProDOS
{
struct ForkInfo
{
	uint8_t storageType = 0;
	uint16_t keyBlock = 0;
	uint16_t blocksUsed = 0;
	uint32_t eof = 0;
};

struct Entry
{
	uint8_t storageType = 0;
	uint8_t fileType = 0;
	uint8_t access = 0;
	uint16_t auxiliaryType = 0;
	uint16_t keyBlock = 0;
	uint16_t blocksUsed = 0;
	uint16_t createdDate = 0;
	uint16_t createdTime = 0;
	uint16_t modifiedDate = 0;
	uint16_t modifiedTime = 0;
	uint16_t headerBlock = 0;
	uint32_t eof = 0;
	uint32_t slot = 0;
	std::string storedName;
	std::string name;
	ForkInfo dataFork;
	ForkInfo resourceFork;
	std::array<uint8_t, 32> finderInfo{};
	bool hasStoredFinderInfo = false;
	std::string forkError;

	bool isDirectory() const { return storageType == 0x0d; }
};

struct Directory
{
	uint16_t keyBlock = 0;
	std::vector<Entry> entries;
};

class Storage
{
public:
	explicit Storage(std::shared_ptr<Reader> reader);

	const std::string& volumeName() const { return m_volumeName; }
	uint16_t totalBlocks() const { return m_totalBlocks; }
	uint16_t bitmapBlock() const { return m_bitmapBlock; }
	uint8_t access() const { return m_access; }
	uint16_t createdDate() const { return m_createdDate; }
	uint16_t createdTime() const { return m_createdTime; }
	Directory readDirectory(uint16_t keyBlock) const;
	std::shared_ptr<Reader> openFork(const ForkInfo& fork) const;
	uint16_t freeBlocks() const;

private:
	std::array<uint8_t, 512> readBlock(uint16_t block) const;
	ForkInfo readMiniEntry(const uint8_t* bytes) const;
	void readExtendedEntry(Entry& entry) const;
	std::vector<uint16_t> forkBlocks(const ForkInfo& fork) const;

	std::shared_ptr<Reader> m_reader;
	std::string m_volumeName;
	uint16_t m_totalBlocks = 0;
	uint16_t m_bitmapBlock = 0;
	uint16_t m_createdDate = 0;
	uint16_t m_createdTime = 0;
	uint8_t m_access = 0;
};

bool isProDOSVolume(const std::shared_ptr<Reader>& reader);
}

#endif
