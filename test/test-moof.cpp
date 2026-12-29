// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "DiskImage.h"
#include "FloppyAttributes.h"
#include "MOOFReader.h"
#include "MFSVolume.h"
#include "MemoryReader.h"
#include "exceptions.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <iostream>
#include <thread>
#include <unistd.h>
#include <zlib.h>

namespace
{
using Bytes = std::vector<uint8_t>;
using Floppy::Sector;

void check(bool condition, const char* message)
{
	if (!condition)
		throw std::runtime_error(message);
}

void little(Bytes& bytes, size_t at, uint32_t value, unsigned width)
{
	while (width--)
	{
		bytes.at(at++) = value;
		value >>= 8;
	}
}

void big(Bytes& bytes, size_t at, uint32_t value, unsigned width)
{
	while (width)
	{
		bytes.at(at + --width) = value;
		value >>= 8;
	}
}

void writeBits(Bytes& bits, unsigned value, unsigned width = 8)
{
	while (width)
		bits.push_back((value >> --width) & 1);
}

void writeBytes(Bytes& bits, const Bytes& values)
{
	for (auto value : values)
		writeBits(bits, value);
}

// Apple 3.5-inch disk encoding. The alphabet is in six-bit symbol order.
uint8_t code(unsigned symbol)
{
	static const std::string alphabet = "\x96\x97\x9a\x9b\x9d\x9e\x9f\xa6\xa7\xab\xac\xad\xae\xaf\xb2\xb3"
		"\xb4\xb5\xb6\xb7\xb9\xba\xbb\xbc\xbd\xbe\xbf\xcb\xcd\xce\xcf\xd3"
		"\xd6\xd7\xd9\xda\xdb\xdc\xdd\xde\xdf\xe5\xe6\xe7\xe9\xea\xeb\xec"
		"\xed\xee\xef\xf2\xf3\xf4\xf5\xf6\xf7\xf9\xfa\xfb\xfc\xfd\xfe\xff";
	return alphabet.at(symbol);
}

void encodeGroup(Bytes& wire, const uint8_t* input, unsigned length)
{
	unsigned upper = 0;
	for (unsigned n = 0; n < length; ++n)
		upper |= (input[n] >> 6) << (4 - n * 2);
	wire.push_back(code(upper));
	for (unsigned n = 0; n < length; ++n)
		wire.push_back(code(input[n] % 64));
}

Bytes encodeGcrData(const Bytes& data, bool damaged)
{
	Bytes wire;
	uint8_t a = 0, b = 0, c = 0;
	for (size_t i = 0; i < data.size();)
	{
		const bool carry = c >= 128;
		c = c * 2 + carry;
		uint8_t scrambled[3];
		const unsigned sumA = unsigned(a) + data[i] + carry;
		scrambled[0] = data[i++] ^ c;
		a = sumA;
		const unsigned sumB = unsigned(b) + data[i] + (sumA > 255);
		scrambled[1] = data[i++] ^ a;
		b = sumB;
		const bool full = i != data.size();
		if (full)
		{
			scrambled[2] = data[i] ^ b;
			c = c + data[i++] + (sumB > 255);
		}
		encodeGroup(wire, scrambled, full ? 3 : 2);
	}
	const uint8_t checksum[3] = {a, b, uint8_t(c ^ damaged)};
	encodeGroup(wire, checksum, 3);
	return wire;
}

Bytes payload(const uint8_t* data, unsigned sector)
{
	Bytes bytes(12);
	for (unsigned i = 0; i < bytes.size(); ++i)
		bytes[i] = 0xc3 + 17 * i + sector;
	bytes.insert(bytes.end(), data, data + 512);
	return bytes;
}

void gcrSector(Bytes& bits, const Bytes& wire, unsigned track, unsigned side, unsigned number,
	unsigned format, bool badAddress = false)
{
	for (unsigned i = 0; i < 13; ++i)
		writeBits(bits, 0x3fc, 10);
	bits.push_back(0);
	const unsigned plane = (track >= 64) + 32 * side;
	const unsigned low = track % 64;
	writeBytes(bits, {0xd5, 0xaa, 0x96, code(low), code(number), code(plane), code(format),
		code(low ^ number ^ plane ^ format ^ badAddress), 0xde, 0xaa, 0xff});
	for (unsigned i = 0; i < 7; ++i)
		writeBits(bits, 0x3fc, 10);
	writeBytes(bits, {0xd5, 0xaa, 0xad, code(number)});
	writeBytes(bits, wire);
	writeBytes(bits, {0xde, 0xaa, 0xff});
}

// ECMA-125 MFM writes a clock cell only between two zero data cells.
class MfmWriter
{
public:
	explicit MfmWriter(Bytes& bits) : m_bits(bits) {}

	void byte(uint8_t value)
	{
		for (int i = 7; i >= 0; --i)
		{
			const bool next = (value >> i) & 1;
			m_bits.push_back(!m_previous && !next);
			m_bits.push_back(next);
			m_previous = next;
		}
	}

	void gap(unsigned count, uint8_t value)
	{
		for (unsigned i = 0; i < count; ++i)
			byte(value);
	}

