// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "ProDOSStorage.h"
#include "exceptions.h"
#include <algorithm>
#include <cstring>
#include <set>

namespace ProDOS
{
namespace
{
constexpr uint32_t BlockSize = 512;
constexpr uint16_t RootBlock = 2;
constexpr size_t EntryStart = 4;
constexpr size_t MinimumEntryLength = 39;

uint16_t little16(const uint8_t* bytes)
{
	return uint16_t(bytes[0]) | uint16_t(bytes[1]) << 8;
}

uint32_t little24(const uint8_t* bytes)
{
	return uint32_t(bytes[0]) | uint32_t(bytes[1]) << 8 | uint32_t(bytes[2]) << 16;
}

bool legalVolumeName(const uint8_t* entry)
{
	const uint8_t length = entry[0] & 0x0f;
	if ((entry[0] >> 4) != 0x0f || !length || length > 15)
		return false;
	for (uint8_t i = 0; i < length; ++i)
	{
		const uint8_t c = entry[1 + i];
		if (i == 0 ? (c < 'A' || c > 'Z') :
			!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.'))
			return false;
	}
	return true;
}

// GS/OS Technical Note #8: a file entry has the case word where version and min_version were; a volume header has it
// in the reserved bytes before its creation date (bytes $1A and $1B of the block).
constexpr size_t FileCaseBits = 28;
constexpr size_t VolumeCaseBits = 22;

std::string decodedName(const uint8_t* entry, size_t caseBitsAt)
{
	const uint8_t length = entry[0] & 0x0f;
	std::string name;
	name.reserve(length);
	for (uint8_t i = 0; i < length; ++i)
	{
		const uint8_t c = entry[1 + i];
		name += (c >= 0x20 && c < 0x7f && c != '/') ? char(c) : '?';
	}
	if (name.empty() || name == "." || name == "..")
		name = "?";
	const uint16_t caseBits = little16(entry + caseBitsAt);
	// bit 15 marks the word as case bits; bits 14 through 0 are the characters of the name, set for lower case
	if (caseBits & 0x8000)
	{
		for (size_t i = 0; i < name.size() && i < 15; ++i)
		{
			if ((caseBits & (uint16_t(0x4000) >> i)) && name[i] >= 'A' && name[i] <= 'Z')
				name[i] += 'a' - 'A';
		}
	}
	return name;
}

class ForkReader final : public Reader
{
public:
	ForkReader(std::shared_ptr<Reader> reader, uint32_t eof, std::vector<uint16_t> blocks)
		: m_reader(std::move(reader)), m_eof(eof), m_blocks(std::move(blocks)) {}

	uint64_t length() override { return m_eof; }

	int32_t read(void* buffer, int32_t count, uint64_t offset) override
	{
		if (count < 0)
			throw io_error("Negative ProDOS fork read length");
		if (!count || offset >= m_eof)
			return 0;
		count = std::min<uint64_t>(count, m_eof - offset);
		int32_t done = 0;
		while (done < count)
		{
			const uint64_t position = offset + done;
			const size_t index = position / BlockSize;
			const size_t inBlock = position % BlockSize;
			const int32_t chunk = std::min<int32_t>(count - done, BlockSize - inBlock);
			const uint16_t block = m_blocks[index];
			if (!block)
				std::memset(static_cast<uint8_t*>(buffer) + done, 0, chunk);
			else if (m_reader->read(static_cast<uint8_t*>(buffer) + done, chunk,
					uint64_t(block) * BlockSize + inBlock) != chunk)
				throw io_error("Short read from ProDOS file block");
			done += chunk;
		}
		return done;
	}

private:
	std::shared_ptr<Reader> m_reader;
	uint32_t m_eof;
	std::vector<uint16_t> m_blocks;
};
}

bool isProDOSVolume(const std::shared_ptr<Reader>& reader)
{
	std::array<uint8_t, BlockSize> block{};
	if (reader->read(block.data(), block.size(), uint64_t(RootBlock) * BlockSize) != int32_t(block.size()))
		return false;
	const uint8_t* header = block.data() + EntryStart;
	if (little16(block.data()) != 0 || !legalVolumeName(header))
		return false;
	const uint8_t entryLength = header[31];
	const uint8_t entriesPerBlock = header[32];
	const uint16_t blocks = little16(header + 37);
	if (entryLength < MinimumEntryLength || !entriesPerBlock ||
		entriesPerBlock > (BlockSize - EntryStart) / entryLength || blocks <= RootBlock)
		return false;
	return uint64_t(blocks) * BlockSize <= reader->length();
}

Storage::Storage(std::shared_ptr<Reader> reader) : m_reader(std::move(reader))
{
	const auto block = readBlock(RootBlock);
	const uint8_t* header = block.data() + EntryStart;
	if (little16(block.data()) != 0 || !legalVolumeName(header))
		throw io_error("Invalid ProDOS volume directory header");
	const uint8_t entryLength = header[31];
	const uint8_t entriesPerBlock = header[32];
	m_totalBlocks = little16(header + 37);
	if (entryLength < MinimumEntryLength || !entriesPerBlock ||
		entriesPerBlock > (BlockSize - EntryStart) / entryLength)
		throw io_error("Invalid ProDOS volume directory entry geometry");
	if (m_totalBlocks <= RootBlock || uint64_t(m_totalBlocks) * BlockSize > m_reader->length())
		throw io_error("ProDOS volume block count exceeds the image");

	m_volumeName = decodedName(header, VolumeCaseBits);
	m_createdDate = little16(header + 24);
	m_createdTime = little16(header + 26);
	m_access = header[30];
	m_bitmapBlock = little16(header + 35);
	const uint32_t bitmapBlocks = (uint32_t(m_totalBlocks) + 4095) / 4096;
	if (!m_bitmapBlock || m_bitmapBlock >= m_totalBlocks || bitmapBlocks > m_totalBlocks - m_bitmapBlock)
		throw io_error("ProDOS volume bitmap is outside the volume");
}

std::array<uint8_t, BlockSize> Storage::readBlock(uint16_t block) const
{
	if (block >= m_totalBlocks && m_totalBlocks)
		throw io_error("ProDOS block is outside the volume");
	std::array<uint8_t, BlockSize> bytes{};
	if (m_reader->read(bytes.data(), bytes.size(), uint64_t(block) * BlockSize) != int32_t(bytes.size()))
		throw io_error("Short read from ProDOS block");
	return bytes;
}

ForkInfo Storage::readMiniEntry(const uint8_t* bytes) const
{
	ForkInfo fork;
	fork.storageType = bytes[0];
	fork.keyBlock = little16(bytes + 1);
	fork.blocksUsed = little16(bytes + 3);
	fork.eof = little24(bytes + 5);
	if (fork.storageType > 3 || (!fork.storageType && (fork.keyBlock || fork.blocksUsed || fork.eof)))
		throw io_error("Invalid ProDOS extended-file mini entry");
	return fork;
}

void Storage::readExtendedEntry(Entry& entry) const
{
	try
	{
		if (!entry.keyBlock || entry.keyBlock >= m_totalBlocks)
			throw io_error("ProDOS extended key block is outside the volume");
		const auto block = readBlock(entry.keyBlock);
		entry.dataFork = readMiniEntry(block.data());
		entry.resourceFork = readMiniEntry(block.data() + 256);
		// ProDOS 8 Technical Note #25: up to two records follow the data fork's mini entry, each with its size ($12), its
		// type (1: the first 16 bytes of the Finder information, 2: the second 16) and the bytes. Either may be missing.
		for (size_t record = 8; record <= 26; record += 18)
		{
			const uint8_t type = block[record + 1];
			if (block[record] == 0x12 && (type == 1 || type == 2))
				std::copy_n(block.begin() + record + 2, 16, entry.finderInfo.begin() + (type - 1) * 16);
		}
		entry.hasStoredFinderInfo = std::any_of(entry.finderInfo.begin(), entry.finderInfo.end(),
			[](uint8_t byte) { return byte != 0; });
	}
	catch (const io_error& error)
	{
		entry.forkError = error.what();
	}
}

Directory Storage::readDirectory(uint16_t keyBlock) const
{
	if (!keyBlock || keyBlock >= m_totalBlocks)
		throw io_error("ProDOS directory key block is outside the volume");
	Directory directory;
	directory.keyBlock = keyBlock;
	std::vector<bool> visited(m_totalBlocks);
	uint16_t blockNumber = keyBlock;
	uint16_t previous = 0;
	uint8_t entryLength = 0;
	uint8_t entriesPerBlock = 0;
	bool first = true;
	uint32_t slotNumber = 0;

	while (blockNumber)
	{
		if (blockNumber >= m_totalBlocks)
			throw io_error("ProDOS directory chain leaves the volume");
		if (visited[blockNumber])
			throw io_error("Loop in ProDOS directory chain");
		visited[blockNumber] = true;
		const auto block = readBlock(blockNumber);
		if (little16(block.data()) != previous)
			throw io_error("Invalid ProDOS directory previous-block pointer");

		if (first)
		{
			const uint8_t* header = block.data() + EntryStart;
			const uint8_t wantedType = keyBlock == RootBlock ? 0x0f : 0x0e;
			if ((header[0] >> 4) != wantedType)
				throw io_error("Invalid ProDOS directory header storage type");
			entryLength = header[31];
			entriesPerBlock = header[32];
			if (entryLength < MinimumEntryLength || !entriesPerBlock ||
				entriesPerBlock > (BlockSize - EntryStart) / entryLength)
				throw io_error("Invalid ProDOS directory entry geometry");
		}

		for (uint8_t index = first ? 1 : 0; index < entriesPerBlock; ++index, ++slotNumber)
		{
			const uint8_t* bytes = block.data() + EntryStart + size_t(index) * entryLength;
			const uint8_t storageType = bytes[0] >> 4;
			const uint8_t nameLength = bytes[0] & 0x0f;
			if (!storageType)
				continue;
			if (!nameLength || nameLength > 15 || storageType == 0x0e || storageType == 0x0f)
				continue;

			Entry entry;
			entry.storageType = storageType;
			entry.fileType = bytes[16];
			entry.keyBlock = little16(bytes + 17);
			entry.blocksUsed = little16(bytes + 19);
			entry.eof = little24(bytes + 21);
			entry.createdDate = little16(bytes + 24);
			entry.createdTime = little16(bytes + 26);
			entry.access = bytes[30];
			entry.auxiliaryType = little16(bytes + 31);
			entry.modifiedDate = little16(bytes + 33);
			entry.modifiedTime = little16(bytes + 35);
			entry.headerBlock = little16(bytes + 37);
			entry.slot = slotNumber;
			entry.storedName.assign(reinterpret_cast<const char*>(bytes + 1), nameLength);
			entry.name = decodedName(bytes, FileCaseBits);
			if (storageType >= 1 && storageType <= 4)
			{
				entry.dataFork.storageType = storageType;
				entry.dataFork.keyBlock = entry.keyBlock;
				entry.dataFork.blocksUsed = entry.blocksUsed;
				entry.dataFork.eof = entry.eof;
			}
			else if (storageType == 5)
				readExtendedEntry(entry);
			else if (storageType != 0x0d)
				entry.forkError = "Unsupported ProDOS storage type " + std::to_string(storageType);
			directory.entries.push_back(std::move(entry));
		}

		previous = blockNumber;
		blockNumber = little16(block.data() + 2);
		first = false;
	}
	return directory;
}

std::vector<uint16_t> Storage::forkBlocks(const ForkInfo& fork) const
{
	uint64_t capacity = 0;
	switch (fork.storageType)
	{
		case 0: capacity = 0; break;
		case 1: capacity = BlockSize; break;
		case 2: capacity = 256 * BlockSize; break;
		case 3: capacity = uint64_t(256) * 256 * BlockSize; break;
		case 4: capacity = uint64_t(fork.blocksUsed) * BlockSize; break;
		default: throw io_error("Unsupported ProDOS file storage type");
	}
	if (fork.eof > capacity)
		throw io_error("ProDOS file EOF exceeds its storage type");
	if (fork.blocksUsed > m_totalBlocks)
		throw io_error("ProDOS file block count exceeds the volume");
	const uint32_t count = (fork.eof + BlockSize - 1) / BlockSize;
	std::vector<uint16_t> output;
	output.reserve(count);
	if (!count)
		return output;
	if (!fork.keyBlock || fork.keyBlock >= m_totalBlocks)
		throw io_error("ProDOS file key block is outside the volume");
	if (fork.storageType == 1)
		output.push_back(fork.keyBlock);
	else if (fork.storageType == 4)
	{
		if (count > m_totalBlocks - fork.keyBlock)
			throw io_error("ProDOS Pascal area leaves the volume");
		for (uint32_t index = 0; index < count; ++index)
			output.push_back(fork.keyBlock + index);
	}
	else if (fork.storageType == 2)
	{
		const auto index = readBlock(fork.keyBlock);
		for (uint32_t i = 0; i < count; ++i)
		{
			const uint16_t block = uint16_t(index[i]) | uint16_t(index[256 + i]) << 8;
			if (block >= m_totalBlocks && block)
				throw io_error("ProDOS index block points outside the volume");
			output.push_back(block);
		}
	}
	else if (fork.storageType == 3)
	{
		const auto master = readBlock(fork.keyBlock);
		for (uint32_t group = 0; output.size() < count; ++group)
		{
			const uint16_t indexBlock = uint16_t(master[group]) | uint16_t(master[256 + group]) << 8;
			const uint32_t inGroup = std::min<uint32_t>(256, count - output.size());
			if (!indexBlock)
			{
				output.insert(output.end(), inGroup, 0);
				continue;
			}
			if (indexBlock >= m_totalBlocks)
				throw io_error("ProDOS master index points outside the volume");
			const auto index = readBlock(indexBlock);
			for (uint32_t i = 0; i < inGroup; ++i)
			{
				const uint16_t block = uint16_t(index[i]) | uint16_t(index[256 + i]) << 8;
				if (block >= m_totalBlocks && block)
					throw io_error("ProDOS index block points outside the volume");
				output.push_back(block);
			}
		}
	}
	return output;
}

std::shared_ptr<Reader> Storage::openFork(const ForkInfo& fork) const
{
	return std::make_shared<ForkReader>(m_reader, fork.eof, forkBlocks(fork));
}

uint16_t Storage::freeBlocks() const
{
	const uint32_t bytesNeeded = (uint32_t(m_totalBlocks) + 7) / 8;
	uint32_t free = 0;
	for (uint32_t offset = 0; offset < bytesNeeded; offset += BlockSize)
	{
		const auto block = readBlock(m_bitmapBlock + offset / BlockSize);
		const uint32_t bytes = std::min<uint32_t>(BlockSize, bytesNeeded - offset);
		for (uint32_t byte = 0; byte < bytes; ++byte)
		{
			for (unsigned bit = 0; bit < 8 && offset * 8 + byte * 8 + bit < m_totalBlocks; ++bit)
				free += (block[byte] >> (7 - bit)) & 1;
		}
	}
	return free;
}
}
