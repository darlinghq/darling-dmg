// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_FLOPPY_TRACK_H
#define DARLING_DMG_FLOPPY_TRACK_H

#include <array>
#include <cstdint>
#include <vector>

// Decoding of one floppy track, independent of the container that recorded it.
namespace Floppy
{
// The longest standard track (1.44 MB) is about 200,000 cells. Allow room for gaps and speed variation.
constexpr uint32_t MaximumTrackBits = 512 * 1024;
// More marks than any track holds usefully; bounds the work a damaged or hostile track can cause.
constexpr unsigned MaximumTrackMarks = 1024;

enum class Encoding { GCR, MFM };

// One revolution. The end is followed by the beginning again.
struct TrackBits
{
	// Packed cells in recorded order, most significant bit first.
	std::vector<uint8_t> bytes;
	// Revolution length in cells. Padding in the last byte is outside the track.
	uint32_t count = 0;
};

// Everything one address mark, and the data field following it, say. Nothing is corrected:
// a later drive emulation needs the errors and oddities as much as the data.
struct Sector
{
	// An address mark was recorded. Without it the entry is either a standard sector that is not
	// on the track, or a data field that no address mark introduces.
	bool headerFound = false;
	// A data field mark was recorded.
	bool dataFound = false;
	// Cell offset of the first cell of the address mark (MFM: of its three sync marks) from the
	// start of the revolution. The data mark's offset if there is no address mark.
	uint32_t position = 0;
	// The same for the data mark. Zero without a data field.
	uint32_t dataPosition = 0;
	// Cells between the last byte of the header field (GCR: its end mark, MFM: its CRC) and the
	// data mark. Zero unless both fields are present.
	uint32_t gap = 0;

	// Cylinder number from the header, or the physical one without a header.
	uint8_t track = 0;
	// Head number from the header, or the physical one without a header.
	uint8_t side = 0;
	// Sector number from the header. Without a header the expected number, or the one in a GCR
	// data field. MFM numbers start at 1, GCR numbers at 0.
	uint8_t number = 0;
	// Apple GCR format byte. Zero for MFM.
	uint8_t format = 0;
	// Third GCR header value (side and high track bits) or the MFM head byte, as read.
	uint8_t sideField = 0;
	// MFM size code as read. Zero for GCR, which has fixed-size sectors.
	uint8_t sizeCode = 0;
	// The header field as read, checksum included: the five GCR disk bytes, or the six MFM bytes.
	std::vector<uint8_t> header;
	// The two GCR end mark bytes after the header, as read. Zero for MFM.
	std::array<uint8_t, 2> headerEnd{};
	// Header checksum as recorded and as computed from the fields: 6 bits (GCR) or CRC (MFM).
	uint16_t headerChecksum = 0;
	uint16_t headerChecksumComputed = 0;
	// All header bytes were valid for the encoding (GCR alphabet, MFM clock bits).
	bool headerEncodingGood = false;
	// The recorded checksum matches the computed one.
	bool headerChecksumGood = false;
	// The GCR end mark is DE AA. MFM has no end mark: true whenever the field was read.
	bool headerEndGood = false;

	// MFM data mark byte (FB, or F8 for deleted data) or AD for GCR; zero without a data field.
	uint8_t dataMark = 0;
	// Sector number repeated in the GCR data field, or -1 if invalid, absent or MFM.
	int16_t dataNumber = -1;
	// The two GCR end mark bytes after the data, as read. Zero for MFM.
	std::array<uint8_t, 2> dataEnd{};
	// Data checksum as recorded and as computed: three GCR bytes, first one highest, or CRC (MFM).
	uint32_t dataChecksum = 0;
	uint32_t dataChecksumComputed = 0;
	// All data field bytes were valid for the encoding.
	bool dataEncodingGood = false;
	// The recorded checksum matches the computed one.
	bool dataChecksumGood = false;
	// As headerEndGood, for the data field.
	bool dataEndGood = false;
	// GCR tag bytes in disk order. Zero for MFM.
	std::array<uint8_t, 12> tags{};
	// Payload, kept when its checksum fails. Empty if the field could not be decoded: absent,
	// longer than the track, bytes outside the GCR alphabet, or no MFM header to give its size.
	std::vector<uint8_t> data;
};

// Decodes a revolution. Entries are in the order of their position and include duplicates;
// then follows one entry without header for each standard sector no header claims.
// Throws io_error if the length is inconsistent or there are more than MaximumTrackMarks.
std::vector<Sector> decodeTrack(const TrackBits& bits, Encoding encoding, unsigned track, unsigned side);

// Recovers a revolution from the times between flux changes, in 125 ns ticks. A byte of 255 is
// added to the following one. cellTicks is the nominal bit cell.
TrackBits recoverFlux(const std::vector<uint8_t>& intervals, unsigned cellTicks);

// Number of standard sectors on one side of this cylinder; 0 outside the 80 cylinders.
unsigned sectorsPerTrack(Encoding encoding, unsigned track);
}

#endif
