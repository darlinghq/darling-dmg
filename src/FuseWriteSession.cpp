// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "FuseWriteSession.h"
#include <cstring>
#include <fcntl.h>

namespace
{
using Ref = HFSWriteVolume::Reference;
using XattrMode = HFSWriteVolume::XattrMode;
constexpr size_t XattrLimit = 65536;
const char FinderInfo[] = "com.apple.FinderInfo";
const char ResourceFork[] = "com.apple.ResourceFork";
const char UserPrefix[] = "user.";
// Darling's system call layer keeps st_flags in this attribute: a native-endian uint32_t, absent for 0.
const char BSDFlags[] = "darling.bsdflags";

std::string attrName(const std::string& name, int error)
{
	if (name.size() <= sizeof(UserPrefix) - 1 || name.compare(0, sizeof(UserPrefix) - 1, UserPrefix))
		throw StorageError(error, "Only user extended attributes are available");
	return name.substr(sizeof(UserPrefix) - 1);
}

gid_t inheritedGroup(const HFSWriteVolume::Entry& parent, gid_t group)
{
	return parent.status.st_mode & S_ISGID ? parent.status.st_gid : group;
}
}

constexpr size_t FuseWriteSession::MaximumIO;

FuseWriteSession::FuseWriteSession(std::unique_ptr<HFSWriteVolume> volume) : m_volume(std::move(volume))
{
	if (!m_volume)
		throw StorageError(EINVAL, "Missing writable volume");
}

std::unique_ptr<FuseWriteSession> FuseWriteSession::openImage(const std::string& path,
	std::shared_ptr<WritableStore>* mountLifetime, int expectedDescriptor)
{
	return std::unique_ptr<FuseWriteSession>(new FuseWriteSession(
		HFSWriteVolume::openForMount(path, mountLifetime, expectedDescriptor)));
}

void FuseWriteSession::configureGuest(const std::string& path, bool noBrowse)
{
	m_guestPath = path;
	m_noBrowse = noBrowse;
	m_guestVolume = m_volume->volumeName();
}

void FuseWriteSession::onReady(std::function<void()> callback)
{
	m_ready = std::move(callback);
}

void FuseWriteSession::ready()
{
	if (m_ready)
		m_ready();
}

template<typename Operation>
auto FuseWriteSession::run(bool changes, Operation operation) -> decltype(operation())
{
	Guard lock(m_mutex);
	if (!m_volume)
		throw StorageError(EBADF, "Writable mount has closed");
	if (changes && m_readOnly)
		throw StorageError(EROFS, "Image is read-only after an I/O failure");
	try
	{
		return operation();
	}
	catch (const StorageError& error)
	{
		const bool backingFailed = !m_readOnly && m_volume->writeFailed();
		if (backingFailed || error.code().value() == EIO || error.code().value() == EROFS)
			m_readOnly = true;
		if (backingFailed && error.code().value() != EIO)
			throw StorageError(EIO, error.what());
		throw;
	}
}

void FuseWriteSession::changed()
{
	if (m_dirty)
		return;
	m_dirty = true;
	m_deadline = Clock::now() + std::chrono::seconds(5);
}

FuseWriteSession::Entry FuseWriteSession::lookup(Inode parent, const std::string& name)
{
	return run(false, [&] {
		if (name == "." || name == "..")
			return m_volume->stat(Ref::inode(name == "." ? parent : m_volume->parent(parent)));
		return m_volume->stat(Ref::child(parent, name));
	});
}

FuseWriteSession::Entry FuseWriteSession::getattr(Inode id)
{
	return run(false, [&] { return m_volume->stat(Ref::inode(id)); });
}

FuseWriteSession::Entry FuseWriteSession::setattr(Inode id, const HFSWriteVolume::Attributes& changes)
{
	return run(changes.fields, [&] {
		auto result = m_volume->setattr(Ref::inode(id), changes);
		if (changes.fields)
			changed();
		return result;
	});
}

std::string FuseWriteSession::readlink(Inode id)
{
	return run(false, [&] { return m_volume->readlink(Ref::inode(id)); });
}

FuseWriteSession::Entry FuseWriteSession::mknod(Inode parent, const std::string& name, mode_t mode, uid_t uid, gid_t gid)
{
	return run(true, [&] {
		if ((mode & S_IFMT) && !S_ISREG(mode))
			throw StorageError(EPERM, "Only regular files can be created with mknod");
		gid = inheritedGroup(m_volume->stat(Ref::inode(parent)), gid);
		auto entry = m_volume->create(Ref::child(parent, name), mode, uid, gid);
		changed();
		return entry;
	});
}

