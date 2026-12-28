// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_TWO_IMG_READER_H
#define DARLING_DMG_TWO_IMG_READER_H

#include "Reader.h"
#include <memory>

// Returns the disk carried by a 2IMG file, or null when the signature is absent.
std::shared_ptr<Reader> open2IMG(const std::shared_ptr<Reader>& file);

#endif
