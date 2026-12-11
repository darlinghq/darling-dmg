// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "APFSReadOnlyVolume.h"
#include "MemoryReader.h"
#include "exceptions.h"
#include <ApfsLib/ApfsContainer.h>
#include <ApfsLib/ApfsDir.h>
#include <ApfsLib/ApfsVolume.h>
#include <ApfsLib/Decmpfs.h>
#include <algorithm>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>

namespace {

class PartitionDevice final : public Device
{
public:
	explicit PartitionDevice(const std::shared_ptr<Reader>& source) : m_source(source) {}

	bool Open(const char*) override { return !!m_source; }
	void Close() override {}
	uint64_t GetSize() const override { return m_source->length(); }

	bool Read(void* data, uint64_t offset, uint64_t length) override
	{
		const auto size = GetSize();
		if (offset > size || length > size - offset)
			return false;
		auto* buffer = static_cast<uint8_t*>(data);
		while (length != 0) {
			const auto chunk = static_cast<int32_t>(std::min<uint64_t>(length, INT32_MAX));
			if (m_source->read(buffer, chunk, offset) != chunk)
				return false;
			buffer += chunk;
			offset += chunk;
			length -= chunk;
		}
		return true;
	}

private:
	std::shared_ptr<Reader> m_source;
};

struct Mount {
	explicit Mount(const std::shared_ptr<Reader>& partition)
		: device(partition), container(&device, 0, device.GetSize())
	{
		if (!container.Init())
			throw io_error("Unable to read the APFS container");
		volume.reset(container.GetVolume(0));
		if (!volume)
			throw function_not_implemented_error("Unable to open the first APFS volume");
		directory.reset(new ApfsDir(*volume));
	}

	PartitionDevice device;
	ApfsContainer container;
	std::unique_ptr<ApfsVolume> volume;
	std::unique_ptr<ApfsDir> directory;
	std::mutex mutex;
};

class APFSFileReader final : public Reader
{
public:
	APFSFileReader(const std::shared_ptr<Mount>& mount, uint64_t id, uint64_t size)
		: m_mount(mount), m_id(id), m_size(size) {}

	uint64_t length() override { return m_size; }

	int32_t read(void* buffer, int32_t count, uint64_t offset) override
	{
		if (count < 0)
			throw io_error("Invalid APFS read length");
		if (offset >= m_size || count == 0)
			return 0;
		count = static_cast<int32_t>(std::min<uint64_t>(count, m_size - offset));
		std::lock_guard<std::mutex> lock(m_mount->mutex);
		if (!m_mount->directory->ReadFile(buffer, m_id, offset, count))
			throw io_error("Unable to read the APFS file extent");
		return count;
	}

private:
	std::shared_ptr<Mount> m_mount;
	uint64_t m_id;
	uint64_t m_size;
};

class Volume final : public ReadOnlyVolume
{
public:
	explicit Volume(const std::shared_ptr<Reader>& partition)
		: m_mount(std::make_shared<Mount>(partition)) {}

	const char* filesystemKind() const override { return "apfs"; }
	std::string volumeName() override { return m_mount->volume->name(); }
	uint32_t blockSize() const override { return m_mount->container.GetBlocksize(); }

	void usage(uint64_t& totalBytes, uint64_t& freeBytes) const override
	{
		totalBytes = m_mount->container.GetBlockCount() * blockSize();
		freeBytes = m_mount->container.GetFreeBlocks() * blockSize();
	}

	struct stat stat(const std::string& path) override
	{
		std::lock_guard<std::mutex> lock(m_mount->mutex);
		return statInode(resolve(path));
	}

	std::map<std::string, struct stat> listDirectory(const std::string& path) override
	{
		std::lock_guard<std::mutex> lock(m_mount->mutex);
		std::vector<ApfsDir::DirRec> records;
		const auto id = resolve(path);
		if (!dir().ListDirectory(records, id))
			throw io_error("Unable to list the APFS directory");
		std::map<std::string, struct stat> result;
		result.emplace(".", statInode(id));
		result.emplace("..", statInode(id == 2 ? id : lookupInode(id).parent_id));
		for (const auto& entry : records)
			result.emplace(entry.name, statInode(entry.file_id));
		return result;
	}

