// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "FloppyTrack.h"
#include "exceptions.h"
#include <algorithm>
#include <array>
#include <utility>

namespace Floppy
{
namespace
{
// Reads cells of a revolution, continuing at its beginning after its end.
class Cells
{
public:
	Cells(const TrackBits& bits, uint32_t position) : m_bits(bits), m_position(position % bits.count) {}

	unsigned next()
	{
		const unsigned value = (m_bits.bytes[m_position / 8] >> (7 - m_position % 8)) & 1;
		if (++m_position == m_bits.count)
			m_position = 0;
		return value;
	}

	// One MFM byte: clock and data cells alternate. A clock is 1 only between two 0 data bits.
	unsigned mfmByte(bool& previous, bool& valid)
	{
		unsigned value = 0;
		for (unsigned i = 0; i < 8; ++i)
		{
			const bool clock = next();
			const bool data = next();
			valid &= clock == !(previous || data);
			previous = data;
			value = (value << 1) | data;
		}
		return value;
	}

private:
	const TrackBits& m_bits;
	uint32_t m_position;
};

// A byte as the disk controller delivers it in GCR, with the cell its top bit was in.
struct DiskByte
{
	uint32_t start;
	uint8_t value;
};

// The controller shifts cells in until the top bit of its register is 1, takes the byte and starts
// over. Zeros ahead of a byte therefore vanish, which lets the 10-cell self-sync bytes bring it into
// step. Three revolutions: one to get into step, one for the marks, one for fields that wrap.
std::vector<DiskByte> controllerBytes(const TrackBits& bits)
{
	std::vector<DiskByte> bytes;
	Cells cells(bits, 0);
	unsigned value = 0;
	for (uint32_t i = 0; i < 3 * bits.count; ++i)
	{
		value = ((value << 1) | cells.next()) & 0xff;
		if (value & 0x80)
		{
			bytes.push_back({i - 7, uint8_t(value)});
			value = 0;
		}
	}
	return bytes;
}

struct Mark
{
	// Cell offset in the revolution.
	uint32_t position;
	// Index of the first mark byte in the controller's bytes (GCR only).
	size_t index;
	bool address;
	uint8_t type;
};

void addMark(std::vector<Mark>& marks, const Mark& mark)
{
	if (marks.size() == MaximumTrackMarks)
		throw io_error("Too many address marks on a floppy track");
	marks.push_back(mark);
}

// Apple's 3.5-inch GCR alphabet, indexed by the six-bit value a disk byte stands for.
int gcrSymbol(uint8_t byte)
{
	static const auto values = [] {
		const uint8_t alphabet[64] = {
			0x96, 0x97, 0x9a, 0x9b, 0x9d, 0x9e, 0x9f, 0xa6,
			0xa7, 0xab, 0xac, 0xad, 0xae, 0xaf, 0xb2, 0xb3,
			0xb4, 0xb5, 0xb6, 0xb7, 0xb9, 0xba, 0xbb, 0xbc,
			0xbd, 0xbe, 0xbf, 0xcb, 0xcd, 0xce, 0xcf, 0xd3,
			0xd6, 0xd7, 0xd9, 0xda, 0xdb, 0xdc, 0xdd, 0xde,
			0xdf, 0xe5, 0xe6, 0xe7, 0xe9, 0xea, 0xeb, 0xec,
			0xed, 0xee, 0xef, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6,
			0xf7, 0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff
		};
		std::array<int8_t, 256> table;
		table.fill(-1);
		for (unsigned i = 0; i < 64; ++i)
			table[alphabet[i]] = i;
		return table;
	}();
	return values[byte];
}

// The bytes following a three-byte mark, or null if the track is too short to hold them.
const DiskByte* gcrField(const std::vector<DiskByte>& bytes, const Mark& mark, size_t count, uint32_t cells)
{
	const size_t last = mark.index + 3 + count - 1;
	if (last >= bytes.size() || bytes[last].start + 8 - bytes[mark.index].start > cells)
		return nullptr;
	return &bytes[mark.index + 3];
}

// Address field: track (low six bits), sector, side and track high bits, format, XOR of the four.
void gcrHeader(const DiskByte* field, Sector& sector)
{
	unsigned values[5] = {};
	sector.headerEncodingGood = true;
	for (unsigned i = 0; i < 5; ++i)
	{
		const int value = gcrSymbol(field[i].value);
		sector.header.push_back(field[i].value);
		sector.headerEncodingGood &= value >= 0;
		values[i] = value < 0 ? 0 : value;
	}
	sector.track = values[0] | (values[2] & 1) << 6;
	sector.number = values[1];
	sector.sideField = values[2];
	sector.side = (values[2] >> 5) & 1;
	sector.format = values[3];
	sector.headerChecksum = values[4];
	sector.headerChecksumComputed = values[0] ^ values[1] ^ values[2] ^ values[3];
	sector.headerChecksumGood = sector.headerEncodingGood && sector.headerChecksum == sector.headerChecksumComputed;
	sector.headerEnd = {{field[5].value, field[6].value}};
	sector.headerEndGood = field[5].value == 0xde && field[6].value == 0xaa;
}

// Data field: sector number, 524 bytes as groups of up to three with their high bit pairs gathered
// in a leading symbol, a three-byte checksum grouped the same way, end mark.
constexpr size_t GcrDataField = 1 + 699 + 4 + 2;

void gcrData(const DiskByte* field, Sector& sector)
{
	sector.dataEnd = {{field[GcrDataField - 2].value, field[GcrDataField - 1].value}};
	sector.dataEndGood = sector.dataEnd[0] == 0xde && sector.dataEnd[1] == 0xaa;
	sector.dataNumber = gcrSymbol(field[0].value);

	uint8_t values[703];
	for (unsigned i = 0; i < sizeof(values); ++i)
	{
		const int value = gcrSymbol(field[1 + i].value);
		if (value < 0)
			return;
		values[i] = value;
	}
	sector.dataEncodingGood = sector.dataNumber >= 0;

	// 174 groups of three bytes, one of two, and the checksum's three.
	uint8_t bytes[524 + 3];
	const uint8_t* input = values;
	for (unsigned offset = 0; offset < sizeof(bytes); )
	{
		const unsigned count = offset == 522 ? 2 : 3;
		const unsigned high = *input++;
		for (unsigned i = 0; i < count; ++i)
			bytes[offset++] = ((high >> (4 - 2 * i)) & 3) << 6 | *input++;
	}

	// Three running sums. The third is rotated before each group, its outgoing bit carries into the
	// first, and each sum's carry goes into the next; a sum also scrambles the next byte.
	unsigned a = 0, b = 0, c = 0;
	for (unsigned offset = 0; offset < 524; )
	{
		c = ((c << 1) | (c >> 7)) & 0x1ff;
		bytes[offset] ^= c & 0xff;
		a += bytes[offset++] + (c >> 8);
		c &= 0xff;
		bytes[offset] ^= a & 0xff;
		b += bytes[offset++] + (a >> 8);
		a &= 0xff;
		if (offset < 524)
		{
			bytes[offset] ^= b & 0xff;
			c = (c + bytes[offset++] + (b >> 8)) & 0xff;
		}
		b &= 0xff;
	}
	sector.dataChecksum = bytes[524] << 16 | bytes[525] << 8 | bytes[526];
	sector.dataChecksumComputed = a << 16 | b << 8 | c;
	sector.dataChecksumGood = sector.dataEncodingGood && sector.dataChecksum == sector.dataChecksumComputed;
	std::copy_n(bytes, sector.tags.size(), sector.tags.begin());
	sector.data.assign(bytes + sector.tags.size(), bytes + 524);
}

// CRC-CCITT of ECMA-125: polynomial x^16 + x^12 + x^5 + 1, preset to ones, most significant bit first.
void crcByte(uint16_t& crc, unsigned byte)
{
	crc ^= byte << 8;
	for (unsigned i = 0; i < 8; ++i)
		crc = (crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0);
}

// Three A1 sync marks, 16 cells each, precede every field's mark byte.
constexpr uint32_t MfmSync = 3 * 16;

struct MfmField
{
	// Body and the two CRC bytes.
	std::vector<uint8_t> bytes;
	uint16_t read, computed;
	bool encodingGood;
};

MfmField mfmField(const TrackBits& bits, uint32_t position, unsigned length)
{
	MfmField field;
	field.computed = 0xffff;
	for (unsigned i = 0; i < 3; ++i)
		crcByte(field.computed, 0xa1);
	Cells cells(bits, position + MfmSync);
	// A1 ends in a 1 bit.
	bool previous = true;
	field.encodingGood = true;
	crcByte(field.computed, cells.mfmByte(previous, field.encodingGood));
	field.bytes.resize(length + 2);
	for (unsigned i = 0; i < length + 2; ++i)
	{
		field.bytes[i] = cells.mfmByte(previous, field.encodingGood);
		if (i < length)
			crcByte(field.computed, field.bytes[i]);
	}
	field.read = field.bytes[length] << 8 | field.bytes[length + 1];
	return field;
}

// Cells from the start of a field's sync marks to the end of its CRC.
uint32_t mfmCells(unsigned length)
{
	return MfmSync + (1 + length + 2) * 16;
}

std::vector<Mark> findMfmMarks(const TrackBits& bits)
{
	std::vector<Mark> marks;
	if (bits.count < mfmCells(0))
		return marks;
	// 4489 is A1 with a clock bit left out, which no data can produce (ECMA-125).
	Cells cells(bits, 0);
	const uint64_t mask = (uint64_t(1) << MfmSync) - 1;
	uint64_t window = 0;
	for (unsigned i = 1; i < MfmSync; ++i)
		window = (window << 1) | cells.next();
	for (uint32_t position = 0; position < bits.count; ++position)
	{
		window = ((window << 1) | cells.next()) & mask;
		if (window != 0x448944894489)
			continue;
		Cells field(bits, position + MfmSync);
		bool previous = true, valid = true;
		const uint8_t type = field.mfmByte(previous, valid);
		if (valid && (type == 0xfe || type == 0xfb || type == 0xf8))
			addMark(marks, {position, 0, type == 0xfe, type});
	}
	return marks;
}

// A controller looks for the data mark only shortly after the address field: within 43 bytes in the
// WD179x data sheets; ECMA-125 records it after 34.
constexpr uint32_t MfmDataWindow = 43 * 16;

std::vector<Sector> decodeMfm(const TrackBits& bits, unsigned track, unsigned side)
{
	const auto marks = findMfmMarks(bits);
	std::vector<Sector> sectors;
	std::vector<bool> used(marks.size());
	for (size_t i = 0; i < marks.size(); ++i)
	{
		if (!marks[i].address)
			continue;
		Sector sector;
		sector.headerFound = true;
		sector.position = marks[i].position;
		sector.track = track;
		sector.side = side;
		const bool complete = mfmCells(4) <= bits.count;
		if (complete)
		{
			const auto field = mfmField(bits, marks[i].position, 4);
			sector.header = field.bytes;
			sector.track = field.bytes[0];
			sector.side = sector.sideField = field.bytes[1];
			sector.number = field.bytes[2];
			sector.sizeCode = field.bytes[3];
			sector.headerChecksum = field.read;
			sector.headerChecksumComputed = field.computed;
			sector.headerEncodingGood = field.encodingGood;
			sector.headerChecksumGood = field.read == field.computed;
			sector.headerEndGood = true;
		}
		const size_t next = (i + 1) % marks.size();
		const uint32_t gap = (marks[next].position + 2 * bits.count - marks[i].position - mfmCells(4)) % bits.count;
		if (complete && !marks[next].address && gap <= MfmDataWindow)
		{
			used[next] = true;
			sector.dataFound = true;
			sector.dataMark = marks[next].type;
			sector.dataPosition = marks[next].position;
			sector.gap = gap;
			const unsigned length = sector.sizeCode <= 7 ? 128u << sector.sizeCode : 0;
			if (length && mfmCells(length) <= bits.count)
			{
				auto field = mfmField(bits, sector.dataPosition, length);
				sector.dataChecksum = field.read;
				sector.dataChecksumComputed = field.computed;
				sector.dataEncodingGood = field.encodingGood;
				sector.dataChecksumGood = field.read == field.computed;
				sector.dataEndGood = true;
				field.bytes.resize(length);
				sector.data = std::move(field.bytes);
			}
		}
		sectors.push_back(std::move(sector));
	}
	// Data fields that no address field introduces. Their length is unknown.
	for (size_t i = 0; i < marks.size(); ++i)
	{
		if (marks[i].address || used[i])
			continue;
		Sector sector;
		sector.dataFound = true;
		sector.dataMark = marks[i].type;
		sector.position = sector.dataPosition = marks[i].position;
		sector.track = track;
		sector.side = side;
		sectors.push_back(std::move(sector));
	}
	return sectors;
}

std::vector<Sector> decodeGcr(const TrackBits& bits, unsigned track, unsigned side)
{
	std::vector<Sector> sectors;
	if (!bits.count)
		return sectors;
	const auto bytes = controllerBytes(bits);
	std::vector<Mark> marks;
	// D5 and AA are not in the data alphabet, so these three bytes can only be a mark.
	for (size_t i = 0; i + 2 < bytes.size(); ++i)
	{
		if (bytes[i].start >= bits.count && bytes[i].start < 2 * bits.count && bytes[i].value == 0xd5 &&
			bytes[i + 1].value == 0xaa && (bytes[i + 2].value == 0x96 || bytes[i + 2].value == 0xad))
			addMark(marks, {bytes[i].start - bits.count, i, bytes[i + 2].value == 0x96, bytes[i + 2].value});
	}

	const auto dataField = [&](const Mark& mark, Sector& sector) {
		sector.dataFound = true;
		sector.dataMark = mark.type;
		sector.dataPosition = mark.position;
		if (const DiskByte* field = gcrField(bytes, mark, GcrDataField, bits.count))
			gcrData(field, sector);
	};

	std::vector<bool> used(marks.size());
	for (size_t i = 0; i < marks.size(); ++i)
	{
		if (!marks[i].address)
			continue;
		Sector sector;
		sector.headerFound = true;
		sector.position = marks[i].position;
		sector.track = track;
		sector.side = side;
		const DiskByte* header = gcrField(bytes, marks[i], 7, bits.count);
		if (header)
			gcrHeader(header, sector);
		const size_t next = (i + 1) % marks.size();
		if (!marks[next].address)
		{
			used[next] = true;
			dataField(marks[next], sector);
			if (header)
			{
				const uint32_t end = (header[6].start + 8) % bits.count;
				sector.gap = (marks[next].position + bits.count - end) % bits.count;
			}
		}
		sectors.push_back(std::move(sector));
	}
	for (size_t i = 0; i < marks.size(); ++i)
	{
		if (marks[i].address || used[i])
			continue;
		Sector sector;
		sector.track = track;
		sector.side = side;
		dataField(marks[i], sector);
		sector.position = sector.dataPosition;
		sector.number = sector.dataNumber < 0 ? 0 : sector.dataNumber;
		sectors.push_back(std::move(sector));
	}
	return sectors;
}
}

unsigned sectorsPerTrack(Encoding encoding, unsigned track)
{
	if (track >= 80)
		return 0;
	// Inside Macintosh Disk Driver geometry and ECMA-125 HD geometry.
	return encoding == Encoding::GCR ? 12 - track / 16 : 18;
}

std::vector<Sector> decodeTrack(const TrackBits& bits, Encoding encoding, unsigned track, unsigned side)
{
	if (bits.count > MaximumTrackBits || (bits.count + 7) / 8 > bits.bytes.size())
		throw io_error("Invalid floppy bit track length");
	const bool gcr = encoding == Encoding::GCR;
	auto sectors = gcr ? decodeGcr(bits, track, side) : decodeMfm(bits, track, side);
	std::stable_sort(sectors.begin(), sectors.end(), [](const Sector& a, const Sector& b) {
		return a.position < b.position;
	});

	std::array<bool, 256> claimed{};
	for (const auto& sector : sectors)
	{
		if (sector.headerFound && sector.headerEncodingGood && sector.track == track && sector.side == side)
			claimed[sector.number] = true;
	}
	const unsigned first = gcr ? 0 : 1;
	for (unsigned number = first; number < first + sectorsPerTrack(encoding, track); ++number)
	{
		if (claimed[number])
			continue;
		Sector missing;
		missing.track = track;
		missing.side = side;
		missing.number = number;
		sectors.push_back(std::move(missing));
	}
	return sectors;
}

TrackBits recoverFlux(const std::vector<uint8_t>& intervals, unsigned cellTicks)
{
	if (!cellTicks || cellTicks > 255 || intervals.size() > MaximumTrackBits)
		throw io_error("Invalid floppy flux timing or length");
	TrackBits result;
	if (intervals.empty())
		return result;

	// Clock recovery: an interval is a whole number of cells. The drive's speed is measured first, from
	// the intervals that are within 10% of one to four nominal cells; then every interval is rounded to
	// the nearest number of cells of the measured length.
	unsigned ticks = 0;
	uint64_t measured = 0, cells = 0;
	for (uint8_t interval : intervals)
	{
		ticks += interval;
		if (interval == 255)
			continue;
		if (!ticks)
			throw io_error("Zero interval in floppy flux track");
		const unsigned span = (ticks + cellTicks / 2) / cellTicks;
		if (span && span <= 4 && 10 * ticks >= 9 * cellTicks * span && 10 * ticks <= 11 * cellTicks * span)
		{
			measured += ticks;
			cells += span;
		}
		ticks = 0;
	}
	if (ticks)
		throw io_error("Unterminated interval in floppy flux track");
	if (!cells)
	{
		measured = cellTicks;
		cells = 1;
	}
	for (uint8_t interval : intervals)
	{
		ticks += interval;
		if (interval == 255)
			continue;
		const auto span = std::max<uint64_t>(1, (ticks * cells + measured / 2) / measured);
		if (span > MaximumTrackBits - result.count)
			throw io_error("Recovered floppy flux track is too long");
		result.count += span;
		result.bytes.resize((result.count + 7) / 8);
		result.bytes.back() |= 0x80 >> ((result.count - 1) % 8);
		ticks = 0;
	}
	return result;
}
}
