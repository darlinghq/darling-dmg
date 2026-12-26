// Copyright (C) 2026 Lubos Dolezel
// SPDX-License-Identifier: GPL-3.0-or-later

#include "NDIFReader.h"
#include "ResourceFork.h"
#include "adc.h"
#include "be.h"
#include "exceptions.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>

namespace
{
constexpr uint32_t BCEMType = 0x6263656d;
constexpr uint16_t BCEMID = 128;
constexpr uint64_t SectorSize = 512;
constexpr uint64_t HeaderSize = 128;
constexpr uint64_t EntrySize = 12;
constexpr uint64_t MaximumBlockMap = 16 * 1024 * 1024;
constexpr uint64_t MaximumCompressedChunk = 64 * 1024 * 1024;
constexpr uint64_t MaximumDecodedChunk = 64 * 1024 * 1024;

uint16_t read16(const uint8_t* bytes)
{
	uint16_t value;
	std::memcpy(&value, bytes, sizeof(value));
	return be(value);
}

uint32_t read24(const uint8_t* bytes)
{
	return uint32_t(bytes[0]) << 16 | uint32_t(bytes[1]) << 8 | bytes[2];
}

uint32_t read32(const uint8_t* bytes)
{
	uint32_t value;
	std::memcpy(&value, bytes, sizeof(value));
	return be(value);
}

struct Chunk
{
	uint64_t start;
	uint64_t end;
	uint8_t type;
	uint64_t inputOffset;
	uint64_t inputLength;
};

class NDIFReader final : public Reader
{
public:
	NDIFReader(std::shared_ptr<Reader> data, const std::shared_ptr<Reader>& map)
		: m_data(std::move(data))
	{
		loadMap(map);
	}

	int32_t read(void* buffer, int32_t count, uint64_t offset) override
	{
		if (count < 0)
			throw io_error("Negative NDIF read length");
		if (count == 0 || offset >= m_length)
			return 0;

		const uint64_t end = offset + std::min<uint64_t>(count, m_length - offset);
		int32_t done = 0;
		while (offset < end)
		{
			auto found = std::upper_bound(m_chunks.begin(), m_chunks.end(), offset,
				[](uint64_t position, const Chunk& chunk) { return position < chunk.end; });
			if (found == m_chunks.end() || offset < found->start)
				throw io_error("NDIF block map has an unmapped range");
			const int32_t amount = std::min<uint64_t>(end, found->end) - offset;
			const uint64_t within = offset - found->start;
			if (found->type == 0)
				std::memset(static_cast<uint8_t*>(buffer) + done, 0, amount);
			else if (found->type == 2)
			{
				if (m_data->read(static_cast<uint8_t*>(buffer) + done, amount,
						found->inputOffset + within) != amount)
					throw io_error("Short read from stored NDIF chunk");
			}
			else
			{
				std::lock_guard<std::mutex> lock(m_cacheMutex);
				decode(*found);
				std::memcpy(static_cast<uint8_t*>(buffer) + done, m_decoded.data() + within, amount);
			}
			done += amount;
			offset += amount;
		}
		return done;
	}

	uint64_t length() override { return m_length; }

