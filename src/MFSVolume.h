// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_MFS_VOLUME_H
#define DARLING_DMG_MFS_VOLUME_H

#include "ReadOnlyVolume.h"

std::shared_ptr<ReadOnlyVolume> openMFSVolume(std::shared_ptr<Reader> reader);

#endif
