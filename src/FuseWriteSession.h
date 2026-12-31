// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_FUSE_WRITE_SESSION_H
#define DARLING_DMG_FUSE_WRITE_SESSION_H

#include "HFSWriteVolume.h"
#include <chrono>
#include <functional>
#include <mutex>
#include <unordered_map>

class FuseWriteSession
{
public:
	using Inode = HFSWriteVolume::CNID;
	using Entry = HFSWriteVolume::Entry;
	using Handle = uint64_t;
	struct Opened { Entry entry; Handle handle; };
	struct DirEntry { std::string name; Entry entry; };

	explicit FuseWriteSession(std::unique_ptr<HFSWriteVolume> volume);
	static std::unique_ptr<FuseWriteSession> openImage(const std::string& path,
		std::shared_ptr<WritableStore>* mountLifetime = nullptr, int expectedDescriptor = -1);
	void configureGuest(const std::string& path, bool noBrowse);
	void onReady(std::function<void()> callback);
	void ready();

	Entry lookup(Inode parent, const std::string& name);
	Entry getattr(Inode id);
	Entry setattr(Inode id, const HFSWriteVolume::Attributes& changes);
	std::string readlink(Inode id);
	Entry mknod(Inode parent, const std::string& name, mode_t mode, uid_t uid, gid_t gid);
	Entry mkdir(Inode parent, const std::string& name, mode_t mode, uid_t uid, gid_t gid);
	void unlink(Inode parent, const std::string& name);
	void rmdir(Inode parent, const std::string& name);
	Entry symlink(Inode parent, const std::string& name, const std::string& target, uid_t uid, gid_t gid);
	void rename(Inode parent, const std::string& name, Inode destination, const std::string& newName);
	Entry link(Inode id, Inode parent, const std::string& name);
	Handle open(Inode id, int flags);
	Opened create(Inode parent, const std::string& name, mode_t mode, uid_t uid, gid_t gid, int flags);
	size_t read(Inode id, Handle handle, void* data, size_t count, off_t offset);
	size_t write(Inode id, Handle handle, const void* data, size_t count, off_t offset, bool fromCache = false);
	void release(Inode id, Handle handle);
	Handle opendir(Inode id);
	std::shared_ptr<const std::vector<DirEntry>> readdir(Inode id, Handle handle);
	void releasedir(Inode id, Handle handle);
	struct statvfs statfs();
	void setxattr(Inode id, const std::string& name, const std::vector<uint8_t>& data, int flags);
	std::vector<uint8_t> getxattr(Inode id, const std::string& name);
	std::vector<uint8_t> listxattr(Inode id);
	void removexattr(Inode id, const std::string& name);
	void flush(Inode id, Handle handle);
	void fsync(Inode id, Handle handle);
	void fsyncdir(Inode id, Handle handle);
	void finish();
	int millisecondsToFlush();
	void flushIfDue();
	static constexpr size_t MaximumIO = 1024 * 1024;

private:
	using Clock = std::chrono::steady_clock;
	struct File { Inode id; int flags; };
	struct Directory { Inode id; std::shared_ptr<const std::vector<DirEntry>> entries; };
	using Guard = std::unique_lock<std::mutex>;

	template<typename Operation>
	auto run(bool changes, Operation operation) -> decltype(operation());
	void changed();
	void flushLocked();
	File file(Inode id, Handle handle) const;
	const Directory& directory(Inode id, Handle handle) const;
	Handle openFile(Inode id, const Entry& entry, int flags);
	Handle newHandle();

	std::unique_ptr<HFSWriteVolume> m_volume;
	std::mutex m_mutex;
	std::unordered_map<Handle, File> m_files;
	std::unordered_map<Handle, Directory> m_directories;
	Handle m_nextHandle = 1;
	bool m_readOnly = false;
	bool m_dirty = false;
	Clock::time_point m_deadline;
	std::string m_guestPath, m_guestVolume;
	bool m_noBrowse = false;
	std::function<void()> m_ready;
};

#endif
