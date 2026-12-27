// SPDX-License-Identifier: GPL-3.0-or-later
#include "HFSDecmpfsReader.h"
#include "be.h"
#include "exceptions.h"
#ifdef DARLING_DMG_APFS
#include <ApfsLib/Util.h>
#endif
#ifdef DARLING
#include <compression.h>
#endif
#include <algorithm>
#include <cstring>
#ifdef COMPILE_WITH_LZFSE
#include <lzfse.h>
#endif

namespace
{
constexpr uint32_t blockSize = 65536;
constexpr uint32_t maxBlocks = 1024 * 1024; // Same 64 GiB limit as HFSZlibReader.
using Type = DecmpfsCompressionType;

#ifdef DARLING_DMG_APFS
// Validate framing before calling the shared decoder, which takes the
// chunk lengths from the stream. Token validation belongs in apfs-fuse.
bool validBitmapFraming(const uint8_t* src, uint32_t size, uint32_t remaining)
{
	if (size < 4 || std::memcmp(src, "ZBM\x09", 4))
		return false;
	auto read24 = [](const uint8_t* p) { return uint32_t(p[0] | p[1] << 8 | p[2] << 16); };
	for (uint32_t pos = 4; size - pos >= 6; )
	{
		const auto* p = src + pos;
		const uint32_t bytes = read24(p), count = read24(p + 3);
		if (!count)
			return bytes == 6 && size - pos == 6 && !remaining;
		if (count > 32768 || count > remaining || bytes > size - pos)
			return false;
		if (bytes != count + 6)
		{
			if (bytes < 32)
				return false;
			const uint32_t distances = read24(p + 6), bitmaps = read24(p + 9), tokens = read24(p + 12);
			if (distances < 15 || distances > bitmaps || bitmaps > tokens ||
				tokens >= bytes - 17 || bytes - 17 - tokens > 2048)
				return false;
		}
		remaining -= count;
		pos += bytes;
	}
	return false;
}
#endif

void decode(Type type, uint8_t* src, uint32_t encoded, uint8_t* dst, uint32_t expected)
{
	const bool raw = type == Type::RawInline || type == Type::RawResourceFork;
	const bool lzvn = type == Type::LZVNInline || type == Type::LZVNResourceFork;
	const uint8_t storedMarker = lzvn ? 0x06 : 0xff;
	if (raw || src[0] == storedMarker)
	{
		if ((raw && src[0] != 0xcc) || encoded != expected + 1)
			throw io_error("Invalid stored decmpfs block");
		std::memcpy(dst, src + 1, expected);
		return;
	}

#ifdef DARLING
	if (type == Type::LZ4Inline || type == Type::LZ4ResourceFork)
	{
		// Apple-framed LZ4, including the bv4- stored form.
		if (compression_decode_buffer(dst, expected + 1, src, encoded, nullptr, COMPRESSION_LZ4) != expected)
			throw io_error("Incorrect decoded LZ4 block size");
		return;
	}
#endif
#ifdef DARLING_DMG_APFS
	if (type == Type::LZBitmapInline || type == Type::LZBitmapResourceFork)
	{
		if (!validBitmapFraming(src, encoded, expected))
			throw io_error("Invalid LZBITMAP frame");
		if (DecompressLZBITMAP(dst, expected, src, encoded) != expected)
			throw io_error("Incorrect decoded LZBITMAP block size");
		return;
	}
#endif
#ifdef COMPILE_WITH_LZFSE
	if (lzvn)
	{
		// Give the public LZFSE decoder one LZVN block and an end marker.
		// The caller reserves space on both sides of the payload.
		constexpr uint32_t lzvnMagic = 0x6e787662; // "bvxn" in little-endian order
		const uint32_t header[] = { le(lzvnMagic), le(expected), le(encoded) };
		std::memcpy(src + encoded, "bvx$", 4);
		src -= sizeof(header);
		std::memcpy(src, header, sizeof(header));
		encoded += sizeof(header) + 4;
	}
	// A full output buffer can also mean truncation. Leave one extra byte.
	if (lzfse_decode_buffer(dst, expected + 1, src, encoded, nullptr) != expected)
		throw io_error("Incorrect decoded decmpfs block size");
#else
	throw function_not_implemented_error("LZVN and LZFSE require liblzfse");
#endif
}
}

