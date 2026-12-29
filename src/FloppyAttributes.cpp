// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "FloppyAttributes.h"
#include "MOOFReader.h"
#include "exceptions.h"
#include "../include/darling-dmg/floppy_tracks.h"
#include <algorithm>
#include <cstdio>

static constexpr unsigned Cylinders = 80;

static void store(std::vector<uint8_t>& value, size_t offset, uint32_t number, unsigned width)
{
	while (width--)
	{
		value[offset + width] = number;
		number >>= 8;
	}
}

static void appendSector(std::vector<uint8_t>& value, const Floppy::Sector& sector)
{
	const size_t at = value.size();
	value.resize(at + DARLING_FLOPPY_SECTOR_DATA);
	uint8_t* entry = &value[at];
	uint8_t flags = 0;
	if (sector.headerFound)
		flags |= DARLING_FLOPPY_HAS_ADDRESS
			| (sector.headerEncodingGood ? DARLING_FLOPPY_ADDRESS_ENCODING_GOOD : 0)
			| (sector.headerChecksumGood ? DARLING_FLOPPY_ADDRESS_CHECKSUM_GOOD : 0)
			| (sector.headerEndGood ? DARLING_FLOPPY_ADDRESS_END_GOOD : 0);
	if (sector.dataFound)
		flags |= DARLING_FLOPPY_HAS_DATA
			| (sector.dataEncodingGood ? DARLING_FLOPPY_DATA_ENCODING_GOOD : 0)
			| (sector.dataChecksumGood ? DARLING_FLOPPY_DATA_CHECKSUM_GOOD : 0)
			| (sector.dataEndGood ? DARLING_FLOPPY_DATA_END_GOOD : 0);
	entry[DARLING_FLOPPY_SECTOR_FLAGS] = flags;
	entry[DARLING_FLOPPY_SECTOR_TRACK] = sector.track;
	entry[DARLING_FLOPPY_SECTOR_SIDE] = sector.side;
	entry[DARLING_FLOPPY_SECTOR_NUMBER] = sector.number;
	entry[DARLING_FLOPPY_SECTOR_FORMAT] = sector.format;
	entry[DARLING_FLOPPY_SECTOR_MARK] = sector.dataMark;
	std::copy(sector.tags.begin(), sector.tags.end(), entry + DARLING_FLOPPY_SECTOR_TAGS);
	store(value, at + DARLING_FLOPPY_SECTOR_POSITION, sector.position, 4);
	store(value, at + DARLING_FLOPPY_SECTOR_LENGTH, sector.data.size(), 2);
	value.insert(value.end(), sector.data.begin(), sector.data.end());
}

bool floppyAttribute(MOOFReader& disk, const std::string& name, std::vector<uint8_t>& value)
{
	const auto& info = disk.info();
	const unsigned sides = info.diskType == 1 ? 1 : 2;

	if (name == DARLING_FLOPPY_DISK_XATTR)
	{
		value.assign(DARLING_FLOPPY_DISK_SIZE, 0);
		value[DARLING_FLOPPY_DISK_VERSION] = DARLING_FLOPPY_VERSION;
		value[DARLING_FLOPPY_DISK_ENCODING] = info.diskType == 3 ? DARLING_FLOPPY_MFM : DARLING_FLOPPY_GCR;
		value[DARLING_FLOPPY_DISK_CYLINDERS] = Cylinders;
		value[DARLING_FLOPPY_DISK_SIDES] = sides;
		value[DARLING_FLOPPY_DISK_PROTECTED] = info.writeProtected;
		return true;
	}

	unsigned track, side;
	if (sscanf(name.c_str(), DARLING_FLOPPY_TRACK_XATTR_FORMAT, &track, &side) != 2 || track >= Cylinders || side >= sides)
		return false;
	// Only the one spelling of the name.
	char exact[64];
	snprintf(exact, sizeof(exact), DARLING_FLOPPY_TRACK_XATTR_FORMAT, track, side);
	if (name != exact)
		return false;

	value.assign(DARLING_FLOPPY_TRACK_HEADER, 0);
	unsigned count = 0;
	for (const auto& sector : disk.trackSectors(track, side))
	{
		// The decoder also names the standard sectors that are not on the track.
		if (!sector.headerFound && !sector.dataFound)
			continue;
		if (value.size() + DARLING_FLOPPY_SECTOR_DATA + sector.data.size() > DARLING_FLOPPY_TRACK_MAXIMUM)
			throw io_error("Too much recorded on a floppy track");
		appendSector(value, sector);
		++count;
	}
	store(value, DARLING_FLOPPY_TRACK_CELLS, disk.trackBits(track, side).count, 4);
	store(value, DARLING_FLOPPY_TRACK_COUNT, count, 2);
	return true;
}