	void field(const Bytes& bytes, uint16_t crc)
	{
		gap(12, 0);
		for (unsigned i = 0; i < 3; ++i)
			writeBits(m_bits, 0x4489, 16);
		m_previous = true;
		for (uint8_t value : bytes)
			byte(value);
		byte(crc >> 8);
		byte(crc);
	}

	void field(const Bytes& bytes)
	{
		// Divide the message polynomial followed by 16 zeros, starting with all ones.
		uint32_t remainder = 0xa1a1 ^ 0xffff;
		const auto divide = [&](uint8_t value) {
			remainder = (remainder << 8) | value;
			for (int i = 23; i >= 16; --i)
				if (remainder & (1u << i))
					remainder ^= 0x11021u << (i - 16);
		};
		divide(0xa1);
		for (auto value : bytes)
			divide(value);
		divide(0);
		divide(0);
		field(bytes, remainder);
	}

private:
	Bytes& m_bits;
	bool m_previous = false;
};

Bytes packed(const Bytes& bits)
{
	Bytes result((bits.size() + 7) / 8);
	for (size_t i = 0; i < bits.size(); ++i)
		result[i / 8] |= bits[i] << (7 - i % 8);
	return result;
}

Bytes fluxIntervals(const Bytes& bits, unsigned cell, unsigned speed)
{
	const size_t last = bits.rend() - std::find(bits.rbegin(), bits.rend(), 1) - 1;
	Bytes transitions;
	size_t previous = last;
	auto ticksAt = [=](size_t i) { return (i * cell * speed + 50) / 100; };
	for (size_t i = last + 1; i <= last + bits.size(); ++i)
	{
		if (!bits[i % bits.size()])
			continue;
		size_t ticks = ticksAt(i) - ticksAt(previous);
		for (; ticks >= 255; ticks -= 255)
			transitions.push_back(255);
		transitions.push_back(ticks);
		previous = i;
	}
	return transitions;
}

class ImageWriter
{
public:
	explicit ImageWriter(unsigned type, bool reordered = false)
		: image(1536), info(reordered ? 188 : 20), map(reordered ? 20 : 88)
	{
		const uint8_t signature[] = {'M', 'O', 'O', 'F', 0xff, 10, 13, 10};
		std::copy(signature, signature + sizeof(signature), image.begin());
		chunk(info - 8, "INFO", 60);
		chunk(map - 8, "TMAP", 160);
		std::fill_n(image.begin() + map, 160, 255);
		image[info] = reordered ? 2 : 1;
		image[info + 1] = type;
		image[info + 2] = 1;
		image[info + 3] = 1;
		image[info + 4] = type == 3 ? 8 : 16;
		std::fill_n(image.begin() + info + 5, 32, ' ');
		std::memcpy(image.data() + info + 5, "Offline test", 12);
		fluxMap.fill(255);
	}

	void track(size_t mapSlot, const Bytes& bits, unsigned speed = 0)
	{
		const auto wire = speed ? fluxIntervals(bits, image[info + 4], speed) : packed(bits);
		const unsigned blocks = (wire.size() + 511) / 512;
		unsigned& largest = speed ? maxFlux : maxBits;
		largest = std::max(blocks, largest);
		if (speed)
			fluxMap.at(mapSlot) = used;
		else
			image.at(map + mapSlot) = used;
		const size_t entry = 256 + 8 * used++;
		check(used <= 160, "test track table is full");
		little(image, entry, image.size() / 512, 2);
		little(image, entry + 2, blocks, 2);
		little(image, entry + 4, speed ? wire.size() : bits.size(), 4);
		image.insert(image.end(), wire.begin(), wire.end());
		image.resize((image.size() + 511) / 512 * 512);
	}

	Bytes finish(bool crc = false)
	{
		chunk(248, "TRKS", image.size() - 256);
		little(image, info + 38, maxBits, 2);
		if (maxFlux)
		{
			little(image, info + 40, image.size() / 512, 2);
			little(image, info + 42, maxFlux, 2);
			append("FLUX", Bytes(fluxMap.begin(), fluxMap.end()));
		}
		append("TEST", {1, 2, 3});
		append("META", {'x', '\t', 'y', '\n'});
		if (crc)
			little(image, 8, crc32(0, image.data() + 12, image.size() - 12), 4);
		return image;
	}

	Bytes image;
	const size_t info, map;

private:
	unsigned used = 0, maxBits = 0, maxFlux = 0;
	std::array<uint8_t, 160> fluxMap;

	void chunk(size_t at, const char* id, unsigned length)
	{
		std::memcpy(image.data() + at, id, 4);
		little(image, at + 4, length, 4);
	}

