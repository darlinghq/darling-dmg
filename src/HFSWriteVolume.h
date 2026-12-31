// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_HFS_WRITE_VOLUME_H
#define DARLING_DMG_HFS_WRITE_VOLUME_H

#include "WritePartitionMap.h"
#include <map>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <vector>

class HFSWriteVolume
{
public:
	struct Format
	{
		std::string name = "Untitled";
		uint32_t blockSize = 4096;
		bool caseSensitive = false;
		uid_t rootOwner = 0;
		gid_t rootGroup = 0;
	};
	struct Entry
	{
		struct stat status;
		time_t creationTime;
		uint32_t bsdFlags;
	};
	struct Times
	{
		time_t access, modification, creation;
	};

	// Formatting replaces the filesystem in this range. The result is clean and unjournaled.
	static void format(std::shared_ptr<WritableStore> store, VolumeRange range, const Format& options);
	static std::unique_ptr<HFSWriteVolume> open(std::shared_ptr<WritableStore> store,
		VolumeRange range);
	static std::unique_ptr<HFSWriteVolume> open(const std::string& path);
	// Waits for the writer of a mounted image to release it, then checks that the volume was closed cleanly.
	// False if the writer still has it after that many seconds.
	static bool waitForMountClose(int fd, bool bundle, unsigned seconds);
	std::string volumeName();
	static std::unique_ptr<HFSWriteVolume> openForMount(const std::string& path,
		std::shared_ptr<WritableStore>* mountLifetime = nullptr, int expectedDescriptor = -1);
	~HFSWriteVolume();

	using CNID = uint32_t;
	static constexpr CNID Root = 2;
	// TN1150 provides a mount-version field for identifying the writer.
	static constexpr uint32_t WriterVersion = 0x64444d47; // dDMG

	// An inode is stable across rename and hard links. Child names are single
	// components in the same spelling convention as the path-based interface.
	class Reference
	{
	public:
		enum class Kind { Path, Inode, Child };
		static Reference path(const std::string& path) { return {Kind::Path, 0, path}; }
		static Reference inode(CNID id) { return {Kind::Inode, id, {}}; }
		static Reference child(CNID directory, const std::string& name) { return {Kind::Child, directory, name}; }
		Kind kind() const { return m_kind; }
		CNID id() const { return m_id; }
		const std::string& name() const { return m_name; }
	private:
		Reference(Kind kind, CNID id, const std::string& name) : m_kind(kind), m_id(id), m_name(name) {}
		Kind m_kind;
		CNID m_id;
		std::string m_name;
	};

	struct Attributes
	{
		enum Field { Mode = 1, Owner = 2, Group = 4, Size = 8, Access = 16, Modification = 32, Creation = 64 };
		unsigned fields = 0;
		mode_t mode = 0;
		uid_t uid = 0;
		gid_t gid = 0;
		uint64_t size = 0;
		Times times{};
	};

	Entry stat(const Reference& entry);
	CNID parent(CNID directory);
	static std::string displayName(const std::string& name);
	void checkWrite(CNID id, bool append);
	std::map<std::string, Entry> listDirectory(const Reference& directory);
	int32_t read(const Reference& entry, void* data, int32_t count, uint64_t offset, bool resource = false);
	std::string readlink(const Reference& entry);
	uint64_t resourceSize(CNID id);
	std::vector<uint8_t> visibleFinderInfo(CNID id);
	Entry create(const Reference& entry, mode_t mode, uid_t uid, gid_t gid);
	Entry mkdir(const Reference& entry, mode_t mode, uid_t uid, gid_t gid);
	void unlink(const Reference& entry);
	void rmdir(const Reference& entry);
	void rename(const Reference& from, const Reference& to);
	Entry symlink(const std::string& target, const Reference& entry, uid_t uid, gid_t gid);
	void link(const Reference& from, const Reference& to);
	int32_t write(const Reference& entry, const void* data, int32_t count, uint64_t offset,
		bool resource = false, bool append = false);
	Entry setattr(const Reference& entry, const Attributes& attributes, bool resource = false);
	void chflags(const Reference& entry, uint32_t flags);

	// Open handles pin regular-file data until the last release.
	void retain(CNID id);
	void release(CNID id);

	// Paths are absolute, with the same colon mapping as the read-only reader.
	// Symlinks are operated on directly. Callers resolve them when required.
	Entry stat(const std::string& path);
	std::map<std::string, Entry> listDirectory(const std::string& path);
	int32_t read(const std::string& path, void* data, int32_t count, uint64_t offset, bool resource = false);
	std::string readlink(const std::string& path);
	struct statvfs statfs();

	void create(const std::string& path, mode_t mode, uid_t uid = 0, gid_t gid = 0);
	void mkdir(const std::string& path, mode_t mode, uid_t uid = 0, gid_t gid = 0);
	void unlink(const std::string& path);
	void rmdir(const std::string& path);
	void rename(const std::string& from, const std::string& to);
	void symlink(const std::string& target, const std::string& path, uid_t uid = 0, gid_t gid = 0);
	void link(const std::string& from, const std::string& to);
	int32_t write(const std::string& path, const void* data, int32_t count, uint64_t offset, bool resource = false);
	void truncate(const std::string& path, uint64_t length, bool resource = false);
	void chmod(const std::string& path, mode_t mode);
	void chown(const std::string& path, uid_t uid, gid_t gid);
	void utimes(const std::string& path, const Times& times);
	void chflags(const std::string& path, uint32_t flags);

	enum class XattrMode { Set, Create, Replace };
	// The BSD flags which a catalog record holds, without UF_COMPRESSED.
	static constexpr uint32_t SettableFlags = 0x00ff00df;
	static constexpr size_t MaximumXattrSize = 1024 * 1024;
	std::vector<std::string> listXattr(const std::string& path);
	std::vector<uint8_t> getXattr(const std::string& path, const std::string& name);
	void setXattr(const std::string& path, const std::string& name, const std::vector<uint8_t>& data,
		XattrMode mode = XattrMode::Set);
	void removeXattr(const std::string& path, const std::string& name);

	// The attributes of up to largest bytes.
	std::vector<std::string> listXattr(const Reference& entry, uint64_t largest = UINT64_MAX);
	std::vector<uint8_t> getXattr(const Reference& entry, const std::string& name);
	void setXattr(const Reference& entry, const std::string& name, const std::vector<uint8_t>& data,
		XattrMode mode = XattrMode::Set);
	void removeXattr(const Reference& entry, const std::string& name);

	// Flush leaves the session marked in use. Close publishes clean headers and releases the store.
	void flush();
	void close();
	bool writeFailed();
	void abandon();
private:
	class Impl;
	explicit HFSWriteVolume(std::unique_ptr<Impl> impl);
	std::unique_ptr<Impl> m_impl;
};

#endif
