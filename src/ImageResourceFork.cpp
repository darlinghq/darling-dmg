// Copyright (C) 2026 Lubos Dolezel
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ImageResourceFork.h"
#include "FileReader.h"
#include "MemoryReader.h"
#include "SubReader.h"
#include "be.h"
#include "exceptions.h"
#include <cstring>
#include <fcntl.h>
#include <sys/xattr.h>
#include <unistd.h>
#include <vector>

namespace
{
constexpr uint32_t AppleDoubleMagic = 0x00051607;
constexpr uint32_t AppleDoubleVersion = 0x00020000;
constexpr uint32_t ResourceForkEntry = 2;
constexpr uint64_t AppleDoubleHeaderSize = 26;
constexpr uint64_t AppleDoubleEntrySize = 12;
constexpr size_t MaximumResourceForkAttribute = 64 * 1024 * 1024;

uint16_t read16(const uint8_t* bytes)
{
	uint16_t value;
	std::memcpy(&value, bytes, sizeof(value));
	return be(value);
}

uint32_t read32(const uint8_t* bytes)
{
	uint32_t value;
	std::memcpy(&value, bytes, sizeof(value));
	return be(value);
}

std::shared_ptr<Reader> extendedAttribute(const std::string& path)
{
#ifdef __linux__
	const char name[] = "user.com.apple.ResourceFork";
	ssize_t size = getxattr(path.c_str(), name, nullptr, 0);
#elif defined(__APPLE__)
	const char name[] = "com.apple.ResourceFork";
	ssize_t size = getxattr(path.c_str(), name, nullptr, 0, 0, 0);
#else
	(void)path;
	return nullptr;
#endif
	if (size < 0)
		return nullptr;
	if (size == 0)
		return nullptr;
	if (size > ssize_t(MaximumResourceForkAttribute))
		return nullptr;
	std::vector<uint8_t> bytes(size);
#ifdef __linux__
	const ssize_t got = getxattr(path.c_str(), name, bytes.data(), bytes.size());
#elif defined(__APPLE__)
	const ssize_t got = getxattr(path.c_str(), name, bytes.data(), bytes.size(), 0, 0);
#endif
	if (got < 0)
		return nullptr;
	if (got != size)
		return nullptr;
	return std::make_shared<MemoryReader>(std::move(bytes));
}

std::string companionPath(const std::string& path)
{
	const size_t slash = path.rfind('/');
	if (slash == std::string::npos)
		return "._" + path;
	return path.substr(0, slash + 1) + "._" + path.substr(slash + 1);
}

std::shared_ptr<Reader> appleDouble(const std::string& path)
{
	const std::string companion = companionPath(path);
	const int fd = open(companion.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0)
		return nullptr;
	auto file = std::make_shared<FileReader>(fd);
	close(fd);

	uint8_t header[AppleDoubleHeaderSize];
	if (file->read(header, sizeof(header), 0) != sizeof(header))
		return nullptr;
	if (read32(header) != AppleDoubleMagic)
		return nullptr;
	if (read32(header + 4) != AppleDoubleVersion)
		return nullptr;
	const uint64_t entries = read16(header + 24);
	const uint64_t tableLength = entries * AppleDoubleEntrySize;
	if (tableLength > file->length() - AppleDoubleHeaderSize)
		return nullptr;

	std::shared_ptr<Reader> resource;
	for (uint64_t index = 0; index < entries; ++index)
	{
		uint8_t entry[AppleDoubleEntrySize];
		if (file->read(entry, sizeof(entry), AppleDoubleHeaderSize + index * AppleDoubleEntrySize) != sizeof(entry))
			return nullptr;
		if (read32(entry) != ResourceForkEntry)
			continue;
		if (resource)
			return nullptr;
		const uint64_t offset = read32(entry + 4);
		const uint64_t length = read32(entry + 8);
		if (length == 0 || offset < AppleDoubleHeaderSize + tableLength || offset > file->length() ||
				length > file->length() - offset)
			return nullptr;
		resource = std::make_shared<SubReader>(file, offset, length);
	}
	return resource;
}
}

std::shared_ptr<Reader> imageResourceFork(const std::string& path)
{
	try
	{
		if (auto fork = extendedAttribute(path))
			return fork;
		return appleDouble(path);
	}
	catch (const io_error&)
	{
		return nullptr;
	}
}
