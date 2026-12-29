// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_FLOPPY_ATTRIBUTES_H
#define DARLING_DMG_FLOPPY_ATTRIBUTES_H

#include <cstdint>
#include <string>
#include <vector>

class MOOFReader;

// The value of one of the attributes described in darling-dmg/floppy_tracks.h. False if there is no such attribute;
// throws io_error if the track cannot be read from the image or does not fit.
bool floppyAttribute(MOOFReader& disk, const std::string& name, std::vector<uint8_t>& value);

#endif
