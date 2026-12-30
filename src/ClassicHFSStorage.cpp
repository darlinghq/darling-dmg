// SPDX-License-Identifier: GPL-3.0-or-later

#include "ClassicHFSStorage.h"
#include "be.h"
#include "exceptions.h"
#include "hfs.h"
#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

namespace ClassicHFS
{
namespace
{
constexpr uint32_t sectorSize = 512;
constexpr uint64_t mdbOffset = 2 * sectorSize;
constexpr uint32_t catalogCNID = 4;

struct ForkRun
{
	uint64_t logicalEnd;
	uint64_t byteCount;
	uint64_t physicalStart;
};

class ForkReader : public Reader
{
public:
	ForkReader(std::shared_ptr<Reader> reader, uint64_t logicalSize, std::vector<ForkRun> runs)
		: m_reader(std::move(reader)), m_logicalSize(logicalSize), m_runs(std::move(runs))
	{
	}

	int32_t read(void* buffer, int32_t count, uint64_t offset) override
	{
		if (count < 0)
			throw io_error("Negative classic HFS fork read length");
		if (count == 0 || offset >= m_logicalSize)
			return 0;

		const uint64_t end = offset + std::min<uint64_t>(count, m_logicalSize - offset);
		auto run = std::upper_bound(m_runs.begin(), m_runs.end(), offset,
			[](uint64_t position, const ForkRun& candidate) { return position < candidate.logicalEnd; });
		int32_t done = 0;
		while (offset < end)
		{
			const uint64_t logicalStart = run->logicalEnd - run->byteCount;
			const uint64_t physicalOffset = run->physicalStart + (offset - logicalStart);
			const int32_t chunk = std::min(end, run->logicalEnd) - offset;
			if (m_reader->read(static_cast<char*>(buffer) + done, chunk, physicalOffset) != chunk)
				throw io_error("Short read from classic HFS fork");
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

struct ForkMap
{
	uint64_t allocationBase;
	uint32_t blockSize;
	uint32_t totalBlocks;
	uint32_t mappedBlocks = 0;
	std::vector<ForkRun> runs;

	ForkMap(uint64_t base, uint32_t size, uint32_t total)
		: allocationBase(base), blockSize(size), totalBlocks(total)
	{
	}

	void append(const std::array<Extent, 3>& record)
	{
		bool hasTrailingEntry = false;
		for (const Extent& extent : record)
		{
			if (extent.blockCount == 0)
			{
				hasTrailingEntry = true;
				continue;
			}
			if (hasTrailingEntry || uint32_t(extent.startBlock) + extent.blockCount > totalBlocks ||
					extent.blockCount > totalBlocks - mappedBlocks)
				throw io_error("Invalid classic HFS extent");

			mappedBlocks += extent.blockCount;
			runs.push_back({byteCount(), uint64_t(extent.blockCount) * blockSize,
				allocationBase + uint64_t(extent.startBlock) * blockSize});
		}
	}

	uint64_t byteCount() const { return uint64_t(mappedBlocks) * blockSize; }
};

std::array<Extent, 3> decodeExtents(const HFSExtentRecord& record)
{
	std::array<Extent, 3> result;
	for (size_t i = 0; i < result.size(); ++i)
		result[i] = {be(record[i].startBlock), be(record[i].blockCount)};
	return result;
}

ForkInfo decodeMDBFork(uint32_t size, const HFSExtentRecord& record)
{
	return {size, size, decodeExtents(record)};
}

uint32_t extentFileID(Bytes key)
{
	// An extent key after the length byte is the fork type, CNID, and logical allocation block index.
	if (key.size != 7)
		throw io_error("Invalid classic HFS extent key length");
	uint32_t id;
	std::memcpy(&id, key.data + 1, sizeof(id));
	return be(id);
}
}

Storage::Storage(std::shared_ptr<Reader> reader)
	: m_reader(std::move(reader))
{
	HFSMasterDirectoryBlock mdb;
	if (m_reader->read(&mdb, sizeof(mdb), mdbOffset) != sizeof(mdb) || be(mdb.drSigWord) != HFS_SIGNATURE)
		throw io_error("Invalid classic HFS master directory block");

	const uint8_t nameLength = mdb.drVN[0];
	if (nameLength == 0 || nameLength >= sizeof(mdb.drVN))
		throw io_error("Invalid classic HFS volume name length");

	m_volumeName.assign(reinterpret_cast<const char*>(mdb.drVN + 1), nameLength);
	m_allocationBase = uint64_t(be(mdb.drAlBlSt)) * sectorSize;
	m_blockSize = be(mdb.drAlBlkSiz);
	m_totalBlocks = be(mdb.drNmAlBlks);
	m_freeBlocks = be(mdb.drFreeBks);
	m_fileCount = be(mdb.drFilCnt);
	m_folderCount = be(mdb.drDirCnt);
	const uint64_t backingLength = m_reader->length();
	if (m_blockSize == 0 || m_blockSize % sectorSize != 0 || m_totalBlocks == 0 || m_freeBlocks > m_totalBlocks ||
			m_allocationBase < mdbOffset + sectorSize || m_allocationBase > backingLength)
		throw io_error("Invalid classic HFS allocation geometry");

	const uint64_t allocationEnd = m_allocationBase + uint64_t(m_totalBlocks) * m_blockSize;
	if (allocationEnd > backingLength)
	{
		const uint64_t bitmapOffset = uint64_t(be(mdb.drVBMSt)) * sectorSize;
		const uint64_t bitmapBytes = (uint64_t(m_totalBlocks) + 7) / 8;
		const uint64_t bitmapSectors = (bitmapBytes + sectorSize - 1) / sectorSize;
		const uint64_t bitmapEnd = bitmapOffset + bitmapSectors * sectorSize;
		if (bitmapOffset < mdbOffset + sectorSize || bitmapEnd > m_allocationBase)
			throw io_error("Invalid classic HFS allocation geometry");
		std::vector<uint8_t> bitmap(bitmapBytes);
		if (m_reader->read(bitmap.data(), bitmap.size(), bitmapOffset) != int32_t(bitmap.size()))
			throw io_error("Short classic HFS volume bitmap read");
		for (uint32_t block = 0; block < m_totalBlocks; ++block)
		{
			if (!(bitmap[block / 8] & (0x80 >> (block % 8))))
				continue;
			const uint64_t end = m_allocationBase + (uint64_t(block) + 1) * m_blockSize;
			if (end > backingLength)
				throw io_error("Classic HFS image is shorter than an allocated block; "
					"it may be a Disk Copy image whose resource fork is missing");
		}
	}

	const auto overflow = decodeMDBFork(be(mdb.drXTFlSize), mdb.drXTExtRec);
	ForkMap overflowMap(m_allocationBase, m_blockSize, m_totalBlocks);
	overflowMap.append(overflow.extents);
	// The overflow file must be readable from its MDB extents before any additional extents can be looked up.
	if (overflow.logicalSize > overflowMap.byteCount())
		throw io_error("Classic HFS overflow tree is not covered by its MDB extents");
	m_overflow.reset(new BTree(std::make_shared<ForkReader>(m_reader, overflow.logicalSize, std::move(overflowMap.runs))));
	m_catalog = decodeMDBFork(be(mdb.drCTFlSize), mdb.drCTExtRec);
}

std::shared_ptr<Reader> Storage::catalogReader() const
{
	return openFork(catalogCNID, false, m_catalog);
}

std::shared_ptr<Reader> Storage::openFork(uint32_t cnid, bool resourceFork, const ForkInfo& fork) const
{
	if (fork.logicalSize > fork.physicalSize || fork.physicalSize > uint64_t(m_totalBlocks) * m_blockSize)
		throw io_error("Invalid classic HFS fork size");

	ForkMap map(m_allocationBase, m_blockSize, m_totalBlocks);
	map.append(fork.extents);
	if (fork.logicalSize > map.byteCount())
	{
		const uint8_t forkType = resourceFork ? 0xff : 0x00;
		m_overflow->visitPrefix(cnid, extentFileID, [&](Bytes key, Bytes data) {
			if (key.data[0] != 0x00 && key.data[0] != 0xff)
				throw io_error("Invalid classic HFS fork type in extent key");
			if (key.data[0] != forkType)
				return true;

			uint16_t logicalStart;
			std::memcpy(&logicalStart, key.data + 5, sizeof(logicalStart));
			if (be(logicalStart) != map.mappedBlocks)
				throw io_error("Out-of-sequence classic HFS overflow extent");

			HFSExtentRecord record;
			if (data.size < sizeof(record))
				throw io_error("Short classic HFS overflow extent record");
			std::memcpy(&record, data.data, sizeof(record));
			const auto extents = decodeExtents(record);
			if (extents[0].blockCount == 0)
				throw io_error("Empty classic HFS overflow extent record");
			map.append(extents);
			return true;
		});
	}
	if (fork.logicalSize > map.byteCount())
		throw io_error("Classic HFS extents do not cover the fork");
	return std::make_shared<ForkReader>(m_reader, fork.logicalSize, std::move(map.runs));
}
}
