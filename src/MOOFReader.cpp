// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "MOOFReader.h"
#include "exceptions.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <list>
#include <mutex>
#include <utility>
#include <zlib.h>

namespace
{
constexpr unsigned BlockSize = 512;
constexpr unsigned MapSize = 160;
constexpr uint8_t BlankTrack = 255;

uint16_t little16(const uint8_t* bytes)
{
	return uint16_t(bytes[0]) | uint16_t(bytes[1]) << 8;
}

uint32_t little32(const uint8_t* bytes)
{
	return uint32_t(bytes[0]) | uint32_t(bytes[1]) << 8 |
		uint32_t(bytes[2]) << 16 | uint32_t(bytes[3]) << 24;
}

void readExact(Reader& reader, void* buffer, int32_t count, uint64_t offset, const char* message)
{
	if (reader.read(buffer, count, offset) != count)
		throw io_error(message);
}

struct Chunk
{
	uint64_t data = 0;
	uint32_t size = 0;

	void set(uint64_t offset, uint32_t length, const char* name)
	{
		if (data)
			throw io_error(std::string("Duplicate MOOF ") + name + " chunk");
		data = offset;
		size = length;
	}
};

std::string location(unsigned track, unsigned side)
{
	return "MOOF track " + std::to_string(track) + ", side " + std::to_string(side);
}
}

struct MOOFReader::State
{
	struct Decoded
	{
		unsigned index;
		std::vector<Floppy::Sector> sectors;
		std::array<const Floppy::Sector*, 18> blocks{};

		explicit Decoded(unsigned index) : index(index) {}
	};

	std::shared_ptr<Reader> file;
	Info info;
	std::array<uint8_t, MapSize> tmap, flux;
	std::array<uint8_t, MapSize * 8> entries;
	uint64_t tracksBegin, fileLength;
	std::mutex mutex;
	std::list<Decoded> cache;

	State(const std::shared_ptr<Reader>& reader, uint32_t crc);
	Floppy::Encoding encoding() const { return info.diskType == 3 ? Floppy::Encoding::MFM : Floppy::Encoding::GCR; }
	unsigned sides() const { return info.diskType == 1 ? 1 : 2; }
	Floppy::TrackBits bits(unsigned track, unsigned side);
	const Decoded& decoded(unsigned track, unsigned side);
};