	void adviseOptimalBlock(uint64_t offset, uint64_t& start, uint64_t& end) override
	{
		if (offset >= m_length)
		{
			start = end = m_length;
			return;
		}
		auto found = std::upper_bound(m_chunks.begin(), m_chunks.end(), offset,
			[](uint64_t position, const Chunk& chunk) { return position < chunk.end; });
		start = found->start;
		end = found->end;
	}

private:
	void loadMap(const std::shared_ptr<Reader>& map)
	{
		const uint64_t mapLength = map->length();
		if (mapLength < HeaderSize)
			throw io_error("Truncated NDIF block map header");
		if (mapLength > MaximumBlockMap)
			throw io_error("NDIF block map exceeds the supported size limit");
		uint8_t header[HeaderSize];
		if (map->read(header, sizeof(header), 0) != sizeof(header))
			throw io_error("Cannot read NDIF block map header");
		const uint16_t version = read16(header);
		if (version < 10 || version > 12)
			throw function_not_implemented_error("Unsupported NDIF block map version");

		const uint64_t sectors = read32(header + 68);
		const uint64_t dataStart = read32(header + 76);
		const uint64_t entryCount = read32(header + 124);
		if (!sectors || sectors > std::numeric_limits<uint64_t>::max() / SectorSize)
			throw io_error("Invalid NDIF sector count");
		if (entryCount < 2 || entryCount > (mapLength - HeaderSize) / EntrySize ||
				HeaderSize + entryCount * EntrySize > mapLength)
			throw io_error("Invalid NDIF chunk count");

		std::vector<uint8_t> encoded(entryCount * EntrySize);
		if (map->read(encoded.data(), encoded.size(), HeaderSize) != int32_t(encoded.size()))
			throw io_error("Cannot read NDIF chunk table");

		struct InputRange { uint64_t start, end; };
		std::vector<InputRange> inputs;
		m_chunks.reserve(entryCount - 1);
		for (uint64_t index = 0; index < entryCount; ++index)
		{
			const uint8_t* entry = encoded.data() + index * EntrySize;
			const uint64_t startSector = read24(entry);
			const uint8_t type = entry[3];
			const uint64_t inputOffset = dataStart + read32(entry + 4);
			const uint64_t inputLength = read32(entry + 8);

			if (index == entryCount - 1)
			{
				if ((type != 0x7f && type != 0xff) || startSector != sectors)
					throw io_error("Invalid NDIF end marker");
				continue;
			}
			const uint64_t nextSector = read24(entry + EntrySize);
			if ((index == 0 && startSector != 0) || nextSector <= startSector || nextSector > sectors)
				throw io_error("Unsorted or empty NDIF chunk");

			const uint64_t decodedLength = (nextSector - startSector) * SectorSize;
			if (type == 2)
			{
				if (inputLength != decodedLength)
					throw io_error("Stored NDIF chunk length does not match its sectors");
			}
			else if (type == 0x83)
			{
				if (!inputLength || inputLength > MaximumCompressedChunk || decodedLength > MaximumDecodedChunk)
					throw io_error("NDIF ADC chunk exceeds the supported chunk limit");
			}
			else if (type == 0x80)
				throw function_not_implemented_error("NDIF KenCode compression is not supported");
			else if (type != 0)
			{
				char message[64];
				std::snprintf(message, sizeof(message), "Unsupported NDIF chunk type 0x%02x", type);
				throw function_not_implemented_error(message);
			}

			if (type != 0)
			{
				if (inputOffset > m_data->length() || inputLength > m_data->length() - inputOffset)
					throw io_error("NDIF chunk data lies outside the data fork");
				inputs.push_back({inputOffset, inputOffset + inputLength});
			}
			m_chunks.push_back({startSector * SectorSize, nextSector * SectorSize,
				type, inputOffset, inputLength});
		}

		std::sort(inputs.begin(), inputs.end(), [](const InputRange& left, const InputRange& right) {
			return left.start < right.start;
		});
		for (size_t index = 1; index < inputs.size(); ++index)
			if (inputs[index].start < inputs[index - 1].end)
				throw io_error("Overlapping NDIF chunk data");
		m_length = sectors * SectorSize;
	}

	void decode(const Chunk& chunk)
	{
		const size_t index = &chunk - m_chunks.data();
		if (m_cachedChunk == index)
			return;
		m_cachedChunk = std::numeric_limits<size_t>::max();
		std::vector<uint8_t> input(chunk.inputLength);
		if (m_data->read(input.data(), input.size(), chunk.inputOffset) != int32_t(input.size()))
			throw io_error("Short read from ADC-compressed NDIF chunk");

		const size_t expected = chunk.end - chunk.start;
		m_decoded.resize(expected);
		int written = 0;
		const int consumed = adc_decompress(static_cast<int>(input.size()), input.data(),
			static_cast<int>(m_decoded.size()),
			m_decoded.data(), 0, &written);
		if (consumed != int(input.size()) || written != int(expected))
			throw io_error("ADC-compressed NDIF chunk has the wrong decoded length");
		m_cachedChunk = index;
	}

	std::shared_ptr<Reader> m_data;
	std::vector<Chunk> m_chunks;
	uint64_t m_length = 0;
	std::vector<uint8_t> m_decoded;
	size_t m_cachedChunk = std::numeric_limits<size_t>::max();
	std::mutex m_cacheMutex;
};
}

std::shared_ptr<Reader> openNDIF(const std::shared_ptr<Reader>& dataFork,
	const std::shared_ptr<Reader>& resourceFork)
{
	if (!resourceFork || resourceFork->length() == 0)
		return nullptr;
	std::unique_ptr<ResourceFork> resources;
	try
	{
		resources.reset(new ResourceFork(resourceFork));
	}
	catch (const io_error&)
	{
		return nullptr;
	}
	auto map = resources->getResource(BCEMType, BCEMID);
	if (!map)
		return nullptr;
	return std::make_shared<NDIFReader>(dataFork, map);
}
