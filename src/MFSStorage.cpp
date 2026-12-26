// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "MFSStorage.h"
#include "exceptions.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <set>
#include <utility>

namespace MFS
{
namespace
{
constexpr uint32_t SectorSize = 512;
constexpr uint64_t MDBOffset = 2 * SectorSize;
constexpr uint64_t AllocationMapOffset = MDBOffset + 64;
constexpr uint16_t Signature = 0xd2d7;
constexpr size_t DirectoryRecordFixedSize = 51;

template<typename T>
T bigEndian(const uint8_t* bytes)
{
	T value = 0;
	for (size_t i = 0; i < sizeof(value); ++i)
		value = (value << 8) | bytes[i];
	return value;
}

struct ForkRun
{
	uint64_t logicalStart;
	uint64_t logicalEnd;
	uint64_t physicalStart;
};

class ForkReader final : public Reader
{
public:
	ForkReader(std::shared_ptr<Reader> reader, uint64_t logicalSize, std::vector<ForkRun> runs)
		: m_reader(std::move(reader)), m_logicalSize(logicalSize), m_runs(std::move(runs))
	{
	}

	int32_t read(void* buffer, int32_t count, uint64_t offset) override
	{
		if (count < 0)
			throw io_error("Negative MFS fork read length");
		if (count == 0 || offset >= m_logicalSize)
			return 0;

		const uint64_t end = offset + std::min<uint64_t>(count, m_logicalSize - offset);
		auto run = std::upper_bound(m_runs.begin(), m_runs.end(), offset,
			[](uint64_t position, const ForkRun& candidate) { return position < candidate.logicalEnd; });
		int32_t done = 0;
		while (offset < end)
		{
			if (run == m_runs.end() || offset < run->logicalStart)
				throw io_error("MFS fork has an unmapped range");
			const uint64_t physicalOffset = run->physicalStart + offset - run->logicalStart;
			const int32_t chunk = std::min<uint64_t>(end, run->logicalEnd) - offset;
			if (m_reader->read(static_cast<char*>(buffer) + done, chunk, physicalOffset) != chunk)
				throw io_error("Short read from MFS fork");
			done += chunk;
			offset += chunk;
			++run;
		}
		return done;
	}