MOOFReader::State::State(const std::shared_ptr<Reader>& reader, uint32_t crc) : file(reader)
{
	// MOOF 1.0 uses little-endian chunks and file-relative 512-byte track blocks.
	const uint64_t length = file->length();
	Chunk infoChunk, tmapChunk, tracksChunk;
	for (uint64_t offset = 12; offset < length;)
	{
		uint8_t header[8];
		if (length - offset < sizeof(header))
			throw io_error("Truncated MOOF chunk header");
		readExact(*file, header, sizeof(header), offset, "Cannot read MOOF chunk header");
		offset += sizeof(header);
		const uint32_t size = little32(header + 4);
		if (size > length - offset)
			throw io_error("MOOF chunk size extends past end of file");
		if (!std::memcmp(header, "INFO", 4))
			infoChunk.set(offset, size, "INFO");
		else if (!std::memcmp(header, "TMAP", 4))
			tmapChunk.set(offset, size, "TMAP");
		else if (!std::memcmp(header, "TRKS", 4))
			tracksChunk.set(offset, size, "TRKS");
		offset += size;
	}
	if (!infoChunk.data || !tmapChunk.data || !tracksChunk.data)
		throw io_error(std::string("Missing MOOF ") + (!infoChunk.data ? "INFO" : !tmapChunk.data ? "TMAP" : "TRKS") +
			" chunk");
	if (infoChunk.size < 60 || tmapChunk.size != tmap.size() || tracksChunk.size < entries.size())
		throw io_error("Invalid MOOF INFO, TMAP or TRKS chunk size");

	uint8_t fields[60];
	readExact(*file, fields, sizeof(fields), infoChunk.data, "Cannot read MOOF INFO chunk");
	info.version = fields[0];
	info.diskType = fields[1];
	info.writeProtected = fields[2] != 0;
	info.synchronized = fields[3] != 0;
	info.cellTicks = fields[4];
	info.creator.assign(reinterpret_cast<const char*>(fields + 5), 32);
	info.largestBitTrack = little16(fields + 38);
	info.fluxBlock = little16(fields + 40);
	info.largestFluxTrack = little16(fields + 42);
	if (!info.version)
		throw io_error("Unsupported MOOF INFO version 0");
	if (info.diskType < 1 || info.diskType > 3)
		throw io_error("Unsupported MOOF disk type " + std::to_string(info.diskType) +
			(info.diskType == 4 ? " (Twiggy)" : ""));

	// The FLUX map is used only if INFO gives both its block and the largest flux track, and its
	// block must be where a chunk of the list starts.
	flux.fill(BlankTrack);
	if (info.fluxBlock && info.largestFluxTrack)
	{
		if (!info.cellTicks)
			throw io_error("MOOF flux tracks have zero bit cell duration");
		const uint64_t target = uint64_t(info.fluxBlock) * BlockSize;
		uint64_t offset = 12;
		while (offset < target && length - offset >= 8)
		{
			uint8_t header[8];
			readExact(*file, header, sizeof(header), offset, "Cannot read MOOF chunk header");
			const auto size = little32(header + 4);
			if (size > length - offset - 8)
				throw io_error("MOOF chunk size extends past end of file");
			offset += 8 + uint64_t(size);
		}
		uint8_t header[8];
		if (offset != target || length - offset < sizeof(header) + flux.size())
			throw io_error("MOOF FLUX offset is outside the chunk list");
		readExact(*file, header, sizeof(header), offset, "Cannot read MOOF FLUX header");
		if (std::memcmp(header, "FLUX", 4) || little32(header + 4) != flux.size())
			throw io_error("Invalid MOOF FLUX chunk at INFO block");
		readExact(*file, flux.data(), flux.size(), offset + sizeof(header), "Cannot read MOOF FLUX map");
	}

	// A wrong CRC means damaged recordings or maps, so the image is refused rather than shown in part.
	if (crc)
	{
		// A nonzero CRC covers all bytes after the file header, even unrecognized chunks.
		uint8_t buffer[32768];
		uLong actual = crc32(0, Z_NULL, 0);
		for (uint64_t offset = 12; offset < length;)
		{
			const auto count = std::min<uint64_t>(sizeof(buffer), length - offset);
			readExact(*file, buffer, count, offset, "Truncated MOOF data while checking CRC-32");
			actual = crc32(actual, buffer, count);
			offset += count;
		}
		if (actual != crc)
			throw io_error("MOOF CRC-32 mismatch");
	}
	readExact(*file, tmap.data(), tmap.size(), tmapChunk.data, "Cannot read MOOF TMAP chunk");
	readExact(*file, entries.data(), entries.size(), tracksChunk.data, "Cannot read MOOF track table");
	tracksBegin = tracksChunk.data + entries.size();
	fileLength = length;
}

Floppy::TrackBits MOOFReader::State::bits(unsigned track, unsigned side)
{
	if (track >= 80 || side >= 2)
		throw io_error(location(track, side) + ": track address out of range");
	const unsigned index = track * 2 + side;
	const bool isFlux = flux[index] != BlankTrack;
	const unsigned entry = isFlux ? flux[index] : tmap[index];
	if (entry == BlankTrack)
		return {};
	if (entry >= MapSize)
		throw io_error(location(track, side) + ": invalid track map index");
	const uint8_t* fields = entries.data() + entry * 8;
	const unsigned first = little16(fields);
	const unsigned blocks = little16(fields + 2);
	const uint32_t count = little32(fields + 4);
	if (!first && !blocks && !count)
		throw io_error(location(track, side) + ": track map points to an unused entry");
	if (!blocks || !count)
		throw io_error(location(track, side) + ": zero-length track");
	const uint64_t start = uint64_t(first) * BlockSize;
	const uint64_t size = uint64_t(blocks) * BlockSize;
	// Blocks count from the start of the file and follow the track table.
	if (start < tracksBegin || start > fileLength || size > fileLength - start)
		throw io_error(location(track, side) + ": track blocks are outside the file");
	const uint64_t bytes = isFlux ? count : (uint64_t(count) + 7) / 8;
	if (bytes > size)
		throw io_error(location(track, side) + (isFlux ? ": flux byte count" : ": bit count") +
			" exceeds track blocks");
	if (count > Floppy::MaximumTrackBits)
		throw io_error(location(track, side) + ": track exceeds decoder length limit");
	Floppy::TrackBits result;
	result.count = count;
	result.bytes.resize(bytes);
	readExact(*file, result.bytes.data(), bytes, start, "Cannot read MOOF track data");
	if (isFlux)
		return Floppy::recoverFlux(result.bytes, info.cellTicks);
	return result;
}

