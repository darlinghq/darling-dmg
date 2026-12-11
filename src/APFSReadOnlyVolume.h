// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_APFS_READ_ONLY_VOLUME_H
#define DARLING_DMG_APFS_READ_ONLY_VOLUME_H

#include "ReadOnlyVolume.h"

std::shared_ptr<ReadOnlyVolume> openAPFSVolume(const std::shared_ptr<Reader>& partition);

#endif