HFSDecmpfsReader::HFSDecmpfsReader(std::shared_ptr<Reader> source, uint64_t size, Type type)
	: m_source(source), m_size(size), m_type(type)
{
#ifndef DARLING
	if (type == Type::LZ4Inline || type == Type::LZ4ResourceFork)
		throw function_not_implemented_error("LZ4 needs libcompression");
#endif
#ifndef DARLING_DMG_APFS
	if (type == Type::LZBitmapInline || type == Type::LZBitmapResourceFork)
		throw function_not_implemented_error("LZBITMAP needs apfs-fuse");
#endif
#ifndef COMPILE_WITH_LZFSE
	if (type == Type::LZVNInline || type == Type::LZVNResourceFork ||
		type == Type::LZFSEInline || type == Type::LZFSEResourceFork)
		throw function_not_implemented_error("LZVN and LZFSE require liblzfse");
#endif
	if (!size)
		return;

	const uint64_t bytes = source->length();
	uint32_t limit = blockSize + 1;
	if (type == Type::LZFSEInline || type == Type::LZFSEResourceFork)
		limit = blockSize + 12;
	if (type == Type::LZ4Inline || type == Type::LZ4ResourceFork)
		limit = blockSize + 16; // bv41 header and bv4$ terminator
	if (type == Type::LZBitmapInline || type == Type::LZBitmapResourceFork)
		limit = blockSize + 22; // ZBM signature, two 32 KiB chunk headers and terminator
	if (type == Type::LZVNInline || type == Type::RawInline || type == Type::LZFSEInline ||
		type == Type::LZBitmapInline || type == Type::LZ4Inline)
	{
		if (size > blockSize || !bytes || bytes > limit)
			throw io_error("Invalid inline decmpfs block size");
		m_offsets = {0, uint32_t(bytes)};
		return;
	}

	const uint64_t blocks = 1 + (size - 1) / blockSize;
	const uint64_t tableSize = (blocks + 1) * sizeof(uint32_t);
	if (blocks > maxBlocks || tableSize > bytes)
		throw io_error("Invalid decmpfs offset table size");
	m_offsets.resize(blocks + 1);
	if (source->read(m_offsets.data(), tableSize, 0) != int32_t(tableSize))
		throw io_error("Short decmpfs offset table");
	for (auto& offset : m_offsets)
		offset = le(offset);
	if (m_offsets.front() < tableSize || m_offsets.back() > bytes)
		throw io_error("decmpfs offsets outside data area");
	for (size_t i = 1; i < m_offsets.size(); ++i)
	{
		if (m_offsets[i] <= m_offsets[i-1] || m_offsets[i] - m_offsets[i-1] > limit)
			throw io_error("Invalid decmpfs block range");
	}
}

void HFSDecmpfsReader::adviseOptimalBlock(uint64_t offset, uint64_t& start, uint64_t& end)
{
	start = std::min(m_size, offset - offset % blockSize);
	end = std::min(m_size, start + blockSize);
}

int32_t HFSDecmpfsReader::read(void* buf, int32_t count, uint64_t offset)
{
	if (count <= 0 || offset >= m_size)
		return 0;
	count = std::min<uint64_t>(count, m_size - offset);
	std::vector<uint8_t> input, output(blockSize + 1);
	int32_t done = 0;
	while (done < count)
	{
		const size_t index = offset / blockSize;
		const uint32_t skip = offset % blockSize;
		const uint32_t expected = std::min<uint64_t>(blockSize, m_size - (offset - skip));
		const uint32_t encoded = m_offsets[index+1] - m_offsets[index];
		input.resize(12 + encoded + 4);
		uint8_t* payload = input.data() + 12;
		if (m_source->read(payload, encoded, m_offsets[index]) != int32_t(encoded))
			throw io_error("Short decmpfs block");
		decode(m_type, payload, encoded, output.data(), expected);
		const uint32_t take = std::min<uint32_t>(expected - skip, count - done);
		std::memcpy(static_cast<uint8_t*>(buf) + done, output.data() + skip, take);
		offset += take;
		done += take;
	}
	return done;
}
