// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_IMAGE_COMMANDS_H
#define DARLING_DMG_IMAGE_COMMANDS_H

#include "UDIFWriter.h"

struct ImageCommand
{
	bool convert = false, overwrite = false, attach = false;
	bool quiet = false, verbose = false, plist = false, caseSensitive = false;
	ImageFormat format = ImageFormat::UDRW;
	// The default of hdiutil on macOS 26.7.3 for HFS+.
	PartitionMap map = PartitionMap::GPT;
	uint64_t size = 0;
	std::string source, destination, name;
};

// Arguments begin just after create or convert.
ImageCommand parseImageCommand(bool convert, int argc, const char* const* argv);
void runImageCommand(const ImageCommand& command);
std::string imageCommandResult(const ImageCommand& command);
std::shared_ptr<Reader> openImagePayload(const std::string& path);

#endif
