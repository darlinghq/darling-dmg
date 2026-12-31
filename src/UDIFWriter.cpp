// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "UDIFWriter.h"
#include "AppleDisk.h"
#include "DMGDisk.h"
#include "GPTDisk.h"
#include "be.h"
#include "hfsplus.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <limits>
#include <zlib.h>

namespace
{
constexpr uint64_t Sector = 512;
constexpr uint64_t MiB = 1024 * 1024;
constexpr size_t MaxRuns = 200000;

void readExact(Reader& input, void* bytes, int32_t count, uint64_t offset)
{
	if (input.read(bytes, count, offset) != count)
		throw StorageError(EIO, "Short read of disk image payload");
}

void append(WritableStore& store, const void* data, size_t count)
{
	const uint64_t offset = store.length();
	if (count > INT32_MAX || count > uint64_t(INT64_MAX) - offset)
		throw StorageError(EFBIG, "UDIF file exceeds the backing file limit");
	store.grow(offset + count);
	store.write(data, count, offset);
}

UDIFChecksum checksum(uint32_t value)
{
	// Type 2 is CRC-32.
	UDIFChecksum result{};
	result.type = be(uint32_t(2));
	result.size = be(uint32_t(32));
	result.data[0] = be(value);
	return result;
}

BLKXRun run(RunType kind, uint64_t relative, uint64_t length, uint64_t offset, uint64_t stored)
{
	return {be(uint32_t(kind)), 0, be(relative / Sector), be(length / Sector), be(offset), be(stored)};
}

struct Region
{
	uint64_t offset, length;
	int id;
	std::string name;
};

// One region per partition and per gap, as hdiutil on macOS 26.7.3 divides and names them. The block with the
// partition scheme has ID -1.
class RegionList
{
public:
	void add(uint64_t end, const std::string& name, const std::string& type)
	{
		if (end > m_end)
		{
			const std::string number = std::to_string(m_regions.size());
			m_regions.push_back({m_end, end - m_end, int(m_regions.size()) - m_scheme,
				name + " (" + type + " : " + number + ")"});
			m_end = end;
		}
	}
	void addScheme(uint64_t end, const std::string& name, const std::string& type)
	{
		m_scheme = 1;
		add(end, name, type);
	}
	uint64_t end() const { return m_end; }
	const std::vector<Region>& regions() const { return m_regions; }
private:
	std::vector<Region> m_regions;
	uint64_t m_end = 0;
	int m_scheme = 0;
};

std::string printable(std::string text)
{
	for (char& c : text)
		if (!isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-')
			c = '_';
	return text;
}

std::vector<Region> divide(Reader& input, bool& partitioned)
{
	const std::shared_ptr<Reader> disk(&input, [](Reader*) {});
	const uint64_t size = input.length();
	const bool gpt = GPTDisk::isGPTDisk(disk);
	RegionList list;
	std::vector<PartitionedDisk::Partition> parts;
	partitioned = true;
	if (gpt)
		parts = GPTDisk(disk).partitions();
	else if (AppleDisk::isAppleDisk(disk))
		parts = AppleDisk(disk).partitions();
	else
	{
		partitioned = false;
		uint16_t signature = 0;
		input.read(&signature, sizeof(signature), 1024);
		signature = be(signature);
		const bool hfs = signature == HFSP_SIGNATURE || signature == HFSX_SIGNATURE;
		list.add(size, "whole disk", hfs ? "Apple_HFS" : "unknown partition");
		return list.regions();
	}

	parts.erase(std::remove_if(parts.begin(), parts.end(), [&](const PartitionedDisk::Partition& part) {
		return part.type == "Apple_Free" || part.offset % Sector || part.size % Sector || part.offset < Sector ||
			part.offset >= size || !part.size || part.size > size - part.offset;
	}), parts.end());
	std::sort(parts.begin(), parts.end(), [](const PartitionedDisk::Partition& a, const PartitionedDisk::Partition& b) {
		return a.offset < b.offset;
	});

	// UEFI specification: the header is block 1, its table has at least 16 KiB, and both have a copy at the end.
	constexpr uint64_t table = 32 * Sector;
	const uint64_t start = parts.empty() ? size : parts.front().offset;
	if (gpt)
	{
		list.addScheme(Sector, "Protective Master Boot Record", "MBR");
		if (start >= 2 * Sector + table)
		{
			list.add(2 * Sector, "GPT Header", "Primary GPT Header");
			list.add(2 * Sector + table, "GPT Partition Data", "Primary GPT Table");
		}
	}
	else
		list.addScheme(Sector, "Driver Descriptor Map", "DDM");
	for (const auto& part : parts)
	{
		if (part.offset < list.end())
			continue;
		list.add(part.offset, "", "Apple_Free");
		list.add(part.offset + part.size, part.type == "Apple_partition_map" ? "Apple" : "disk image", printable(part.type));
	}
	if (gpt && size >= table + Sector && size - table - Sector >= list.end())
	{
		list.add(size - table - Sector, "", "Apple_Free");
		list.add(size - Sector, "GPT Partition Data", "Backup GPT Table");
		list.add(size, "GPT Header", "Backup GPT Header");
	}
	else
		list.add(size, "", "Apple_Free");
	return list.regions();
}

std::string blockTable(const Region& region, const std::vector<BLKXRun>& runs, uint32_t crc,
	uint32_t bufferSectors)
{
	BLKXTable table{};
	table.fUDIFBlocksSignature = be(uint32_t(0x6d697368));
	// Version 1 and attributes 0x0050 are what images made by hdiutil on macOS 26.7.3 carry.
	table.infoVersion = be(uint32_t(1));
	table.firstSectorNumber = be(region.offset / Sector);
	table.sectorCount = be(region.length / Sector);
	table.decompressBufferRequested = be(bufferSectors);
	table.blocksDescriptor = be(uint32_t(region.id));
	table.checksum = checksum(crc);
	table.blocksRunCount = be(uint32_t(runs.size()));
	std::vector<uint8_t> bytes(sizeof(table) + runs.size() * sizeof(BLKXRun));
	memcpy(bytes.data(), &table, sizeof(table));
	memcpy(bytes.data() + sizeof(table), runs.data(), runs.size() * sizeof(BLKXRun));
	return "<dict><key>Attributes</key><string>0x0050</string><key>ID</key><string>" +
		std::to_string(region.id) + "</string><key>CFName</key><string>" + region.name +
		"</string><key>Name</key><string>" + region.name +
		"</string><key>Data</key><data>" + DMGDisk::base64Encode(bytes) + "</data></dict>\n";
}
}

void copyImageBytes(Reader& input, WritableStore& output)
{
	const uint64_t size = input.length();
	output.grow(size);
	std::vector<uint8_t> bytes(MiB);
	for (uint64_t offset = 0; offset < size;)
	{
		const auto count = std::min<uint64_t>(bytes.size(), size - offset);
		readExact(input, bytes.data(), count, offset);
		if (std::any_of(bytes.begin(), bytes.begin() + count, [](uint8_t byte) { return byte != 0; }))
			output.write(bytes.data(), count, offset);
		offset += count;
	}
}

void writeUDIF(Reader& input, WritableStore& output, ImageFormat format)
{
	const bool zipped = format == ImageFormat::UDZO;
	const uint64_t size = input.length();
	if (!size || size % Sector || size > uint64_t(INT64_MAX))
		throw StorageError(EINVAL, "Invalid UDIF payload geometry");
	if (format != ImageFormat::UDRO && !zipped)
		throw StorageError(EINVAL, "Invalid UDIF output format");
	if (output.length())
		throw StorageError(EINVAL, "Unexpected UDIF output length");

	bool partitioned;
	const auto regions = divide(input, partitioned);
	const uint64_t chunk = std::max(MiB, (size / MaxRuns + MiB - 1) / MiB * MiB);
	if (chunk > 16 * MiB)
		throw StorageError(EFBIG, "Image is too large for bounded UDIF encoding");
	std::vector<uint8_t> bytes(chunk);
	std::vector<uint8_t> compressed(zipped ? compressBound(chunk) : 0);
	std::string xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		"<plist version=\"1.0\"><dict><key>resource-fork</key><dict><key>blkx</key><array>\n";
	uint32_t dataCRC = crc32(0, nullptr, 0), masterCRC = dataCRC;
	for (const auto& region : regions)
	{
		std::vector<BLKXRun> runs;
		uint32_t regionCRC = crc32(0, nullptr, 0);
		for (uint64_t relative = 0; relative < region.length;)
		{
			const auto count = std::min(chunk, region.length - relative);
			readExact(input, bytes.data(), count, region.offset + relative);
			regionCRC = crc32(regionCRC, bytes.data(), count);
			const auto offset = output.length();
			if (zipped && std::all_of(bytes.begin(), bytes.begin() + count, [](uint8_t byte) { return byte == 0; }))
				runs.push_back(run(RunType::ZeroFill, relative, count, offset, 0));
			else
			{
				const uint8_t* encoded = bytes.data();
				uLongf length = count;
				RunType type = RunType::Raw;
				if (zipped)
				{
					uLongf compressedSize = compressed.size();
					if (compress2(compressed.data(), &compressedSize, bytes.data(), count, Z_DEFAULT_COMPRESSION) != Z_OK)
						throw StorageError(EIO, "Cannot compress UDIF run");
					if (compressedSize < count)
					{
						encoded = compressed.data();
						length = compressedSize;
						type = RunType::Zlib;
					}
				}
				if (type == RunType::Raw && std::all_of(encoded, encoded + length, [](uint8_t byte) { return byte == 0; }))
					output.grow(offset + length);
				else
					append(output, encoded, length);
				dataCRC = crc32(dataCRC, encoded, length);
				runs.push_back(run(type, relative, count, offset, length));
			}
			relative += count;
		}
		runs.push_back(run(RunType::Terminator, region.length, 0, output.length(), 0));
		xml += blockTable(region, runs, regionCRC, chunk / Sector);
		const uint32_t stored = be(regionCRC);
		masterCRC = crc32(masterCRC, reinterpret_cast<const uint8_t*>(&stored), sizeof(stored));
	}
	xml += "</array></dict></dict></plist>\n";
	const uint64_t dataLength = output.length();
	append(output, xml.data(), xml.size());
	UDIFResourceFile trailer{};
	trailer.fUDIFSignature = be(uint32_t(UDIF_SIGNATURE));
	trailer.fUDIFVersion = be(uint32_t(4));
	trailer.fUDIFHeaderSize = be(uint32_t(sizeof(trailer)));
	trailer.fUDIFFlags = be(uint32_t(kUDIFFlagsFlattened));
	trailer.fUDIFDataForkLength = be(dataLength);
	trailer.fUDIFSegmentNumber = trailer.fUDIFSegmentCount = be(uint32_t(1));
	trailer.fUDIFXMLOffset = be(dataLength);
	trailer.fUDIFXMLLength = be(uint64_t(xml.size()));
	trailer.fUDIFImageVariant = be(uint32_t(partitioned ? kUDIFDeviceImageType : kUDIFPartitionImageType));
	trailer.fUDIFSectorCount = be(size / Sector);
	trailer.fUDIFDataForkChecksum = checksum(dataCRC);
	// The master checksum covers the regions' checksums in table order. Checked against an image made by
	// hdiutil on macOS 26.7.3.
	trailer.fUDIFMasterChecksum = checksum(masterCRC);
	append(output, &trailer, sizeof(trailer));
	output.flush();
}
