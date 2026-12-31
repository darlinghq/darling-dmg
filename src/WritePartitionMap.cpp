// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "WritePartitionMap.h"
#include "AppleDisk.h"
#include "GPTDisk.h"
#include "apm.h"
#include "gpt.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>

namespace
{
constexpr uint64_t Alignment = 4096;
constexpr uint64_t MinimumVolume = 1024 * 1024;

GPT_GUID newGuid(int fd)
{
	GPT_GUID guid;
	for (size_t readBytes = 0; readBytes < sizeof(guid);)
	{
		const auto n = read(fd, reinterpret_cast<char*>(&guid) + readBytes, sizeof(guid) - readBytes);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			throw StorageError(n < 0 ? errno : EIO, "Generate GPT GUID");
		readBytes += n;
	}
	guid.data3 = le(uint16_t((le(guid.data3) & 0x0fff) | 0x4000));
	guid.data4[0] = (guid.data4[0] & 0x3f) | 0x80;
	return guid;
}

VolumeRange writeGPT(WritableStore& store)
{
	// UEFI specification, GUID Partition Table. Each table reserves 16 KiB.
	constexpr uint64_t sector = 512;
	constexpr uint32_t entries = 128;
	constexpr uint64_t tableSectors = entries * sizeof(GPTPartition) / sector;
	constexpr uint64_t firstUsable = 2 + tableSectors;
	constexpr uint64_t first = (firstUsable * sector + Alignment - 1) / Alignment * (Alignment / sector);
	const uint64_t sectors = store.length() / sector;
	if (sectors < first + tableSectors + 1 + MinimumVolume / sector)
		throw StorageError(ENOSPC, "Image too small for GPT and an HFS+ volume");
	const uint64_t backup = sectors - 1;
	const uint64_t lastUsable = backup - tableSectors - 1;
	const uint64_t end = (lastUsable + 1) / (Alignment / sector) * (Alignment / sector);
	if (end < first + MinimumVolume / sector)
		throw StorageError(ENOSPC, "Image too small for an aligned HFS+ volume");

	ProtectiveMBR mbr{};
	mbr.signature = MBR_SIGNATURE;
	mbr.partitions[0].type = MPT_GPT_FAKE_TYPE;
	mbr.partitions[0].chsFirst[1] = 2;
	memset(mbr.partitions[0].chsLast, 0xff, 3);
	mbr.partitions[0].lbaFirst = le(uint32_t(1));
	mbr.partitions[0].numSectors = le(uint32_t(std::min<uint64_t>(UINT32_MAX, sectors - 1)));

	GPT_GUID disk, partition;
	const int random = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
	if (random < 0)
		throw StorageError(errno, "Open random source for GPT GUIDs");
	try
	{
		disk = newGuid(random);
		partition = newGuid(random);
	}
	catch (...)
	{
		close(random);
		throw;
	}
	close(random);

	std::array<GPTPartition, entries> table{};
	table[0].typeGUID = {le(uint32_t(0x48465300)), 0, le(uint16_t(0x11aa)),
		{0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac}};
	table[0].partitionGUID = partition;
	table[0].firstLBA = le(first);
	table[0].lastLBA = le(end - 1);
	const char name[] = "disk image";
	for (size_t i = 0; name[i]; ++i)
		table[0].name[i] = le(uint16_t(name[i]));
	const uint32_t tableCRC = crc32(0, reinterpret_cast<const unsigned char*>(table.data()), sizeof(table));

	for (bool primary : {false, true})
	{
		std::array<unsigned char, sector> header{};
		auto put32 = [&](size_t at, uint32_t n) {
			n = le(n);
			memcpy(header.data() + at, &n, sizeof(n));
		};
		auto put64 = [&](size_t at, uint64_t n) {
			n = le(n);
			memcpy(header.data() + at, &n, sizeof(n));
		};
		const uint64_t here = primary ? 1 : backup;
		const uint64_t tableLBA = primary ? 2 : backup - tableSectors;
		memcpy(header.data(), GPT_SIGNATURE, 8);
		put32(8, 0x00010000);
		put32(12, 92);
		put64(24, here);
		put64(32, primary ? backup : 1);
		put64(40, firstUsable);
		put64(48, lastUsable);
		memcpy(header.data() + 56, &disk, sizeof(disk));
		put64(72, tableLBA);
		put32(80, entries);
		put32(84, sizeof(GPTPartition));
		put32(88, tableCRC);
		put32(16, crc32(0, header.data(), 92));
		store.write(table.data(), sizeof(table), tableLBA * sector);
		store.write(header.data(), header.size(), here * sector);
	}
	store.write(&mbr, sizeof(mbr), 0);
	return {first * sector, (end - first) * sector};
}

VolumeRange writeApple(WritableStore& store)
{
	// Apple Partition Map uses a driver descriptor and one map entry per partition.
	const uint64_t sector = store.length() / 512 <= UINT32_MAX ? 512 : 4096;
	const uint64_t sectors = store.length() / sector;
	const uint64_t first = Alignment / sector * ((3 * sector + Alignment - 1) / Alignment);
	const uint64_t end = sectors / (Alignment / sector) * (Alignment / sector);
	if (sectors > UINT32_MAX)
		throw StorageError(EFBIG, "Image too large for Apple Partition Map");
	if (end < first + MinimumVolume / sector)
		throw StorageError(ENOSPC, "Image too small for Apple Partition Map and an HFS+ volume");

	Block0 descriptor{};
	descriptor.sbSig = be(BLOCK0_SIGNATURE);
	descriptor.sbBlkSize = be(uint16_t(sector));
	descriptor.sbBlkCount = be(uint32_t(sectors));
	std::array<char, Alignment> block{};
	memcpy(block.data(), &descriptor, sizeof(descriptor));
	store.write(block.data(), sector, 0);
	for (uint32_t slot : {1, 2})
	{
		const bool map = slot == 1;
		DPME entry{};
		entry.dpme_signature = be(DPME_SIGNATURE);
		entry.dpme_map_entries = be(uint32_t(2));
		entry.dpme_pblock_start = be(uint32_t(map ? 1 : first));
		entry.dpme_pblocks = entry.dpme_lblocks = be(uint32_t(map ? first - 1 : end - first));
		strcpy(entry.dpme_name, map ? "Apple" : "disk image");
		strcpy(entry.dpme_type, map ? "Apple_partition_map" : "Apple_HFS");
		entry.dpme_flags = be(uint32_t(map ? 0x03 : 0x33));
		block.fill(0);
		memcpy(block.data(), &entry, sizeof(entry));
		store.write(block.data(), sector, slot * sector);
	}
	return {first * sector, (end - first) * sector};
}
template<typename T> T getLE(const void* data, size_t offset)
{
	T value;
	memcpy(&value, static_cast<const char*>(data) + offset, sizeof(value));
	return le(value);
}

void requireMap(bool condition)
{
	if (!condition)
		throw StorageError(EROFS, "Invalid HFS+ disk partition map");
}

std::vector<uint8_t> checkedGPT(Reader& image, uint32_t sector, uint64_t lba)
{
	// UEFI specification. Bound the table before reading entries or using any LBA.
	const uint64_t blocks = image.length() / sector;
	std::vector<uint8_t> hdr(sector);
	requireMap(blocks >= 3 && lba < blocks &&
		image.read(hdr.data(), hdr.size(), lba * sector) == int32_t(hdr.size()));
	const uint32_t headerSize = getLE<uint32_t>(hdr.data(), 12);
	const uint32_t headerCRC = getLE<uint32_t>(hdr.data(), 16);
	requireMap(!memcmp(hdr.data(), GPT_SIGNATURE, 8) &&
		getLE<uint32_t>(hdr.data(), 8) == 0x10000 && headerSize >= 92 && headerSize <= sector);
	std::fill(hdr.begin() + 16, hdr.begin() + 20, 0);
	requireMap(crc32(0, hdr.data(), headerSize) == headerCRC);
	return hdr;
}

std::vector<uint8_t> checkedTable(Reader& image, const std::vector<uint8_t>& hdr,
	uint32_t sector, uint64_t lba)
{
	const uint64_t blocks = image.length() / sector;
	const uint64_t table = getLE<uint64_t>(hdr.data(), 72);
	const uint64_t first = getLE<uint64_t>(hdr.data(), 40), last = getLE<uint64_t>(hdr.data(), 48);
	const uint32_t entries = getLE<uint32_t>(hdr.data(), 80), width = getLE<uint32_t>(hdr.data(), 84);
	const uint64_t tableBytes = uint64_t(entries) * width;
	requireMap(entries && width >= sizeof(GPTPartition) && !(width & (width - 1)) &&
		tableBytes <= 2 * 1024 * 1024 && first > 1 && first <= last && last < blocks - 1 &&
		table > 1 && table < blocks - 1);
	const uint64_t tableBlocks = (tableBytes - 1) / sector + 1;
	requireMap(tableBlocks <= (blocks - 1) - table &&
		(lba == 1 ? table + tableBlocks <= first : table > last));
	requireMap(getLE<uint64_t>(hdr.data(), 24) == lba &&
		getLE<uint64_t>(hdr.data(), 32) == (lba == 1 ? blocks - 1 : 1));
	std::vector<uint8_t> data(tableBytes);
	requireMap(image.read(data.data(), data.size(), table * sector) == int32_t(data.size()) &&
		crc32(0, data.data(), data.size()) == getLE<uint32_t>(hdr.data(), 88));
	return data;
}

VolumeRange locateGPT(Reader& image)
{
	uint32_t sector = 512;
	char signature[8];
	if (image.read(signature, sizeof(signature), 512) != sizeof(signature) || memcmp(signature, GPT_SIGNATURE, 8))
		sector = 4096;
	const auto primary = checkedGPT(image, sector, 1);
	const uint64_t back = image.length() / sector - 1;
	const auto backup = checkedGPT(image, sector, back);
	requireMap(!memcmp(primary.data() + 40, backup.data() + 40, 32) &&
		!memcmp(primary.data() + 80, backup.data() + 80, 12));
	const auto table = checkedTable(image, primary, sector, 1);
	requireMap(table == checkedTable(image, backup, sector, back));
	const uint32_t width = getLE<uint32_t>(primary.data(), 84);
	const uint64_t first = getLE<uint64_t>(primary.data(), 40), last = getLE<uint64_t>(primary.data(), 48);
	const uint8_t hfsType[] = {0, 0x53, 0x46, 0x48, 0, 0, 0xaa, 0x11, 0xaa, 0x11, 0, 0x30, 0x65, 0x43, 0xec, 0xac};
	std::vector<VolumeRange> ranges;
	VolumeRange result{};
	for (size_t offset = 0; offset < table.size(); offset += width)
	{
		const auto* entry = table.data() + offset;
		static const uint8_t zero[16]{};
		if (!memcmp(entry, zero, sizeof(zero)))
			continue;
		const uint64_t begin = getLE<uint64_t>(entry, 32), end = getLE<uint64_t>(entry, 40);
		requireMap(begin >= first && begin <= end && end <= last);
		const VolumeRange part{begin * sector, (end - begin + 1) * sector};
		ranges.push_back(part);
		if (!result.length && !memcmp(entry, hfsType, sizeof(hfsType)))
			result = part;
	}
	std::sort(ranges.begin(), ranges.end(), [](const VolumeRange& a, const VolumeRange& b) { return a.offset < b.offset; });
	for (size_t i = 1; i < ranges.size(); ++i)
		requireMap(ranges[i - 1].offset + ranges[i - 1].length <= ranges[i].offset);
	return result;
}

VolumeRange locateApple(Reader& image)
{
	// Apple Partition Map. Map entries include an entry describing the table itself.
	Block0 header{};
	requireMap(image.read(&header, sizeof(header), 0) == sizeof(header) && be(header.sbSig) == BLOCK0_SIGNATURE);
	const uint32_t sector = be(header.sbBlkSize);
	requireMap(sector >= 512 && sector <= 4096 && !(sector & (sector - 1)));
	const uint64_t length = image.length() / sector;
	const uint32_t blocks = be(header.sbBlkCount);
	requireMap(blocks >= 3 && blocks <= length);
	DPME first{};
	requireMap(image.read(&first, sizeof(first), sector) == sizeof(first) && be(first.dpme_signature) == DPME_SIGNATURE);
	const uint32_t entries = be(first.dpme_map_entries);
	requireMap(entries && entries < blocks && entries <= 4096 && be(first.dpme_pblock_start) == 1 &&
		be(first.dpme_pblocks) >= entries && be(first.dpme_pblocks) < blocks &&
		!strncmp(first.dpme_type, "Apple_partition_map", sizeof(first.dpme_type)));
	VolumeRange found{};
	std::vector<VolumeRange> ranges;
	for (uint32_t slot = 1; slot <= entries; ++slot)
	{
		DPME entry{};
		requireMap(image.read(&entry, sizeof(entry), uint64_t(slot) * sector) == sizeof(entry) &&
			be(entry.dpme_signature) == DPME_SIGNATURE && be(entry.dpme_map_entries) == entries);
		const uint32_t start = be(entry.dpme_pblock_start), count = be(entry.dpme_pblocks);
		requireMap(start && start < blocks && count && count <= blocks - start);
		const VolumeRange range{uint64_t(start) * sector, uint64_t(count) * sector};
		ranges.push_back(range);
		if (!found.length && (!strncmp(entry.dpme_type, "Apple_HFS", sizeof(entry.dpme_type)) ||
			!strncmp(entry.dpme_type, "Apple_HFSX", sizeof(entry.dpme_type))))
			found = range;
	}
	std::sort(ranges.begin(), ranges.end(), [](const VolumeRange& a, const VolumeRange& b) { return a.offset < b.offset; });
	for (size_t i = 1; i < ranges.size(); ++i)
		requireMap(ranges[i - 1].offset + ranges[i - 1].length <= ranges[i].offset);
	return found;
}

}

