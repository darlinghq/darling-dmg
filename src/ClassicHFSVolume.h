// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DARLING_DMG_CLASSIC_HFS_VOLUME_H
#define DARLING_DMG_CLASSIC_HFS_VOLUME_H

#include "ReadOnlyVolume.h"

std::shared_ptr<ReadOnlyVolume> openClassicHFSVolume(std::shared_ptr<Reader> reader);

#endif
