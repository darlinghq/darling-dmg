// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_WRITABLE_STORE_H
#define DARLING_DMG_WRITABLE_STORE_H

#include "Reader.h"
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <system_error>

class StorageError : public std::system_error
{
public:
	StorageError(int error, const std::string& message)
		: std::system_error(error, std::generic_category(), message) {}
};

enum class StoreFormat { Raw, SparseImage, SparseBundle };

class WritableStore : public Reader
{
public:
	// Writes are exact. Failures throw StorageError with a POSIX error number.
	virtual void write(const void* data, int32_t count, uint64_t offset) = 0;
	virtual void grow(uint64_t length) = 0;
	virtual void zero(uint64_t offset, uint64_t count);
	virtual void flush() = 0;

	static std::shared_ptr<WritableStore> create(const std::string& path, StoreFormat format,
		uint64_t length, uint64_t bandSize = 0);
	static std::shared_ptr<WritableStore> open(const std::string& path);
	static std::shared_ptr<WritableStore> open(const std::string& path, StoreFormat& format);
	using Admission = std::function<void(const std::shared_ptr<Reader>&, StoreFormat)>;
	static std::shared_ptr<WritableStore> openChecked(const std::string& path, const Admission& admit,
		int expectedDescriptor = -1);

private:
	friend class HFSWriteVolume;
	std::atomic<bool> m_volumeOpen{false};
};

// Returns null for a regular file without sparse-image magic.
std::shared_ptr<Reader> openSparseImage(const std::shared_ptr<Reader>& file);
std::shared_ptr<Reader> openSparseBundle(int directory);

// Hold this token for the lifetime of a read-only mount of the given descriptor.
std::shared_ptr<void> lockImageForMount(int fd, bool directory, bool exclusive = false);

#endif
