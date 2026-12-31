// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_UDIF_WRITER_H
#define DARLING_DMG_UDIF_WRITER_H

#include "WritePartitionMap.h"

enum class ImageFormat { UDRW, UDRO, UDZO, UDSP, UDSB };

void copyImageBytes(Reader& input, WritableStore& output);
// Encodes a disk as a UDRO or UDZO image in an empty store.
void writeUDIF(Reader& input, WritableStore& output, ImageFormat format);

#endif