	std::shared_ptr<Reader> openFile(const std::string& path) override
	{
		std::lock_guard<std::mutex> lock(m_mount->mutex);
		const auto id = resolve(path);
		const auto inode = lookupInode(id);
		if (S_ISLNK(inode.mode)) {
			auto target = readLink(id);
			return std::make_shared<MemoryReader>(std::move(target));
		}
		if (!S_ISREG(inode.mode))
			throw function_not_implemented_error("Only APFS files and symlinks can be read");
		if (inode.bsd_flags & APFS_UF_COMPRESSED) {
			const auto metadata = compressionInfo(id);
			std::vector<uint8_t> data;
			if (!DecompressFile(dir(), id, data, metadata) || data.size() != compressedFileSize(metadata))
				throw io_error("Unable to decompress the APFS file");
			return std::make_shared<MemoryReader>(std::move(data));
		}
		return std::make_shared<APFSFileReader>(m_mount, inode.private_id, inode.ds_size);
	}

	std::vector<std::string> listXattr(const std::string& path) override
	{
		std::lock_guard<std::mutex> lock(m_mount->mutex);
		std::vector<std::string> names;
		if (!dir().ListAttributes(names, resolve(path)))
			throw io_error("Unable to list APFS extended attributes");
		names.erase(std::remove(names.begin(), names.end(), "com.apple.fs.symlink"), names.end());
		return names;
	}

	std::vector<uint8_t> getXattr(const std::string& path, const std::string& name) override
	{
		std::lock_guard<std::mutex> lock(m_mount->mutex);
		std::vector<uint8_t> data;
		if (name == "com.apple.fs.symlink" || !dir().GetAttribute(data, resolve(path), name.c_str()))
			throw no_data_error();
		return data;
	}

private:
	ApfsDir& dir() const { return *m_mount->directory; }

	uint64_t resolve(const std::string& path) const
	{
		// APFS reserves inode 2 for the volume root.
		uint64_t id = 2;
		for (size_t start = path.find_first_not_of('/'); start != std::string::npos;) {
			const auto end = path.find('/', start);
			const std::string component = path.substr(start, end - start);
			ApfsDir::DirRec entry;
			if (!dir().LookupName(entry, id, component.c_str()))
				throw file_not_found_error(path);
			id = entry.file_id;
			start = end == std::string::npos ? end : path.find_first_not_of('/', end);
		}
		return id;
	}

	ApfsDir::Inode lookupInode(uint64_t id) const
	{
		ApfsDir::Inode inode;
		if (!dir().GetInode(inode, id))
			throw io_error("Unable to read the APFS inode");
		return inode;
	}

	std::vector<uint8_t> readLink(uint64_t id) const
	{
		std::vector<uint8_t> target;
		if (!dir().GetAttribute(target, id, "com.apple.fs.symlink") || target.empty())
			throw io_error("Unable to read the APFS symlink");
		if (target.back() == 0)
			target.pop_back();
		return target;
	}

	std::vector<uint8_t> compressionInfo(uint64_t id) const
	{
		std::vector<uint8_t> data;
		if (!dir().GetAttribute(data, id, "com.apple.decmpfs") || data.size() < sizeof(CompressionHeader))
			throw io_error("Missing APFS compression header");
		return data;
	}

	static uint64_t compressedFileSize(const std::vector<uint8_t>& metadata)
	{
		CompressionHeader header;
		memcpy(&header, metadata.data(), sizeof(header));
		return header.size;
	}

	struct stat statInode(uint64_t id) const
	{
		const auto inode = lookupInode(id);
		struct stat st = {};
		st.st_ino = id;
		st.st_mode = inode.mode;
		st.st_uid = inode.owner;
		st.st_gid = inode.group;
		st.st_nlink = S_ISDIR(inode.mode) ? 2 : std::max<uint64_t>(1, inode.nchildren_nlink);
		st.st_rdev = inode.rdev;
		st.st_blksize = blockSize();
		st.st_blocks = inode.ds_alloced_size / 512;
		st.st_size = inode.ds_size;
		if (S_ISLNK(inode.mode))
			st.st_size = readLink(id).size();
		else if (S_ISREG(inode.mode) && (inode.bsd_flags & APFS_UF_COMPRESSED))
			st.st_size = compressedFileSize(compressionInfo(id));
		const int64_t nanos = 1000000000;
		st.st_atime = static_cast<int64_t>(inode.access_time) / nanos;
		st.st_mtime = static_cast<int64_t>(inode.mod_time) / nanos;
		st.st_ctime = static_cast<int64_t>(inode.change_time) / nanos;
		return st;
	}

	std::shared_ptr<Mount> m_mount;
};

}

std::shared_ptr<ReadOnlyVolume> openAPFSVolume(const std::shared_ptr<Reader>& partition)
{
	return std::make_shared<Volume>(partition);
}