	void append(const char* id, const Bytes& data)
	{
		const size_t at = image.size();
		image.resize(at + 8);
		chunk(at, id, data.size());
		image.insert(image.end(), data.begin(), data.end());
	}
};

// Inside Macintosh Disk Driver geometry and ECMA-125 sector IDs.
Bytes imageFromDisk(const Bytes& disk, unsigned type, size_t damagedBlock = SIZE_MAX)
{
	ImageWriter file(type);
	size_t block = 0;
	for (unsigned cylinder = 0; cylinder < 80; ++cylinder)
	{
		const unsigned count = type == 3 ? 18 : (cylinder < 16 ? 12 : cylinder < 32 ? 11 :
			cylinder < 48 ? 10 : cylinder < 64 ? 9 : 8);
		for (unsigned head = 0; head < (type == 1 ? 1u : 2u); ++head)
		{
			Bytes bits;
			MfmWriter mfm(bits);
			for (unsigned n = 0; n < count; ++n)
			{
				// Reverse the ID order to distinguish block order from recording order.
				const unsigned id = count - 1 - n;
				const auto* data = &disk.at((block + id) * 512);
				if (type == 3)
				{
					mfm.gap(84, 0x4e);
					mfm.field({0xfe, uint8_t(cylinder), uint8_t(head), uint8_t(id + 1), 2});
					mfm.gap(22, 0x4e);
					Bytes field{0xfb};
					field.insert(field.end(), data, data + 512);
					mfm.field(field);
				}
				else
					gcrSector(bits, encodeGcrData(payload(data, id), block + id == damagedBlock), cylinder, head, id,
						type == 1 ? 2 : 0x22);
			}
			if (type != 3 && bits.size() % 8 == 0)
				bits.push_back(0);
			std::rotate(bits.begin(), bits.begin() + 1401, bits.end());
			const unsigned speed = cylinder == 1 ? (head ? 97 : 103) : cylinder == 2 ? 100 : 0;
			file.track(cylinder * 2 + head, bits, speed);
			block += count;
		}
	}
	check(block * 512 == disk.size(), "test disk geometry");
	return file.finish(true);
}

std::shared_ptr<MOOFReader> open(const Bytes& bytes)
{
	auto image = MOOFReader::open(std::make_shared<MemoryReader>(bytes));
	check(bool(image), "recognize MOOF");
	return image;
}

template <class Operation>
void expectIO(Operation operation, const char* message)
{
	try
	{
		operation();
	}
	catch (const io_error& error)
	{
		check(std::strstr(error.what(), message), error.what());
		return;
	}
	throw std::runtime_error(std::string("Expected I/O error containing ") + message);
}

void vectors()
{
	// Work the last two groups by hand. The first 519 bytes and all sums start at zero.
	// FF 80 01 produces FF 7F 81, leaving sums FF 80 01. The rotated last sum is 02.
	// 42 24 then produces 40 65 with sums 41 A5 02, including the carry from FF + 42.
	Bytes data(519);
	data.insert(data.end(), {0xff, 0x80, 0x01, 0x42, 0x24});
	const Bytes tail{0xf5, 0xff, 0xff, 0x97, 0xb9, 0x96, 0xdc, 0xbd, 0x97, 0xdc, 0x9a};
	Bytes wire(692, 0x96);
	wire.insert(wire.end(), tail.begin(), tail.end());
	check(encodeGcrData(data, false) == wire, "hand-worked GCR symbols and checksum");
	Bytes bits;
	gcrSector(bits, wire, 0, 0, 0, 2);
	ImageWriter gcr(1);
	gcr.track(0, bits);
	auto sectors = open(gcr.finish())->trackSectors(0, 0);
	check(sectors.front().dataChecksumGood && sectors.front().data == Bytes(data.begin() + 12, data.end()),
		"decode hand-worked GCR field");

	// An address field written out from the alphabet: track 0, sector 0, side 0, format $22 (the 35th
	// symbol, D9), checksum $22. FF bytes followed by two zero cells are the self-sync pattern.
	bits.clear();
	for (unsigned i = 0; i < 6; ++i)
		writeBits(bits, 0x3fc, 10);
	writeBytes(bits, {0xd5, 0xaa, 0x96, 0x96, 0x96, 0x96, 0xd9, 0xd9, 0xde, 0xaa});
	ImageWriter address(2);
	address.track(0, bits);
	sectors = open(address.finish())->trackSectors(0, 0);
	check(sectors.front().headerFound && sectors.front().format == 0x22 && sectors.front().headerChecksumGood &&
		sectors.front().headerEndGood && sectors.front().headerChecksum == 0x22 && !sectors.front().dataFound &&
		sectors.front().position == 60, "hand-written GCR address field");

	// The bits of D5 AA 96 four cells off the byte boundary: a controller in step never sees them.
	bits.clear();
	for (unsigned i = 0; i < 6; ++i)
		writeBits(bits, 0x3fc, 10);
	writeBytes(bits, {0xed, 0x5a, 0xa9, 0x6f, 0x96, 0x96, 0x96, 0xd9, 0xd9, 0xde, 0xaa});
	ImageWriter shifted(2);
	shifted.track(0, bits);
	for (const auto& sector : open(shifted.finish())->trackSectors(0, 0))
		check(!sector.headerFound && !sector.dataFound, "marks are matched on disk bytes only");

	// ECMA-125 polynomial division for A1 A1 A1 FE 00 00 01 02 gives CA6F.
	// For A1 A1 A1 FB the remainder is E295. Advancing 512 zero bytes gives DA6E.
	bits.clear();
	MfmWriter mfm(bits);
	const Bytes id{0xfe, 0, 0, 1, 2};
	Bytes field(513);
	field[0] = 0xfb;
	mfm.field(id, 0xca6f);
	mfm.gap(22, 0x4e);
	mfm.field(field, 0xda6e);
	mfm.gap(84, 0x4e);
	ImageWriter hd(3);
	hd.track(0, bits);
	sectors = open(hd.finish())->trackSectors(0, 0);
	check(sectors.front().number == 1 && sectors.front().headerChecksumGood &&
		sectors.front().dataChecksumGood && sectors.front().data == Bytes(512), "hand-worked MFM sector");
	check(Floppy::recoverFlux({255, 255, 10}, 16).count == 33, "continued flux interval");
}

void damagedTracks()
{
	ImageWriter writer(2, true);
	const Bytes zeros(512), ones(512, 1), twos(512, 2);
	Bytes bits;
	gcrSector(bits, encodeGcrData(payload(zeros.data(), 3), true), 0, 0, 3, 0x22);
	gcrSector(bits, encodeGcrData(payload(ones.data(), 3), false), 0, 0, 3, 0x22);
	gcrSector(bits, encodeGcrData(payload(twos.data(), 3), false), 0, 0, 3, 0x22);
	gcrSector(bits, encodeGcrData(payload(zeros.data(), 5), true), 0, 0, 5, 0x22);
	gcrSector(bits, encodeGcrData(payload(zeros.data(), 6), false), 0, 0, 6, 0x22, true);
	gcrSector(bits, encodeGcrData(payload(zeros.data(), 42), false), 0, 0, 42, 0x22);
	writer.track(0, bits);
	Bytes flux;
	gcrSector(flux, encodeGcrData(payload(ones.data(), 2), false), 0, 1, 2, 0x22);
	writer.track(1, bits);
	writer.track(1, flux, 100);
	const Bytes container = writer.finish(true);
	auto image = open(container);
	check(image->info().version == 2 && image->info().synchronized && image->info().writeProtected &&
		image->info().cellTicks == 16 && image->info().largestBitTrack && image->info().largestFluxTrack &&
		image->info().creator.substr(0, 12) == "Offline test", "reordered INFO fields");
	check(image->trackBits(0, 0).count == bits.size() && image->trackBits(0, 0).bytes == packed(bits),
		"exact raw track including partial byte");
	const auto sectors = image->trackSectors(0, 0);
	check(sectors.size() == 6 + 9 && sectors[0].number == 3 && sectors[0].headerChecksumGood && !sectors[0].dataChecksumGood &&
		sectors[1].number == 3 && sectors[1].dataChecksumGood && sectors[2].number == 3 &&
		sectors[2].dataChecksumGood && !sectors[4].headerChecksumGood && sectors[5].number == 42,
		"duplicates, checksums and non-standard sector number");
	const auto expected = payload(ones.data(), 3);
	check(std::equal(sectors[1].tags.begin(), sectors[1].tags.end(), expected.begin()), "GCR tags");
	Bytes block(512);
	check(image->read(block.data(), block.size(), 3 * 512) == 512 && block == ones, "first good duplicate wins");
	check(image->read(block.data(), block.size(), 14 * 512) == 512 && block == ones, "FLUX takes precedence");
	check(image->trackBits(1, 0).count == 0 && !image->trackSectors(1, 0).front().headerFound, "blank track");
	for (unsigned n : {4, 5, 6})
	{
		const auto message = "track 0, side 0, sector " + std::to_string(n);
		expectIO([&] { image->read(block.data(), 512, n * 512); }, message.c_str());
	}
	expectIO([&] { image->read(block.data(), 512, 24 * 512); }, "track 1, side 0, sector 0");
	Bytes misplaced = container;
	little(misplaced, 8, 0, 4);
	little(misplaced, writer.info + 40, 1, 2);
	expectIO([&] { open(misplaced); }, "FLUX offset is outside the chunk list");
	little(misplaced, writer.info + 40, 3, 2); // the first track's data is not a chunk
	expectIO([&] { open(misplaced); }, "MOOF");
	expectIO([] { Floppy::recoverFlux({0}, 16); }, "Zero interval");
	expectIO([] { Floppy::recoverFlux({16, 255}, 16); }, "Unterminated interval");
	expectIO([] { Floppy::recoverFlux({16}, 0); }, "timing");
	for (unsigned field : {40, 42})
	{
		Bytes disabled = container;
		little(disabled, 8, 0, 4);
		little(disabled, writer.info + field, 0, 2);
		expectIO([&] { open(disabled)->read(block.data(), 512, 14 * 512); }, "sector 2");
	}
}

// Replaces the disk byte whose first cell is at the given offset.
void patch(Bytes& bits, size_t at, uint8_t value)
{
	for (unsigned i = 0; i < 8; ++i)
		bits.at(at + i) = (value >> (7 - i)) & 1;
}

// Offsets from the address mark of a sector made by gcrSector(): five code bytes at 24, end mark at
// 64, data mark at 158, data sector number at 182, 703 symbols from 190, end mark at 182 + 704 * 8.
constexpr size_t DataMarkAt = 158, DataNumberAt = 182, DataEndAt = 182 + 704 * 8;

void gcrInterface()
{
	Bytes bits;
	std::vector<size_t> marks;
	Bytes data(512);
	for (unsigned i = 0; i < data.size(); ++i)
		data[i] = i * 7;
	const auto add = [&](unsigned track, unsigned number, unsigned format, bool badData, bool badAddress) {
		marks.push_back(bits.size() + 131);
		gcrSector(bits, encodeGcrData(payload(data.data(), number), badData), track, 0, number, format, badAddress);
	};
	add(0, 0, 0x22, false, false); // 0: ordinary
	add(0, 1, 0x22, false, true);  // 1: header checksum
	add(0, 2, 0x22, true, false);  // 2: data checksum
	add(5, 3, 0x24, false, false); // 3: another track's number, unusual format
	add(0, 4, 0x22, false, false); // 4: no data mark
	add(0, 5, 0x22, false, false); // 5: symbol outside the alphabet
	add(0, 6, 0x22, false, false); // 6: end marks
	add(0, 7, 0x22, false, false); // 7: address mark destroyed, leaving a data field alone
	add(0, 8, 0x22, false, false); // 8: another sector number in the data field
	patch(bits, marks[4] + DataMarkAt + 16, 0xff);
	patch(bits, marks[5] + DataNumberAt + 8 * 100, 0xaa);
	patch(bits, marks[6] + 64, 0xff);
	patch(bits, marks[6] + DataEndAt + 8, 0xab);
	patch(bits, marks[7] + 16, 0xff);
	patch(bits, marks[8] + DataNumberAt, 0x97);

	ImageWriter writer(2);
	writer.track(0, bits);
	auto image = open(writer.finish());
	const auto raw = image->trackBits(0, 0);
	check(raw.count == bits.size() && raw.bytes == packed(bits), "raw bits of a peculiar track");
	const auto sectors = image->trackSectors(0, 0);
	// Nine recorded entries; placeholders for 3 (claimed by another track), 7, 9, 10 and 11.
	check(sectors.size() == 9 + 5, "number of records");
	for (unsigned i = 0; i < 9; ++i)
		check(sectors[i].position == marks[i] + (i == 7 ? DataMarkAt : 0), "position of every record");

	const Sector& plain = sectors[0];
	check(plain.headerFound && plain.dataFound && plain.dataPosition == marks[0] + DataMarkAt && plain.gap == 78 &&
		plain.header == Bytes({0x96, 0x96, 0x96, 0xd9, 0xd9}) && plain.headerEnd[0] == 0xde &&
		plain.headerEnd[1] == 0xaa && plain.headerChecksum == 0x22 && plain.headerChecksumComputed == 0x22 &&
		plain.headerEncodingGood && plain.dataMark == 0xad && plain.dataNumber == 0 && plain.dataEncodingGood &&
		plain.dataChecksumGood && plain.dataChecksum == plain.dataChecksumComputed && plain.dataChecksum &&
		plain.dataEnd[0] == 0xde && plain.dataEnd[1] == 0xaa && plain.data == data, "ordinary record");
	check(!sectors[1].headerChecksumGood && sectors[1].headerEncodingGood &&
		sectors[1].headerChecksum == (sectors[1].headerChecksumComputed ^ 1) && sectors[1].dataChecksumGood,
		"header checksum as read and as computed");
	check(!sectors[2].dataChecksumGood && sectors[2].dataEncodingGood &&
		sectors[2].dataChecksum == (sectors[2].dataChecksumComputed ^ 1) && sectors[2].data == data,
		"data checksum as read and as computed");
	check(sectors[3].track == 5 && sectors[3].format == 0x24 && sectors[3].headerChecksumGood,
		"header fields as read");
	check(sectors[4].headerFound && !sectors[4].dataFound && !sectors[4].dataMark && sectors[4].data.empty() &&
		!sectors[4].gap, "address field without data");
	check(sectors[5].dataFound && !sectors[5].dataEncodingGood && !sectors[5].dataChecksumGood &&
		sectors[5].data.empty() && sectors[5].dataEndGood, "symbol outside the alphabet");
	check(!sectors[6].headerEndGood && sectors[6].headerEnd[0] == 0xff && !sectors[6].dataEndGood &&
		sectors[6].dataEnd[1] == 0xab && sectors[6].dataChecksumGood, "end marks as read");
	check(!sectors[7].headerFound && sectors[7].dataFound && sectors[7].number == 7 &&
		sectors[7].dataChecksumGood && sectors[7].data == data, "data field without address field");
	check(sectors[8].number == 8 && sectors[8].dataNumber == 1, "sector number of the data field");
	check(!sectors[9].headerFound && !sectors[9].dataFound && sectors[9].number == 3, "placeholder");

	Bytes block(512);
	check(image->read(block.data(), 512, 0) == 512 && block == data, "ordinary sector reads");
	for (unsigned n = 1; n < 12; ++n)
		expectIO([&] { image->read(block.data(), 512, n * 512); }, "missing or damaged");

	Bytes crowded;
	for (unsigned i = 0; i <= Floppy::MaximumTrackMarks; ++i)
	{
		writeBits(crowded, 0x3fc, 10);
		writeBytes(crowded, {0xd5, 0xaa, 0x96});
	}
	ImageWriter hostile(2);
	hostile.track(0, crowded);
	hostile.track(1, bits);
	auto flooded = open(hostile.finish());
	expectIO([&] { flooded->trackSectors(0, 0); }, "Too many address marks");
	check(!flooded->trackSectors(0, 1).empty(), "other tracks stay readable");
}

void mfmInterface()
{
	Bytes bits;
	MfmWriter mfm(bits);
	std::vector<size_t> headers, datas;
	// An ID field followed by a data field after the given number of gap bytes.
	const auto add = [&](uint8_t number, uint8_t mark, unsigned gap, bool badId, bool badData) {
		mfm.gap(84, 0x4e);
		headers.push_back(bits.size() + 12 * 16);
		const Bytes id{0xfe, 0, 0, number, 2};
		if (badId)
			mfm.field(id, 0x1234);
		else
			mfm.field(id);
		mfm.gap(gap, 0x4e);
		datas.push_back(bits.size() + 12 * 16);
		Bytes field(513, number);
		field[0] = mark;
		if (badData)
			mfm.field(field, 0x4321);
		else
			mfm.field(field);
	};
	add(1, 0xf8, 22, false, false);
	add(2, 0xfb, 22, true, false);
	add(3, 0xfb, 22, false, true);
	add(4, 0xfb, 60, false, false); // too late to belong to the ID field
	mfm.gap(84, 0x4e);
	ImageWriter writer(3);
	writer.track(0, bits);
	auto image = open(writer.finish());
	const auto sectors = image->trackSectors(0, 0);
	// Five recorded entries and placeholders for sectors 5 to 18.
	check(sectors.size() == 5 + 14, "number of MFM records");
	check(sectors[0].dataMark == 0xf8 && sectors[0].position == headers[0] && sectors[0].dataPosition == datas[0] &&
		sectors[0].gap == datas[0] - (headers[0] + 10 * 16) && sectors[0].header.size() == 6 &&
		sectors[0].sizeCode == 2 && sectors[0].dataChecksumGood, "deleted data mark and positions");
	check(!sectors[1].headerChecksumGood && sectors[1].headerChecksum == 0x1234 &&
		sectors[1].headerChecksumComputed != 0x1234 && sectors[1].dataChecksumGood, "ID CRC as read");
	check(!sectors[2].dataChecksumGood && sectors[2].dataChecksum == 0x4321 &&
		sectors[2].dataChecksumComputed != 0x4321 && sectors[2].data == Bytes(512, 3), "data CRC as read");
	check(sectors[3].headerFound && !sectors[3].dataFound && !sectors[4].headerFound && sectors[4].dataFound &&
		sectors[4].position == datas[3], "data field outside the window");
	Bytes block(512);
	check(image->read(block.data(), 512, 0) == 512 && block == Bytes(512, 1), "deleted data still reads");
	for (unsigned n = 1; n < 4; ++n)
		expectIO([&] { image->read(block.data(), 512, n * 512); }, "missing or damaged");
}

void malformed()
{
	ImageWriter writer(1);
	writer.track(0, Bytes(31, 1));
	const Bytes good = writer.finish();
	for (const auto& mutation : std::vector<std::pair<size_t, const char*>>{
		{4, "signature"}, {12, "Missing MOOF INFO"}, {80, "Missing MOOF TMAP"}, {248, "Missing MOOF TRKS"},
		{252, "chunk size"}, {20, "version 0"}, {21, "type 4 (Twiggy)"}, {8, "CRC-32 mismatch"}})
	{
		Bytes bad = good;
		bad[mutation.first] = mutation.first == 21 ? 4 : bad[mutation.first] ^ 0xff;
		if (mutation.first == 20)
			bad[20] = 0;
		expectIO([&] { open(bad); }, mutation.second);
	}
	for (const auto& truncation : std::vector<std::pair<size_t, const char*>>{
		{7, "Truncated MOOF header"}, {15, "Truncated MOOF chunk header"}, {1536, "chunk size"}})
		expectIO([&] { open(Bytes(good.begin(), good.begin() + truncation.first)); }, truncation.second);
	for (const auto& resized : std::vector<std::pair<size_t, const char*>>{
		{16, "Invalid MOOF INFO"}, {84, "Invalid MOOF INFO"}, {252, "Invalid MOOF INFO"}})
	{
		// A chunk too small for its content; the rest of the file becomes an unknown chunk.
		Bytes small(good.begin(), good.begin() + resized.first + 4 + 8);
		little(small, resized.first, 8, 4);
		if (resized.first < 84)
		{
			small.insert(small.end(), good.begin() + 80, good.end());
		}
		else if (resized.first < 252)
			small.insert(small.end(), good.begin() + 248, good.end());
		expectIO([&] { open(small); }, resized.second);
	}
	Bytes twice = good;
	std::copy_n("INFO", 4, twice.begin() + 80);
	expectIO([&] { open(twice); }, "Duplicate MOOF INFO");
	Bytes bad = good;
	bad[21] = 128;
	expectIO([&] { open(bad); }, "type 128");
	for (const auto& mutation : std::vector<std::pair<size_t, const char*>>{
		{88, "invalid track map index"}, {89, "unused entry"}, {256, "outside the file"},
		{257, "outside the file"}, {258, "outside the file"}, {260, "exceeds track blocks"},
		{261, "zero-length track"}, {262, "zero-length track"}})
	{
		bad = good;
		switch (mutation.first)
		{
			case 88: bad[88] = 160; break;
			case 89: bad[88] = 1; break;
			case 257: little(bad, 256, 2, 2); break;
			case 258: little(bad, 258, 2, 2); break;
			case 262: little(bad, 258, 0, 2); break;
			case 260: little(bad, 260, 4097, 4); break;
			case 261: little(bad, 260, 0, 4); break;
			default: little(bad, 256, 65535, 2); break;
		}
		auto image = open(bad);
		expectIO([&] { image->trackBits(0, 0); }, mutation.second);
		check(image->trackBits(1, 0).count == 0, "bad track does not poison other tracks");
	}
}

// The attributes a mounted image answers with, byte by byte as darling-dmg/floppy_tracks.h lays them out.
void attributes()
{
	Bytes bits, value;
	const Bytes ones(512, 1), twos(512, 2);
	const auto good = payload(ones.data(), 3), bad = payload(twos.data(), 3);
	gcrSector(bits, encodeGcrData(good, false), 65, 1, 3, 0x22);
	const size_t second = bits.size() + 131;
	gcrSector(bits, encodeGcrData(bad, true), 65, 1, 3, 0x24);
	ImageWriter writer(2);
	writer.track(65 * 2 + 1, bits);
	auto image = open(writer.finish());

	check(floppyAttribute(*image, "org.darlinghq.floppy.disk", value) && value == Bytes({1, 0, 80, 2, 1, 0, 0, 0}),
		"disk attribute");
	check(floppyAttribute(*image, "org.darlinghq.floppy.track.65.1", value), "track attribute");
	Bytes expected(6);
	big(expected, 0, bits.size(), 4);
	big(expected, 4, 2, 2);
	const auto entry = [&](uint32_t position, uint8_t flags, uint8_t format, const Bytes& field) {
		const size_t at = expected.size();
		expected.resize(at + 10);
		big(expected, at, position, 4);
		const uint8_t fields[] = {flags, 65, 1, 3, format, 0xad};
		std::copy(fields, fields + sizeof(fields), expected.begin() + at + 4);
		expected.insert(expected.end(), field.begin(), field.begin() + 12);
		expected.insert(expected.end(), {2, 0});
		expected.insert(expected.end(), field.begin() + 12, field.end());
	};
	entry(131, 0xff, 0x22, good);
	entry(second, 0xbf, 0x24, bad);
	check(value == expected, "both copies of a sector, in recorded order, with tags, checksum state and data");

	check(floppyAttribute(*image, "org.darlinghq.floppy.track.0.0", value) && value == Bytes(6), "blank track");
	for (const char* name : {"org.darlinghq.floppy", "org.darlinghq.floppy.disk2", "org.darlinghq.floppy.track.80.0",
			"org.darlinghq.floppy.track.0.2", "org.darlinghq.floppy.track.00.0", "org.darlinghq.floppy.track.0.0 ",
			"org.darlinghq.floppy.track.-1.0", "org.darlinghq.floppy.track.0"})
		check(!floppyAttribute(*image, name, value), "no other attributes");

	// More than an attribute holds: 160 overlapping MFM fields of 1024 bytes each.
	Bytes crowded;
	MfmWriter mfm(crowded);
	for (unsigned i = 0; i < 160; ++i)
	{
		mfm.field({0xfe, 0, 0, 1, 3});
		mfm.gap(2, 0x4e);
		mfm.field({0xfb, 0});
	}
	ImageWriter full(3);
	full.track(0, crowded);
	image = open(full.finish());
	expectIO([&] { floppyAttribute(*image, "org.darlinghq.floppy.track.0.0", value); }, "Too much recorded");
	check(floppyAttribute(*image, "org.darlinghq.floppy.disk", value) && value == Bytes({1, 1, 80, 2, 1, 0, 0, 0}),
		"disk attribute of an MFM disk");
	ImageWriter single(1);
	single.track(0, bits);
	image = open(single.finish());
	check(!floppyAttribute(*image, "org.darlinghq.floppy.track.0.1", value), "a single-sided disk has no other side");
}

Bytes fixture(const char* path)
{
	gzFile input = gzopen(path, "rb");
	check(input != nullptr, "open HFS fixture");
	Bytes result(819200);
	const int size = gzread(input, result.data(), result.size());
	const int status = gzclose(input);
	check(size == int(result.size()) && status == Z_OK, "read HFS fixture");
	return result;
}

class ImageFile
{
public:
	char path[32] = "moof-test-XXXXXX";
	const int fd = mkstemp(path);

