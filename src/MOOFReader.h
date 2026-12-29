// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_MOOF_READER_H
#define DARLING_DMG_MOOF_READER_H

#include "FloppyTrack.h"
#include "Reader.h"
#include <memory>
#include <string>

class MOOFReader final : public Reader
{
public:
	struct Info
	{
		// Version of the INFO record.
		uint8_t version = 0;
		// Disk type from INFO. Supported types are 1 (400K), 2 (800K), and 3 (1.44M).
		uint8_t diskType = 0;
		// True if the source disk was write protected.
		bool writeProtected = false;
		// True if the tracks were synchronized when recorded.
		bool synchronized = false;
		// Nominal cell duration in 125 ns ticks.
		uint8_t cellTicks = 0;
		// Creator field as stored, including any padding.
		std::string creator;
		// Largest bit track, in 512-byte blocks, as reported by INFO.
		uint16_t largestBitTrack = 0;
		// Block containing the FLUX map. Zero means absent.
		uint16_t fluxBlock = 0;
		// Largest flux track, in 512-byte blocks. Zero disables the FLUX map.
		uint16_t largestFluxTrack = 0;
	};

	// Opens a MOOF container. Returns null when the four-byte identifier is absent.
	// Throws io_error if the container is damaged or of an unsupported disk type. Damage that only
	// affects one track is reported when that track is read.
	static std::shared_ptr<MOOFReader> open(const std::shared_ptr<Reader>& file);
	~MOOFReader() override;

	// Gives access to the metadata recorded in INFO.
	const Info& info() const;
	// Returns one revolution, recovered from flux where applicable. A blank track has zero cells.
	Floppy::TrackBits trackBits(unsigned track, unsigned side);
	// Returns what the track says, see Floppy::decodeTrack. Sides and cylinders are physical ones.
	std::vector<Floppy::Sector> trackSectors(unsigned track, unsigned side);
	// Reads bytes in Macintosh logical block order; missing or damaged sectors raise io_error.
	int32_t read(void* buffer, int32_t count, uint64_t offset) override;
	// Size of the logical block view in bytes.
	uint64_t length() override;

private:
	struct State;
	explicit MOOFReader(const std::shared_ptr<Reader>& file, uint32_t crc);
	std::unique_ptr<State> m_state;
};

#endif
