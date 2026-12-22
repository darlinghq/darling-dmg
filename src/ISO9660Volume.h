// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DARLING_DMG_ISO9660_VOLUME_H
#define DARLING_DMG_ISO9660_VOLUME_H

#include "ReadOnlyVolume.h"

// The ISO 9660 (ECMA-119) volume in the reader, or null if it holds none.
std::shared_ptr<ReadOnlyVolume> openISO9660Volume(std::shared_ptr<Reader> reader);

#endif