VolumeRange writePartitionMap(WritableStore& store, PartitionMap map)
{
	switch (map)
	{
		case PartitionMap::None: return {0, store.length()};
		case PartitionMap::GPT: return writeGPT(store);
		case PartitionMap::Apple: return writeApple(store);
	}
	throw StorageError(EINVAL, "Unknown partition map");
}

VolumeRange findHFSPartition(const std::shared_ptr<Reader>& store)
{
	VolumeRange range{};
	if (GPTDisk::isGPTDisk(store))
		range = locateGPT(*store);
	else if (AppleDisk::isAppleDisk(store))
		range = locateApple(*store);
	else
	{
		// TN1150. Extra backing sectors after an unpartitioned volume are outside its allocation space.
		HFSPlusVolumeHeader header{};
		const uint64_t length = store->length();
		if (store->read(&header, sizeof(header), 1024) == sizeof(header) &&
			(be(header.signature) == HFSP_SIGNATURE || be(header.signature) == HFSX_SIGNATURE))
		{
			const uint64_t volumeLength = uint64_t(be(header.blockSize)) * be(header.totalBlocks);
			if (volumeLength >= MinimumVolume && volumeLength <= length)
				return {0, volumeLength};
		}
		return {0, length};
	}
	if (!range.length)
		throw StorageError(ENOENT, "Image has no HFS+ partition");
	return range;
}
