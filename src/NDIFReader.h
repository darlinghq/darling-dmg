// Copyright (C) 2026 Lubos Dolezel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DARLING_DMG_NDIF_READER_H
#define DARLING_DMG_NDIF_READER_H

#include "Reader.h"
#include <memory>

// Returns the virtual disk described by the 'bcem' resource, or null when the
// resource fork does not contain an NDIF block map.
std::shared_ptr<Reader> openNDIF(const std::shared_ptr<Reader>& dataFork,
	const std::shared_ptr<Reader>& resourceFork);

#endif