FuseWriteSession::Entry FuseWriteSession::mkdir(Inode parent, const std::string& name, mode_t mode, uid_t uid, gid_t gid)
{
	return run(true, [&] {
		const auto directory = m_volume->stat(Ref::inode(parent));
		mode |= directory.status.st_mode & S_ISGID;
		auto entry = m_volume->mkdir(Ref::child(parent, name), mode, uid, inheritedGroup(directory, gid));
		changed();
		return entry;
	});
}

void FuseWriteSession::unlink(Inode parent, const std::string& name)
{
	run(true, [&] { m_volume->unlink(Ref::child(parent, name)); changed(); });
}

void FuseWriteSession::rmdir(Inode parent, const std::string& name)
{
	run(true, [&] { m_volume->rmdir(Ref::child(parent, name)); changed(); });
}

FuseWriteSession::Entry FuseWriteSession::symlink(Inode parent, const std::string& name, const std::string& target,
	uid_t uid, gid_t gid)
{
	return run(true, [&] {
		gid = inheritedGroup(m_volume->stat(Ref::inode(parent)), gid);
		auto entry = m_volume->symlink(target, Ref::child(parent, name), uid, gid);
		changed();
		return entry;
	});
}

void FuseWriteSession::rename(Inode parent, const std::string& name, Inode destination, const std::string& newName)
{
	run(true, [&] { m_volume->rename(Ref::child(parent, name), Ref::child(destination, newName)); changed(); });
}

FuseWriteSession::Entry FuseWriteSession::link(Inode id, Inode parent, const std::string& name)
{
	return run(true, [&] {
		m_volume->link(Ref::inode(id), Ref::child(parent, name));
		changed();
		return m_volume->stat(Ref::inode(id));
	});
}

FuseWriteSession::Handle FuseWriteSession::newHandle()
{
	if (!m_nextHandle)
		throw StorageError(EMFILE, "File handle numbers exhausted");
	return m_nextHandle++;
}

FuseWriteSession::Handle FuseWriteSession::openFile(Inode id, const Entry& entry, int flags)
{
	if (S_ISDIR(entry.status.st_mode))
		throw StorageError(EISDIR, "Image entry is a directory");
	if (!S_ISREG(entry.status.st_mode))
		throw StorageError(EINVAL, "Image entry is not a regular file");
	const int mode = flags & O_ACCMODE;
	if (mode != O_RDONLY)
		m_volume->checkWrite(id, (flags & O_APPEND) && !(flags & O_TRUNC));
	if (mode == O_RDONLY && (flags & O_TRUNC))
		throw StorageError(EACCES, "Truncate requires write access");
	const auto handle = newHandle();
	m_files.emplace(handle, File{id, flags});
	try
	{
		m_volume->retain(id);
		try
		{
			if (flags & O_TRUNC)
			{
				HFSWriteVolume::Attributes changes;
				changes.fields = HFSWriteVolume::Attributes::Size;
				m_volume->setattr(Ref::inode(id), changes);
				changed();
			}
		}
		catch (...)
		{
			m_volume->release(id);
			throw;
		}
	}
	catch (...)
	{
		m_files.erase(handle);
		throw;
	}
	return handle;
}

FuseWriteSession::Handle FuseWriteSession::open(Inode id, int flags)
{
	return run((flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC), [&] {
		return openFile(id, m_volume->stat(Ref::inode(id)), flags);
	});
}

FuseWriteSession::Opened FuseWriteSession::create(Inode parent, const std::string& name, mode_t mode,
	uid_t uid, gid_t gid, int flags)
{
	return run(true, [&] {
		gid = inheritedGroup(m_volume->stat(Ref::inode(parent)), gid);
		auto entry = m_volume->create(Ref::child(parent, name), mode, uid, gid);
		changed();
		return Opened{entry, openFile(entry.status.st_ino, entry, flags & ~O_TRUNC)};
	});
}

FuseWriteSession::File FuseWriteSession::file(Inode id, Handle handle) const
{
	auto found = m_files.find(handle);
	if (found == m_files.end() || found->second.id != id)
		throw StorageError(EBADF, "Invalid file handle");
	return found->second;
}

size_t FuseWriteSession::read(Inode id, Handle handle, void* data, size_t count, off_t offset)
{
	return run(false, [&] {
		if ((file(id, handle).flags & O_ACCMODE) == O_WRONLY)
			throw StorageError(EBADF, "File is open for writing only");
		if (offset < 0 || count > MaximumIO)
			throw StorageError(EINVAL, "Invalid read range");
		return m_volume->read(Ref::inode(id), data, count, offset);
	});
}

size_t FuseWriteSession::write(Inode id, Handle handle, const void* data, size_t count, off_t offset, bool fromCache)
{
	return run(true, [&] {
		const int flags = file(id, handle).flags;
		if ((flags & O_ACCMODE) == O_RDONLY)
			throw StorageError(EBADF, "File is open for reading only");
		if (offset < 0 || count > MaximumIO)
			throw StorageError(EINVAL, "Invalid write range");
		const auto result = m_volume->write(Ref::inode(id), data, count, offset, false, (flags & O_APPEND) && !fromCache);
		if (result)
			changed();
		return result;
	});
}

