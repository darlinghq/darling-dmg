// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "HFSWriteVolume.h"
#include <iostream>
#include <unistd.h>

int main(int argc, char** argv)
{
	try
	{
		if (argc != 3)
			throw std::invalid_argument("usage: FuseWriteImage <file> <size MiB>");
		size_t end = 0;
		const std::string megabytes = argv[2];
		const auto size = std::stoull(megabytes, &end);
		if (end != megabytes.size() || size < 4 || size > 4096)
			throw std::invalid_argument("image size must be from 4 to 4096 MiB");
		const uint64_t bytes = size * 1024 * 1024;
		auto store = WritableStore::create(argv[1], StoreFormat::Raw, bytes);
		HFSWriteVolume::Format format;
		format.name = "FUSE write test";
		format.rootOwner = getuid();
		format.rootGroup = getgid();
		HFSWriteVolume::format(store, {0, bytes}, format);
	}
	catch (const std::exception& error)
	{
		std::cerr << error.what() << '\n';
		return 1;
	}
	return 0;
}
