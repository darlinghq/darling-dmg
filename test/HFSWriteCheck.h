// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_HFS_WRITE_CHECK_H
#define DARLING_DMG_HFS_WRITE_CHECK_H

#include "Reader.h"
#include <cstdint>

void checkHFSImage(Reader& image, uint64_t start, uint64_t length);

#endif
