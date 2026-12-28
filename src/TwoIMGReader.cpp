// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "TwoIMGReader.h"
#include "SubReader.h"
#include "exceptions.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <string>

namespace
{
constexpr uint32_t HeaderSize = 64;
constexpr uint32_t KnownFields = 48; // the rest of the header is reserved
constexpr uint32_t SectorSize = 256;
constexpr uint32_t BlockSize = 512;
constexpr uint32_t DOSDiskSize = 35 * 16 * SectorSize;

uint16_t little16(const uint8_t* bytes)
{
	return uint16_t(bytes[0]) | uint16_t(bytes[1]) << 8;
}

uint32_t little32(const uint8_t* bytes)
{
	return uint32_t(bytes[0]) | uint32_t(bytes[1]) << 8 |
		uint32_t(bytes[2]) << 16 | uint32_t(bytes[3]) << 24;
}

class DOSOrderReader final : public Reader
{
public:
	explicit DOSOrderReader(std::shared_ptr<Reader> data) : m_data(std::move(data)) {}

	uint64_t length() override { return m_data->length(); }

	int32_t read(void* buffer, int32_t count, uint64_t offset) override
	{
		if (count < 0)
			throw io_error("Negative 2IMG disk read length");
		if (!count || offset >= length())
			return 0;
		count = std::min<uint64_t>(count, length() - offset);

		int32_t done = 0;
		while (done < count)
		{
			const uint64_t position = offset + done;
			const uint32_t block = position / BlockSize;
			const uint32_t inBlock = position % BlockSize;
			const uint32_t half = inBlock / SectorSize;
			const uint32_t inSector = inBlock % SectorSize;
			const uint32_t track = block / 8;
			const uint32_t blockInTrack = block % 8;
			// Apple II File Type Note $E0/$0130 gives the DOS-to-ProDOS sector interleave.
			static const uint8_t sectors[16] = {
				0, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 15
			};
			const uint32_t sector = sectors[blockInTrack * 2 + half];
			const uint64_t physical = (uint64_t(track) * 16 + sector) * SectorSize + inSector;
			const int32_t chunk = std::min<int32_t>(count - done, SectorSize - inSector);
			if (m_data->read(static_cast<uint8_t*>(buffer) + done, chunk, physical) != chunk)
				throw io_error("Short read from 2IMG DOS-order data");
			done += chunk;
		}
		return done;
	}

private:
	std::shared_ptr<Reader> m_data;
};
}

std::shared_ptr<Reader> open2IMG(const std::shared_ptr<Reader>& file)
{
	std::array<uint8_t, HeaderSize> header{};
	const int32_t got = file->read(header.data(), header.size(), 0);
	if (got < 4 || std::memcmp(header.data(), "2IMG", 4) != 0)
		return nullptr;
	if (got != int32_t(header.size()))
		throw io_error("Truncated 2IMG header");

	const uint16_t headerLength = little16(&header[8]);
	const uint16_t version = little16(&header[10]);
	const uint32_t format = little32(&header[12]);
	const uint32_t blocks = little32(&header[20]);
	const uint32_t dataOffset = little32(&header[24]);
	uint32_t dataLength = little32(&header[28]);
	const uint64_t fileLength = file->length();

	if (headerLength < KnownFields)
		throw io_error("2IMG header is shorter than its known fields");
	if (headerLength > fileLength)
		throw io_error("Truncated 2IMG extended header");
	if (version > 1)
		throw function_not_implemented_error("Unsupported 2IMG version " + std::to_string(version));
	if (format == 2)
		throw function_not_implemented_error("2IMG nibble data is not supported");
	if (format > 2)
		throw function_not_implemented_error("Unsupported 2IMG image format " + std::to_string(format));
	// The 2IMG description wants a block count of 0 unless the image is in ProDOS order, so a DOS-order image is measured
	// by its data length alone. A missing length or count is taken from the other.
	const uint64_t expectedLength = format == 0 ? DOSDiskSize : uint64_t(blocks) * BlockSize;
	if (!dataLength)
	{
		if (!expectedLength)
			throw io_error("2IMG header has neither a block count nor a data length");
		if (expectedLength > UINT32_MAX)
			throw io_error("2IMG block count is too large");
		dataLength = expectedLength;
	}
	if (format == 0 && dataLength != DOSDiskSize)
		throw io_error("2IMG DOS-order data is not a 140 KB disk");
	if (format == 1 && (dataLength % BlockSize || (blocks && dataLength != expectedLength)))
		throw io_error("2IMG data length does not match its block count");
	if (dataOffset < headerLength)
		throw io_error("2IMG data overlaps its header");
	if (dataOffset > fileLength)
		throw io_error("2IMG data offset is outside the file");
	if (dataLength > fileLength - dataOffset)
		throw io_error("Truncated 2IMG data");
	// the comment and the creator's data after the disk are not needed, so damage to them does not matter

	auto data = std::make_shared<SubReader>(file, dataOffset, dataLength);
	if (format == 1)
		return data;
	return std::make_shared<DOSOrderReader>(std::move(data));
}
