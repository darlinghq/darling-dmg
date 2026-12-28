// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_PRODOS_VOLUME_H
#define DARLING_DMG_PRODOS_VOLUME_H

#include "ReadOnlyVolume.h"

std::shared_ptr<ReadOnlyVolume> openProDOSVolume(std::shared_ptr<Reader> reader);

#endif
