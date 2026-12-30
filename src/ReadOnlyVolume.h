// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_READ_ONLY_VOLUME_H
#define DARLING_DMG_READ_ONLY_VOLUME_H

#include <map>
#include <memory>
#include <string>
#include <sys/stat.h>
#include <vector>
#include "Reader.h"

class ReadOnlyVolume
{
public:
	virtual ~ReadOnlyVolume() = default;

	virtual const char* filesystemKind() const = 0;
	virtual std::string volumeName() = 0;
	virtual uint32_t blockSize() const = 0;
	// Whether listXattr and getXattr have all extended attributes there are. HFS volumes have large resource forks in
	// "._" files (see HFSReadOnlyVolume), and on a file system without attributes other programs make such files.
	virtual bool xattrsAreComplete() const { return false; }
	virtual void usage(uint64_t& totalBytes, uint64_t& freeBytes) const = 0;
	// The numbers of files and folders (the root folder is not counted) that the volume header records; false if it records none
	virtual bool itemCounts(uint32_t& files, uint32_t& folders) const { return false; }

	virtual struct stat stat(const std::string& path) = 0;
	virtual std::map<std::string, struct stat> listDirectory(const std::string& path) = 0;
	// The same for a caller that needs only names, inode numbers and file types (st_ino and the type in st_mode; the
	// rest is not set, or not used). A volume that has these in the directory itself should not look up each file.
	virtual std::map<std::string, struct stat> listNames(const std::string& path) { return listDirectory(path); }
	virtual std::shared_ptr<Reader> openFile(const std::string& path) = 0;
	virtual std::vector<std::string> listXattr(const std::string& path) = 0;
	virtual std::vector<uint8_t> getXattr(const std::string& path, const std::string& name) = 0;
	// The same for a caller to whom a missing attribute is an ordinary answer: false for a file without it. A volume
	// that can tell without an exception should, most files have none of the attributes that are asked for.
	virtual bool findXattr(const std::string& path, const std::string& name, std::vector<uint8_t>& data)
	{
		data = getXattr(path, name);
		return true;
	}
};

#endif
