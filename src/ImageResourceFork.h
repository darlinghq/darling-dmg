// Copyright (C) 2026 Lubos Dolezel
// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef DARLING_DMG_IMAGE_RESOURCE_FORK_H
#define DARLING_DMG_IMAGE_RESOURCE_FORK_H

#include "Reader.h"
#include <memory>
#include <string>

// Finds the resource fork associated with a plain data-fork file. On Linux it
// first checks user.com.apple.ResourceFork, then the AppleDouble companion.
std::shared_ptr<Reader> imageResourceFork(const std::string& path);

#endif
