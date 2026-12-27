// SPDX-License-Identifier: GPL-3.0-or-later
#include "HFSDecmpfsReader.h"
#include "MemoryReader.h"
#include "exceptions.h"
#include <algorithm>
#include <string>
#ifdef COMPILE_WITH_LZFSE
#include <lzfse.h>
#endif
#include <stdexcept>

using Type = DecmpfsCompressionType;
using Bytes = std::vector<uint8_t>;

static void checkResult(bool ok, const char* expression, int line)
{
	if (!ok)
		throw std::runtime_error("decmpfs line " + std::to_string(line) + ": " + expression);
}

#define check(expr) checkResult((expr), #expr, __LINE__)

static void append32(Bytes& data, uint32_t n)
{
	for (unsigned i = 0; i < 32; i += 8)
		data.push_back(uint8_t(n >> i));
}

static Bytes forkData(const Bytes& first, const Bytes& last)
{
	Bytes data;
	append32(data, 12);
	append32(data, 12 + first.size());
	append32(data, 12 + first.size() + last.size());
	data.insert(data.end(), first.begin(), first.end());
	data.insert(data.end(), last.begin(), last.end());
	return data;
}

static void reject(Type type, uint64_t size, const Bytes& data)
{
	try
	{
		HFSDecmpfsReader file(std::make_shared<MemoryReader>(data), size, type);
		uint8_t byte;
		file.read(&byte, 1, 0);
	}
	catch (const io_error&)
	{
		return;
	}
	throw std::runtime_error("Accepted invalid decmpfs type " + std::to_string(unsigned(type)) +
		", logical size " + std::to_string(size) + ", input size " + std::to_string(data.size()));
}

static void checkPair(Type attr, Type fork, const Bytes& first, const Bytes& tail)
{
	HFSDecmpfsReader small(std::make_shared<MemoryReader>(tail), 3, attr);
	Bytes part(3);
	check(small.read(part.data(), 3, 0) == 3 && part == Bytes({1, 2, 3}));

	HFSDecmpfsReader file(std::make_shared<MemoryReader>(forkData(first, tail)), 65539, fork);
	uint64_t start, end;
	file.adviseOptimalBlock(65537, start, end);
	check(start == 65536 && end == file.length());
	check(file.read(part.data(), 3, 65535) == 3 && part == Bytes({42, 1, 2}));
	check(file.read(part.data(), 3, 65538) == 1 && part[0] == 3);
	check(file.read(part.data(), 3, file.length()) == 0);
	check(file.read(part.data(), 3, UINT64_MAX) == 0);
	check(file.read(part.data(), -1, 0) == 0);

	Bytes want(65536, 42);
	want.insert(want.end(), {1, 2, 3});
	Bytes all(want.size());
	check(file.read(all.data(), all.size(), 0) == 65539 && all == want);
}

static void checkEmpty(Type type)
{
	HFSDecmpfsReader empty(std::make_shared<MemoryReader>(Bytes{}), 0, type);
	uint8_t byte = 42;
	check(empty.length() == 0);
	check(empty.read(&byte, 1, 0) == 0 && byte == 42);
}

static void checkStoredInline(Type type, uint8_t marker, size_t size)
{
	Bytes data(size + 1, 42);
	data[0] = marker;
	HFSDecmpfsReader file(std::make_shared<MemoryReader>(data), size, type);
	Bytes out(size);
	check(file.read(out.data(), size, 0) == int32_t(size));
	check(std::equal(out.begin(), out.end(), data.begin() + 1));
}

#ifdef DARLING_DMG_APFS
static void checkBitmap()
{
	// macOS 27.3.1 COMPRESSION_LZBITMAP on 400 copies of 42. The final run
	// covers padding in addition to the 50 tokens needed for the data.
	Bytes stream = {'Z','B','M',9, 44,0,0, 144,1,0, 23,0,0, 23,0,0, 23,0,0,
		42,42,42,42,42,42,42,42, 0x34,0xff,0xff,6, 0,0xfc,3};
	stream.resize(48);
	stream.insert(stream.end(), {6,0,0,0,0,0});
	HFSDecmpfsReader reader(std::make_shared<MemoryReader>(stream), 400, Type::LZBitmapInline);
	Bytes out(400);
	check(reader.read(out.data(), out.size(), 0) == 400 && out == Bytes(400, 42));
	reject(Type::LZBitmapInline, 399, stream);
	Bytes bad = stream;
	bad[10] = 14; // distance stream overlaps the chunk header
	reject(Type::LZBitmapInline, 400, bad);
	bad = stream;
	bad[4] = 45; // token stream overlaps the terminator
	reject(Type::LZBitmapInline, 400, bad);
	stream.pop_back();
	reject(Type::LZBitmapInline, 400, stream);

	// A full ZBM stream can be larger than a 0xff stored block.
	Bytes first = {'Z','B','M',9};
	for (int i = 0; i < 2; ++i)
	{
		first.insert(first.end(), {6,128,0, 0,128,0});
		first.insert(first.end(), 32768, 42);
	}
	first.insert(first.end(), {6,0,0,0,0,0});
	checkPair(Type::LZBitmapInline, Type::LZBitmapResourceFork, first, {0xff, 1, 2, 3});
}
#endif