	explicit ImageFile(const Bytes& bytes)
	{
		check(fd >= 0, "create test image");
		size_t offset = 0;
		while (offset < bytes.size())
		{
			const auto size = write(fd, bytes.data() + offset, bytes.size() - offset);
			if (size <= 0)
			{
				close(fd);
				unlink(path);
				throw std::runtime_error("write test image");
			}
			offset += size;
		}
	}
	~ImageFile() { close(fd); unlink(path); }
};

Bytes macBinary(const Bytes& data)
{
	Bytes wrapper(128);
	wrapper[1] = 1;
	wrapper[2] = 'T';
	big(wrapper, 83, data.size(), 4);
	wrapper.insert(wrapper.end(), data.begin(), data.end());
	wrapper.resize((wrapper.size() + 127) / 128 * 128);
	return wrapper;
}

Bytes emptyMFS()
{
	Bytes disk(409600);
	// Inside Macintosh Files describes the master directory block and the 12-bit allocation map.
	const size_t mdb = 1024;
	big(disk, mdb, 0xd2d7, 2);
	big(disk, mdb + 14, 4, 2);
	big(disk, mdb + 16, 1, 2);
	big(disk, mdb + 18, 30, 2);
	big(disk, mdb + 20, 512, 4);
	big(disk, mdb + 24, 512, 4);
	big(disk, mdb + 28, 8, 2);
	big(disk, mdb + 30, 16, 4);
	big(disk, mdb + 34, 30, 2);
	disk[mdb + 36] = 3;
	std::memcpy(disk.data() + mdb + 37, "MFS", 3);
	return disk;
}

// A damaged sector costs what it holds and nothing else.
void damagedVolumes(const Bytes& hfs)
{
	Bytes mfs = emptyMFS();
	// Two directory blocks; the second one holds an empty file called B.
	big(mfs, 1024 + 16, 2, 2);
	mfs[5 * 512] = 0x80;
	mfs[5 * 512 + 50] = 1;
	mfs[5 * 512 + 51] = 'B';
	const ImageFile damaged(imageFromDisk(mfs, 1, 4));
	DiskImage image;
	openDiskImage(damaged.path, image);
	check(image.openVolume()->listDirectory("/").count("B"), "MFS lists the readable directory block");

	const std::string text = "Classic data\n";
	const auto found = std::search(hfs.begin(), hfs.end(), text.begin(), text.end());
	check(found != hfs.end(), "fixture file contents");
	const ImageFile broken(imageFromDisk(hfs, 2, (found - hfs.begin()) / 512));
	DiskImage classic;
	openDiskImage(broken.path, classic);
	check(classic.openVolume()->listDirectory("/Nested").count("Café"), "HFS lists around a damaged file");
	const auto fork = classic.openVolume()->openFile("/Nested/Café");
	char data[13];
	expectIO([&] { fork->read(data, sizeof(data), 0); }, "missing or damaged");
}

void blockView(const Bytes& disk, const Bytes& container, unsigned type)
{
	auto image = open(container);
	check(image->length() == disk.size(), "block geometry size");
	Bytes read(disk.size());
	check(image->read(read.data(), read.size(), 0) == int(read.size()) && read == disk, "logical block order");
	check(image->read(read.data(), 513, 333) == 513 && std::equal(read.begin(), read.begin() + 513,
		disk.begin() + 333), "partial and cross-block read");
	check(image->read(read.data(), 50, disk.size() - 3) == 3 && image->read(read.data(), 1, disk.size()) == 0,
		"block view EOF");
	if (type == 2)
	{
		std::atomic<bool> good(true);
		auto parallel = [&](unsigned start) {
			Bytes block(512);
			try
			{
				for (unsigned k = start; k < disk.size() / 512; k += 97)
					if (image->read(block.data(), block.size(), k * 512) != 512 ||
							!std::equal(block.begin(), block.end(), disk.begin() + k * 512))
						good = false;
			}
			catch (const std::exception&)
			{
				good = false;
			}
		};
		std::thread other(parallel, 0);
		parallel(1);
		other.join();
		check(good, "concurrent reads across cache evictions");
	}
	const ImageFile file(type == 2 ? macBinary(container) : container);
	DiskImage mounted;
	openDiskImage(file.path, mounted);
	check(mounted.volumeName() == (type == 1 ? "MFS" : "ClassicFixture"), "file system detection");
	check(bool(mounted.floppy), "the image gives its tracks");
	for (const auto& name : mounted.openVolume()->listXattr("/"))
		check(name.find("darling") == std::string::npos, "the floppy attributes are not listed");
	if (type != 1)
	{
		const auto fork = mounted.openVolume()->openFile("/Nested/Café");
		char data[13];
		check(fork->read(data, sizeof(data), 0) == sizeof(data) &&
			std::memcmp(data, "Classic data\n", sizeof(data)) == 0, "read HFS file");
	}
	const int fd = mounted.duplicateDescriptor();
	check(fd >= 0, "duplicate image descriptor");
	close(fd);
	DiskImage again;
	openDiskImage(file.fd, again);
	check(again.volumeName() == mounted.volumeName(), "descriptor entry point");
}
}

int main(int argc, char** argv)
{
	try
	{
		check(argc == 2, "usage: MOOFTest classic-hfs.img.gz");
		vectors();
		damagedTracks();
		gcrInterface();
		mfmInterface();
		malformed();
		attributes();
		Bytes disk = emptyMFS();
		blockView(disk, imageFromDisk(disk, 1), 1);
		disk = fixture(argv[1]);
		damagedVolumes(disk);
		blockView(disk, imageFromDisk(disk, 2), 2);
		disk.resize(1474560);
		blockView(disk, imageFromDisk(disk, 3), 3);
	}
	catch (const std::exception& error)
	{
		std::cerr << error.what() << '\n';
		return 1;
	}
	return 0;
}