void FuseWriteSession::release(Inode id, Handle handle)
{
	run(false, [&] {
		file(id, handle);
		const bool unlinked = m_volume->stat(Ref::inode(id)).status.st_nlink == 0;
		try
		{
			if (!m_readOnly)
				m_volume->release(id);
		}
		catch (...)
		{
			m_files.erase(handle);
			throw;
		}
		m_files.erase(handle);
		if (unlinked)
			changed();
	});
}

FuseWriteSession::Handle FuseWriteSession::opendir(Inode id)
{
	return run(false, [&] {
		const auto contents = m_volume->listDirectory(Ref::inode(id));
		auto items = std::make_shared<std::vector<DirEntry>>();
		items->reserve(contents.size() + 2);
		items->push_back({".", m_volume->stat(Ref::inode(id))});
		items->push_back({"..", m_volume->stat(Ref::inode(m_volume->parent(id)))});
		for (const auto& entry : contents)
			items->push_back({HFSWriteVolume::displayName(entry.first), entry.second});
		const auto handle = newHandle();
		m_directories.emplace(handle, Directory{id, items});
		return handle;
	});
}

const FuseWriteSession::Directory& FuseWriteSession::directory(Inode id, Handle handle) const
{
	auto found = m_directories.find(handle);
	if (found == m_directories.end() || found->second.id != id)
		throw StorageError(EBADF, "Invalid directory handle");
	return found->second;
}

std::shared_ptr<const std::vector<FuseWriteSession::DirEntry>> FuseWriteSession::readdir(Inode id, Handle handle)
{
	return run(false, [&] { return directory(id, handle).entries; });
}

void FuseWriteSession::releasedir(Inode id, Handle handle)
{
	run(false, [&] { directory(id, handle); m_directories.erase(handle); });
}

struct statvfs FuseWriteSession::statfs()
{
	return run(false, [&] {
		auto info = m_volume->statfs();
		if (m_readOnly)
			info.f_flag |= ST_RDONLY;
		return info;
	});
}

void FuseWriteSession::setxattr(Inode id, const std::string& name, const std::vector<uint8_t>& data, int flags)
{
	run(true, [&] {
		if (data.size() > XattrLimit)
			throw StorageError(E2BIG, "Linux extended attribute exceeds 64 KiB");
		// The requests carry Linux FUSE's xattr flags even in the guest helper.
		constexpr int createFlag = 1, replaceFlag = 2;
		if (flags && flags != createFlag && flags != replaceFlag)
			throw StorageError(EINVAL, "Invalid extended attribute flags");
		const auto attribute = attrName(name, EOPNOTSUPP);
		auto mode = flags == createFlag ? XattrMode::Create : flags == replaceFlag ? XattrMode::Replace : XattrMode::Set;
		if (!m_guestPath.empty() && (attribute == "org.darlinghq.disk-image-writable" ||
			attribute == "org.darlinghq.disk-image-path"))
			throw StorageError(EPERM, "The mount's identification attributes are read-only");
		if (attribute == BSDFlags)
		{
			uint32_t value;
			if (data.size() != sizeof(value))
				throw StorageError(EINVAL, "Invalid BSD flags");
			memcpy(&value, data.data(), sizeof(value));
			// Other flags, such as UF_HIDDEN, have no place in an HFS+ catalog record.
			m_volume->chflags(Ref::inode(id), value & HFSWriteVolume::SettableFlags);
			changed();
			return;
		}
		if (attribute == FinderInfo && mode != XattrMode::Set)
		{
			bool exists = true;
			try { m_volume->visibleFinderInfo(id); }
			catch (const StorageError& error)
			{
				if (error.code().value() != ENODATA)
					throw;
				exists = false;
			}
			if (mode == XattrMode::Create && exists)
				throw StorageError(EEXIST, "Finder information already exists");
			if (mode == XattrMode::Replace && !exists)
				throw StorageError(ENODATA, "No visible Finder information");
			mode = XattrMode::Set;
		}
		m_volume->setXattr(Ref::inode(id), attribute, data, mode);
		changed();
	});
}