const MOOFReader::State::Decoded& MOOFReader::State::decoded(unsigned track, unsigned side)
{
	const unsigned index = track * 2 + side;
	const auto cached = std::find_if(cache.begin(), cache.end(), [index](const Decoded& value) {
		return index == value.index;
	});
	if (cached != cache.end())
	{
		cache.splice(cache.begin(), cache, cached);
		return cache.front();
	}
	auto sectors = Floppy::decodeTrack(bits(track, side), encoding(), track, side);
	cache.emplace_front(index);
	if (cache.size() > 4)
		cache.pop_back();
	auto& result = cache.front();
	result.sectors = std::move(sectors);
	const bool gcr = encoding() == Floppy::Encoding::GCR;
	const unsigned first = gcr ? 0 : 1;
	const unsigned end = first + Floppy::sectorsPerTrack(encoding(), track);
	for (const auto& sector : result.sectors)
	{
		// What a block read accepts: a sector of this track with both fields intact. MFM clock errors
		// are left to the CRC. Of several good copies the first one counts.
		if (!sector.headerFound || !sector.dataFound || sector.track != track || sector.side != side ||
			sector.number < first || sector.number >= end || result.blocks[sector.number - first])
			continue;
		if (sector.headerChecksumGood && sector.headerEndGood && sector.dataChecksumGood && sector.dataEndGood &&
			sector.data.size() == BlockSize && (!gcr || sector.dataNumber == sector.number))
			result.blocks[sector.number - first] = &sector;
	}
	return result;
}

std::shared_ptr<MOOFReader> MOOFReader::open(const std::shared_ptr<Reader>& file)
{
	uint8_t header[12];
	const auto length = file->read(header, sizeof(header), 0);
	if (length < 4 || std::memcmp(header, "MOOF", 4))
		return nullptr;
	if (length != sizeof(header))
		throw io_error("Truncated MOOF header");
	if (std::memcmp(header + 4, "\xff\x0a\x0d\x0a", 4))
		throw io_error("Invalid MOOF signature");
	return std::shared_ptr<MOOFReader>(new MOOFReader(file, little32(header + 8)));
}

MOOFReader::MOOFReader(const std::shared_ptr<Reader>& file, uint32_t crc) : m_state(new State(file, crc)) {}
MOOFReader::~MOOFReader() = default;

const MOOFReader::Info& MOOFReader::info() const { return m_state->info; }

Floppy::TrackBits MOOFReader::trackBits(unsigned track, unsigned side)
{
	std::lock_guard<std::mutex> lock(m_state->mutex);
	return m_state->bits(track, side);
}

std::vector<Floppy::Sector> MOOFReader::trackSectors(unsigned track, unsigned side)
{
	if (track >= 80 || side >= 2)
		throw io_error(location(track, side) + ": track address out of range");
	std::lock_guard<std::mutex> lock(m_state->mutex);
	return m_state->decoded(track, side).sectors;
}

uint64_t MOOFReader::length()
{
	const unsigned blocks = info().diskType == 3 ? 2880 : 800 * m_state->sides();
	return uint64_t(blocks) * BlockSize;
}

int32_t MOOFReader::read(void* buffer, int32_t count, uint64_t offset)
{
	if (count < 0)
		throw io_error("Negative MOOF disk read length");
	if (!count || offset >= length())
		return 0;
	count = std::min<uint64_t>(count, length() - offset);
	std::lock_guard<std::mutex> lock(m_state->mutex);
	for (int32_t done = 0; done < count;)
	{
		const uint64_t position = offset + done;
		unsigned block = position / BlockSize;
		const unsigned sides = m_state->sides();
		const auto encoding = m_state->encoding();
		unsigned track = 0;
		unsigned perSide = Floppy::sectorsPerTrack(encoding, track);
		// Inside Macintosh orders logical blocks by cylinder, head, then sector number.
		while (block >= 16 * sides * perSide)
		{
			block -= 16 * sides * perSide;
			track += 16;
			perSide = Floppy::sectorsPerTrack(encoding, track);
		}
		track += block / (sides * perSide);
		const unsigned side = block / perSide % sides;
		const unsigned slot = block % perSide;
		const Floppy::Sector* sector;
		try
		{
			sector = m_state->decoded(track, side).blocks[slot];
		}
		catch (const io_error& error)
		{
			throw io_error(location(track, side) + ", sector " +
				std::to_string(slot + (encoding == Floppy::Encoding::MFM)) + ": " + error.what());
		}
		if (!sector)
			throw io_error(location(track, side) + ", sector " +
				std::to_string(slot + (encoding == Floppy::Encoding::MFM)) + ": missing or damaged");
		const unsigned within = position % BlockSize;
		const int32_t chunk = std::min<int32_t>(count - done, BlockSize - within);
		std::memcpy(static_cast<uint8_t*>(buffer) + done, sector->data.data() + within, chunk);
		done += chunk;
	}
	return count;
}
