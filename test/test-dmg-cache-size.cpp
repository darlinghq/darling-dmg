// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

// The cache of decompressed blocks follows the memory of the machine, between 32 and 160 MB.

#include "DMGDisk.h"
#include <iostream>

int main()
{
	const uint64_t GB = uint64_t(1) << 30;
	const struct { uint64_t memory; size_t blocks; } cases[] = {
		{0, 8000}, {1 * GB, 8000}, {8 * GB, 16384}, {16 * GB, 32768}, {32 * GB, 40000}, {UINT64_MAX, 40000},
	};
	int failures = 0;
	for (const auto& c : cases)
	{
		const size_t blocks = DMGDisk::cachedBlocks(c.memory);
		if (blocks != c.blocks)
		{
			std::cerr << "FAIL: " << blocks << " blocks for " << c.memory << " bytes, expected " << c.blocks << std::endl;
			failures++;
		}
	}
	return failures ? 1 : 0;
}
