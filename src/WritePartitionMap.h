// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_WRITE_PARTITION_MAP_H
#define DARLING_DMG_WRITE_PARTITION_MAP_H

#include "WritableStore.h"

enum class PartitionMap { None, GPT, Apple };

struct VolumeRange
{
	uint64_t offset, length;
};

// On a new store, writes one HFS partition and returns the byte range to format.
VolumeRange writePartitionMap(WritableStore& store, PartitionMap map);
VolumeRange findHFSPartition(const std::shared_ptr<Reader>& store);

#endif