static void checkUnavailable(Type type)
{
	try
	{
		HFSDecmpfsReader file(std::make_shared<MemoryReader>(Bytes{}), 0, type);
	}
	catch (const function_not_implemented_error&)
	{
		return;
	}
	throw std::runtime_error("Missing decoder accepted");
}

int main()
{
#ifdef DARLING_DMG_APFS
	checkBitmap();
#else
	checkUnavailable(Type::LZBitmapInline);
	checkUnavailable(Type::LZBitmapResourceFork);
#endif
#ifndef DARLING
	checkUnavailable(Type::LZ4Inline);
	checkUnavailable(Type::LZ4ResourceFork);
#endif
	checkEmpty(Type::RawInline);
	checkEmpty(Type::RawResourceFork);
	checkStoredInline(Type::RawInline, 0xcc, 65536);
	Bytes first(65537, 42);
	first[0] = 0xcc;
	checkPair(Type::RawInline, Type::RawResourceFork, first, {0xcc, 1, 2, 3});
	reject(Type::RawInline, 1, {0, 1});
	reject(Type::RawInline, 2, {0xcc, 1});
	reject(Type::RawInline, 65537, first);
	reject(Type::RawResourceFork, UINT64_MAX, {});
	reject(Type::RawResourceFork, 1, {8, 0, 0, 0});
	Bytes bad = forkData(first, {0xcc, 1});
	bad[0] = 8; // offset inside the table
	reject(Type::RawResourceFork, 65537, bad);
	bad[0] = 12;
	bad[4] = 16; // second block starts beyond the end
	reject(Type::RawResourceFork, 65537, bad);
	bad[4] = 13;
	bad.pop_back();
	reject(Type::RawResourceFork, 65537, bad);

#ifdef COMPILE_WITH_LZFSE
	checkEmpty(Type::LZVNInline);
	checkEmpty(Type::LZVNResourceFork);
	checkEmpty(Type::LZFSEInline);
	checkEmpty(Type::LZFSEResourceFork);
	checkStoredInline(Type::LZVNInline, 0x06, 65536);
	checkStoredInline(Type::LZFSEInline, 0xff, 3785);
	checkStoredInline(Type::LZFSEInline, 0xff, 65536);
	first[0] = 0x06;
	// One three-byte literal followed by the LZVN end marker.
	Bytes literal = {0xe3, 1, 2, 3, 6, 0, 0, 0, 0, 0, 0, 0};
	checkPair(Type::LZVNInline, Type::LZVNResourceFork, first, literal);
	literal.pop_back();
	reject(Type::LZVNInline, 3, literal);
	reject(Type::LZVNInline, 1, {6, 1, 2});

	Bytes frame = {'b','v','x','-'};
	append32(frame, 65536);
	frame.insert(frame.end(), 65536, 42);
	frame.insert(frame.end(), {'b','v','x','$'});
	Bytes tail = {'b','v','x','-', 3,0,0,0, 1,2,3, 'b','v','x','$'};
	checkPair(Type::LZFSEInline, Type::LZFSEResourceFork, frame, tail);
	// Exercise the encoder's compressed stream, including a full decoded inline block.
	Bytes plain(65536, 42);
	Bytes encoded(plain.size());
	size_t n = lzfse_encode_buffer(encoded.data(), encoded.size(), plain.data(), plain.size(), nullptr);
	check(n > 4 && n < plain.size());
	encoded.resize(n);
	HFSDecmpfsReader reader(std::make_shared<MemoryReader>(encoded), plain.size(), Type::LZFSEInline);
	Bytes out(plain.size());
	check(reader.read(out.data(), out.size(), 0) == int32_t(out.size()) && out == plain);

	// macOS also reads 0xff stored blocks mixed with LZFSE frames in either order.
	first[0] = 0xff;
	checkPair(Type::LZFSEInline, Type::LZFSEResourceFork, first, tail);
	checkPair(Type::LZFSEInline, Type::LZFSEResourceFork, encoded, {0xff, 1, 2, 3});
	reject(Type::LZFSEInline, 2, {0xff, 1});
	reject(Type::LZFSEInline, 1, {0xff, 1, 2});
	reject(Type::LZFSEInline, 2, tail);
	reject(Type::LZFSEInline, 4, tail);
	tail.pop_back();
	reject(Type::LZFSEInline, 3, tail);
#else
	try
	{
		HFSDecmpfsReader unsupported(std::make_shared<MemoryReader>(first), 65536, Type::LZVNInline);
		return 1;
	}
	catch (const function_not_implemented_error&) {}
#endif
}