std::vector<uint8_t> FuseWriteSession::getxattr(Inode id, const std::string& name)
{
	return run(false, [&] {
		if (!m_guestPath.empty())
		{
			if (name == "darling.volume.xattrs")
				return std::vector<uint8_t>{1};
			if (id == HFSWriteVolume::Root)
			{
				if (name == "darling.volume.kind")
					return std::vector<uint8_t>{'h', 'f', 's'};
				if (name == "darling.volume.name")
					return std::vector<uint8_t>(m_guestVolume.begin(), m_guestVolume.end());
				if (name == "darling.volume.nobrowse" && m_noBrowse)
					return std::vector<uint8_t>{1};
				if (name == "user.org.darlinghq.disk-image-path")
					return std::vector<uint8_t>(m_guestPath.begin(), m_guestPath.end());
				if (name == "user.org.darlinghq.disk-image-writable")
					return std::vector<uint8_t>{1};
			}
		}
		const auto attribute = attrName(name, ENODATA);
		if (attribute == BSDFlags)
		{
			const uint32_t value = m_volume->stat(Ref::inode(id)).bsdFlags;
			if (!value)
				throw StorageError(ENODATA, "No BSD flags");
			const auto* bytes = reinterpret_cast<const uint8_t*>(&value);
			return std::vector<uint8_t>(bytes, bytes + sizeof(value));
		}
		if (attribute == FinderInfo)
			return m_volume->visibleFinderInfo(id);
		if (attribute == ResourceFork)
		{
			const auto size = m_volume->resourceSize(id);
			if (!size || size > XattrLimit)
				throw StorageError(ENODATA, "No resource fork visible as a Linux extended attribute");
		}
		auto bytes = m_volume->getXattr(Ref::inode(id), attribute);
		if (bytes.size() > XattrLimit)
			throw StorageError(E2BIG, "Linux extended attribute exceeds 64 KiB");
		return bytes;
	});
}

std::vector<uint8_t> FuseWriteSession::listxattr(Inode id)
{
	return run(false, [&] {
		std::vector<uint8_t> names;
		// A program which copies all the attributes in the list would fail with one that Linux cannot return.
		for (const auto& attribute : m_volume->listXattr(Ref::inode(id), XattrLimit))
		{
			if (attribute == ResourceFork && !m_volume->resourceSize(id))
				continue;
			if (attribute == FinderInfo)
			{
				try { m_volume->visibleFinderInfo(id); }
				catch (const StorageError& error)
				{
					if (error.code().value() != ENODATA)
						throw;
					continue;
				}
			}
			if (attribute.size() + sizeof(UserPrefix) - 1 > 255)
				continue;
			names.insert(names.end(), UserPrefix, UserPrefix + sizeof(UserPrefix) - 1);
			names.insert(names.end(), attribute.begin(), attribute.end());
			names.push_back(0);
		}
		return names;
	});
}

void FuseWriteSession::removexattr(Inode id, const std::string& name)
{
	run(true, [&] {
		const auto attribute = attrName(name, EOPNOTSUPP);
		if (attribute == BSDFlags)
		{
			if (!m_volume->stat(Ref::inode(id)).bsdFlags)
				throw StorageError(ENODATA, "No BSD flags");
			m_volume->chflags(Ref::inode(id), 0);
			changed();
			return;
		}
		if (attribute == FinderInfo)
			m_volume->visibleFinderInfo(id);
		m_volume->removeXattr(Ref::inode(id), attribute);
		changed();
	});
}

void FuseWriteSession::flushLocked()
{
	if (m_readOnly)
		throw StorageError(EIO, "Image flush failed or the image is read-only after an I/O failure");
	if (m_dirty)
	{
		m_volume->flush();
		m_dirty = false;
	}
}

void FuseWriteSession::flush(Inode id, Handle handle)
{
	run(false, [&] {
		file(id, handle);
		if (m_readOnly)
			throw StorageError(EIO, "Image is read-only after an I/O failure");
	});
}

void FuseWriteSession::fsync(Inode id, Handle handle)
{
	run(false, [&] { file(id, handle); flushLocked(); });
}

void FuseWriteSession::fsyncdir(Inode id, Handle handle)
{
	run(false, [&] { directory(id, handle); flushLocked(); });
}

int FuseWriteSession::millisecondsToFlush()
{
	Guard lock(m_mutex);
	if (!m_dirty || m_readOnly)
		return -1;
	const auto remaining = m_deadline - Clock::now();
	if (remaining <= Clock::duration::zero())
		return 0;
	return 1 + std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count();
}

void FuseWriteSession::flushIfDue()
{
	run(false, [&] {
		if (!m_readOnly && m_dirty && Clock::now() >= m_deadline)
			flushLocked();
	});
}

void FuseWriteSession::finish()
{
	Guard lock(m_mutex);
	if (!m_volume)
		return;
	if (m_readOnly)
	{
		m_volume->abandon();
		m_volume.reset();
		m_files.clear();
		m_directories.clear();
		throw StorageError(EIO, "The image was closed after an I/O failure");
	}
	for (const auto& handle : m_files)
		m_volume->release(handle.second.id);
	m_files.clear();
	m_directories.clear();
	m_volume->close();
	m_volume.reset();
}