	uint64_t length() override { return m_logicalSize; }

private:
	std::shared_ptr<Reader> m_reader;
	uint64_t m_logicalSize;
	std::vector<ForkRun> m_runs;
};

ForkInfo readFork(const uint8_t* record, size_t startOffset, size_t logicalOffset, size_t physicalOffset)
{
	ForkInfo fork;
	fork.firstBlock = bigEndian<uint16_t>(record + startOffset);
	fork.logicalSize = bigEndian<uint32_t>(record + logicalOffset);
	fork.physicalSize = bigEndian<uint32_t>(record + physicalOffset);
	return fork;
}
}

bool Entry::hasFinderInfo() const
{
	return std::any_of(finderInfo.begin(), finderInfo.end(), [](uint8_t byte) { return byte != 0; });
}

Storage::Storage(std::shared_ptr<Reader> reader)
	: m_reader(std::move(reader))
{
	std::array<uint8_t, 64> header;
	if (m_reader->read(header.data(), header.size(), MDBOffset) != int32_t(header.size()) ||
			bigEndian<uint16_t>(header.data()) != Signature)
		throw io_error("Invalid MFS master directory block");

	m_created = bigEndian<uint32_t>(&header[2]);
	m_backedUp = bigEndian<uint32_t>(&header[6]);
	const uint32_t recordedFiles = bigEndian<uint16_t>(&header[12]);
	const uint32_t directoryStart = bigEndian<uint16_t>(&header[14]);
	const uint32_t directoryBlocks = bigEndian<uint16_t>(&header[16]);
	m_totalBlocks = bigEndian<uint16_t>(&header[18]);
	m_blockSize = bigEndian<uint32_t>(&header[20]);
	const uint32_t allocationStart = bigEndian<uint16_t>(&header[28]);
	m_freeBlocks = bigEndian<uint16_t>(&header[34]);
	const uint8_t nameLength = header[36];
	if (nameLength == 0 || nameLength > 27)
		throw io_error("Invalid MFS volume name length");
	m_volumeName.assign(reinterpret_cast<const char*>(&header[37]), nameLength);

	const uint64_t length = m_reader->length();
	const uint64_t directoryOffset = uint64_t(directoryStart) * SectorSize;
	const uint64_t directorySize = uint64_t(directoryBlocks) * SectorSize;
	m_allocationBase = uint64_t(allocationStart) * SectorSize;
	if (m_blockSize == 0 || m_blockSize % SectorSize != 0 || m_totalBlocks == 0 || m_totalBlocks > 4094 ||
			m_freeBlocks > m_totalBlocks || directoryBlocks == 0 || directoryOffset > length ||
			directorySize > length - directoryOffset || m_allocationBase > length ||
			uint64_t(m_totalBlocks) * m_blockSize > length - m_allocationBase ||
			recordedFiles > directorySize / (DirectoryRecordFixedSize + 1))
		throw io_error("Invalid MFS volume geometry");

	const uint64_t mapSize = (uint64_t(m_totalBlocks) * 3 + 1) / 2;
	if (AllocationMapOffset > length || mapSize > length - AllocationMapOffset ||
			AllocationMapOffset + mapSize > directoryOffset)
		throw io_error("Invalid MFS allocation map extent");
	m_allocationMap.resize(mapSize);
	if (m_reader->read(m_allocationMap.data(), m_allocationMap.size(), AllocationMapOffset) !=
			int32_t(m_allocationMap.size()))
		throw io_error("Short MFS allocation map");

	std::set<uint32_t> fileIDs;
	std::array<uint8_t, SectorSize> block;
	for (uint32_t blockIndex = 0; blockIndex < directoryBlocks; ++blockIndex)
	{
		if (m_reader->read(block.data(), block.size(), directoryOffset + uint64_t(blockIndex) * SectorSize) !=
				int32_t(block.size()))
			throw io_error("Short MFS directory block");

		for (size_t offset = 0; offset + DirectoryRecordFixedSize + 1 <= block.size();)
		{
			const uint8_t flags = block[offset];
			const uint8_t fileNameLength = block[offset + 50];
			if (!(flags & 0x80) && fileNameLength == 0)
				break;
			const size_t unalignedSize = DirectoryRecordFixedSize + fileNameLength;
			const size_t recordSize = (unalignedSize + 1) & ~size_t(1);
			if (recordSize > block.size() - offset)
				throw io_error("MFS directory entry crosses a block boundary");

			if (flags & 0x80)
			{
				if (fileNameLength == 0)
					throw io_error("MFS directory entry has no name");
				const uint8_t* record = block.data() + offset;
				Entry entry;
				entry.flags = flags;
				std::copy_n(record + 2, 16, entry.finderInfo.begin());
				entry.fileID = bigEndian<uint32_t>(record + 18);
				entry.dataFork = readFork(record, 22, 24, 28);
				entry.resourceFork = readFork(record, 32, 34, 38);
				entry.created = bigEndian<uint32_t>(record + 42);
				entry.modified = bigEndian<uint32_t>(record + 46);
				entry.nameBytes.assign(reinterpret_cast<const char*>(record + 51), fileNameLength);
				if (entry.fileID == 0 || !fileIDs.insert(entry.fileID).second)
					throw io_error("Invalid or duplicate MFS file number");
				m_entries.push_back(std::move(entry));
				if (m_entries.size() > recordedFiles)
					throw io_error("MFS directory contains more files than recorded");
			}
			offset += recordSize;
		}
	}
	if (m_entries.size() != recordedFiles)
		throw io_error("MFS directory file count mismatch");

	// Validate both chains while the directory is being accepted, so a damaged image cannot become a mount
	// whose files fail only after an arbitrary lookup.
	for (const Entry& entry : m_entries)
	{
		openFork(entry.dataFork);
		openFork(entry.resourceFork);
	}
}

uint16_t Storage::allocationEntry(uint16_t block) const
{
	if (block < 2 || uint32_t(block) >= m_totalBlocks + 2)
		throw io_error("MFS allocation block is outside of the volume");
	const size_t index = block - 2;
	const size_t byte = index / 2 * 3;
	if ((index & 1) == 0)
		return uint16_t(m_allocationMap[byte]) << 4 | m_allocationMap[byte + 1] >> 4;
	return uint16_t(m_allocationMap[byte + 1] & 0x0f) << 8 | m_allocationMap[byte + 2];
}

std::shared_ptr<Reader> Storage::openFork(const ForkInfo& fork) const
{
	const uint64_t capacity = uint64_t(m_totalBlocks) * m_blockSize;
	if (fork.logicalSize > fork.physicalSize || fork.physicalSize > capacity ||
			fork.physicalSize % m_blockSize != 0)
		throw io_error("Invalid MFS fork size");
	if (fork.physicalSize == 0)
	{
		if (fork.firstBlock != 0 || fork.logicalSize != 0)
			throw io_error("Invalid empty MFS fork");
		return std::make_shared<ForkReader>(m_reader, 0, std::vector<ForkRun>());
	}
	if (fork.firstBlock < 2 || uint32_t(fork.firstBlock) >= m_totalBlocks + 2)
		throw io_error("Invalid first MFS allocation block");

	const uint32_t blocks = fork.physicalSize / m_blockSize;
	std::vector<bool> visited(m_totalBlocks);
	std::vector<ForkRun> runs;
	uint16_t block = fork.firstBlock;
	uint64_t logical = 0;
	for (uint32_t index = 0; index < blocks; ++index)
	{
		const size_t mapIndex = block - 2;
		if (visited[mapIndex])
			throw io_error("Loop in MFS allocation chain");
		visited[mapIndex] = true;
		const uint64_t physical = m_allocationBase + uint64_t(mapIndex) * m_blockSize;
		if (!runs.empty() && runs.back().physicalStart + (runs.back().logicalEnd - runs.back().logicalStart) == physical)
			runs.back().logicalEnd += m_blockSize;
		else
			runs.push_back({logical, logical + m_blockSize, physical});
		logical += m_blockSize;

		const uint16_t next = allocationEntry(block);
		if (index + 1 == blocks)
		{
			if (next != 1)
				throw io_error("MFS allocation chain exceeds its physical length");
		}
		else
		{
			if (next == 0)
				throw io_error("MFS allocation chain points to a free block");
			if (next == 1 || next < 2 || uint32_t(next) >= m_totalBlocks + 2)
				throw io_error("MFS allocation chain ends outside of the volume");
			block = next;
		}
	}
	return std::make_shared<ForkReader>(m_reader, fork.logicalSize, std::move(runs));
}
}
