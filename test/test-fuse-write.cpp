// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "DiskImage.h"
#include "FileReader.h"
#include "FuseWriteMount.h"
#include "FuseWriteSession.h"
#include "HFSWriteCheck.h"
#include "TempPath.h"
#include "exceptions.h"
#include "hfsplus.h"
#include "be.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <random>
#include <openssl/sha.h>
#include <sys/file.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static int lockFailure = 0;

// Replaces the C library's in the image library as well.
extern "C" int flock(int fd, int operation) noexcept
{
	if (lockFailure && (operation & LOCK_EX))
	{
		errno = lockFailure;
		return -1;
	}
	return syscall(SYS_flock, fd, operation);
}

namespace
{
using Session = FuseWriteSession;
using Inode = Session::Inode;
using Ref = HFSWriteVolume::Reference;
using Changes = HFSWriteVolume::Attributes;
using Bytes = std::vector<uint8_t>;
constexpr Inode Root = HFSWriteVolume::Root;
constexpr uint64_t MiB = 1024 * 1024;
const char* checker;

void require(bool ok, const std::string& message)
{
	if (!ok)
		throw std::runtime_error(message);
}

template<typename Call>
void expect(int code, Call call)
{
	try { call(); }
	catch (const StorageError& error)
	{
		require(error.code().value() == code, "Expected errno " + std::to_string(code) + ": " + error.what());
		return;
	}
	throw std::runtime_error("Missing errno " + std::to_string(code));
}

class MemoryStore : public WritableStore
{
public:
	explicit MemoryStore(size_t length) : image(length) {}
	uint64_t length() override { return image.size(); }
	int32_t read(void* data, int32_t count, uint64_t offset) override
	{
		if (offset >= image.size())
			return 0;
		count = std::min<uint64_t>(count, image.size() - offset);
		if (count)
			memcpy(data, image.data() + offset, count);
		return count;
	}
	void write(const void* data, int32_t count, uint64_t offset) override
	{
		require(count >= 0 && offset <= image.size() && uint64_t(count) <= image.size() - offset,
			"model write exceeds image");
		if (count)
			memcpy(image.data() + offset, data, count);
	}
	void grow(uint64_t) override { throw std::runtime_error("model image cannot grow"); }
	void flush() override {}
	void save(WritableStore& destination)
	{
		for (size_t offset = 0; offset < image.size(); offset += 4096)
		{
			const auto begin = image.begin() + offset;
			if (std::any_of(begin, begin + 4096, [](uint8_t byte) { return byte != 0; }))
				destination.write(image.data() + offset, 4096, offset);
		}
	}
private:
	Bytes image;
};

struct Image
{
	std::string path = testTempPath("fuse-write-XXXXXX");
	bool bundle;

	Image(uint64_t size, StoreFormat type = StoreFormat::Raw, bool binary = false, bool formatImage = true) : bundle(type == StoreFormat::SparseBundle)
	{
		const int fd = mkstemp(&path[0]);
		require(fd >= 0, "cannot create test image name");
		close(fd);
		unlink(path.c_str());
		try
		{
			auto store = WritableStore::create(path, type, size);
			HFSWriteVolume::Format format;
			format.name = "FUSE write";
			format.caseSensitive = binary;
			format.rootOwner = getuid();
			format.rootGroup = getgid();
			if (formatImage)
			{
				// The requests under test perform the durable writes on the real backing file.
				auto prepared = std::make_shared<MemoryStore>(size);
				HFSWriteVolume::format(prepared, {0, size}, format);
				prepared->save(*store);
			}
		}
		catch (...)
		{
			remove();
			throw;
		}
	}

	~Image() { remove(); }

	void remove()
	{
		if (bundle)
		{
			// This fixture has two 8 MiB bands at most.
			for (const auto* name : {"bands/0", "bands/1", "Info.plist", "Info.bckup", "token"})
				unlink((path + "/" + name).c_str());
			rmdir((path + "/bands").c_str());
			rmdir(path.c_str());
		}
		else
			unlink(path.c_str());
	}
};

int waitChild(pid_t child)
{
	int status;
	pid_t result;
	do result = waitpid(child, &status, 0); while (result < 0 && errno == EINTR);
	require(result == child, "cannot wait for test child");
	return status;
}

void fsck(const std::string& path)
{
	if (!checker || !*checker)
		return;
	int fds[2];
	require(pipe(fds) == 0, "cannot pipe fsck output");
	const auto child = fork();
	require(child >= 0, "cannot fork fsck");
	if (!child)
	{
		close(fds[0]);
		dup2(fds[1], STDOUT_FILENO);
		dup2(fds[1], STDERR_FILENO);
		close(fds[1]);
		execl(checker, checker, "-n", "-f", "-d", path.c_str(), static_cast<char*>(nullptr));
		_exit(127);
	}
	close(fds[1]);
	std::string output;
	char buffer[4096];
	for (;;)
	{
		const auto n = read(fds[0], buffer, sizeof(buffer));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (output.size() < MiB)
			output.append(buffer, n);
	}
	close(fds[0]);
	const int status = waitChild(child);
	require(WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
		output.find("appears to be OK") != std::string::npos, "fsck failed: " + output);
}

void check(const Image& image)
{
	DiskImage disk;
	openDiskImage(image.path.c_str(), disk);
	checkHFSImage(*disk.file, 0, disk.file->length());
	fsck(image.path);
}

Bytes bytes(Session& session, Inode id, Session::Handle handle, size_t count)
{
	Bytes data(count);
	data.resize(session.read(id, handle, data.data(), data.size(), 0));
	return data;
}

void operations()
{
	Image image(8 * MiB);
	auto server = Session::openImage(image.path);
	auto& mount = *server;
	require(mount.getattr(Root).status.st_uid == getuid(), "formatted root owner");
	const Inode dir = mount.mkdir(Root, "Dir", 0750, 1000, 1001).status.st_ino;
	const auto directory = mount.opendir(dir);
	require(mount.lookup(dir, "..").status.st_ino == Root && mount.lookup(dir, ".").status.st_ino == dir,
		"dot lookup");
	const Inode old = mount.mknod(dir, "Old", S_IFREG | 0644, 1000, 1001).status.st_ino;
	const auto oldHandle = mount.open(old, O_RDWR);
	require(mount.write(old, oldHandle, "old", 3, 5) == 3 &&
		bytes(mount, old, oldHandle, 16) == Bytes({0, 0, 0, 0, 0, 'o', 'l', 'd'}), "hole zeroing");
	expect(ENOTEMPTY, [&] { mount.rmdir(Root, "dir"); });
	expect(EEXIST, [&] { mount.mknod(dir, "OLD", 0600, 1000, 1001); });
	expect(ENAMETOOLONG, [&] { mount.mknod(dir, std::string(256, 'x'), 0600, 1000, 1001); });
	expect(EPERM, [&] { mount.mknod(dir, "fifo", S_IFIFO | 0600, 1000, 1001); });
	expect(EFBIG, [&] { mount.write(old, oldHandle, "ab", 2, std::numeric_limits<off_t>::max()); });
	expect(EINVAL, [&] { mount.rename(Root, "dir", dir, "self"); });
	const auto made = mount.create(dir, "NaMe", 0600, 1000, 1001, O_RDWR);
	const Inode id = made.entry.status.st_ino;
	mount.write(id, made.handle, "new", 3, 0);
	mount.rename(dir, "name", dir, "nAmE");
	require(mount.lookup(dir, "NAME").status.st_ino == id, "case-only rename changed inode");
	const auto caseDirectory = mount.opendir(dir);
	const auto spellings = mount.readdir(dir, caseDirectory);
	require(std::any_of(spellings->begin(), spellings->end(), [](const Session::DirEntry& item) { return item.name == "nAmE"; }),
		"case-only request did not change the stored spelling");
	mount.releasedir(dir, caseDirectory);
	mount.rename(dir, "nAmE", dir, "oLD");
	require(mount.lookup(dir, "old").status.st_ino == id && mount.getattr(old).status.st_nlink == 0,
		"replacement changed the wrong inode");
	require(bytes(mount, old, oldHandle, 16).back() == 'd', "old open file lost its data");
	mount.write(old, oldHandle, "x", 1, 0);
	require(bytes(mount, old, oldHandle, 1)[0] == 'x', "rename replacement cannot write the old handle");
	mount.release(old, oldHandle);
	expect(ENOENT, [&] { mount.getattr(old); });
	const auto append = mount.open(id, O_RDWR | O_APPEND);
	mount.write(id, append, "!", 1, 0);
	mount.write(id, append, "N", 1, 0, true);
	require(bytes(mount, id, append, 16) == Bytes({'N', 'e', 'w', '!'}), "append and mmap offsets");
	mount.release(id, append);

	Changes attributes;
	attributes.fields = Changes::Mode | Changes::Owner | Changes::Group | Changes::Size |
		Changes::Access | Changes::Modification;
	attributes.mode = 0640;
	attributes.uid = 2020;
	attributes.gid = 3030;
	attributes.size = 2;
	attributes.times = {1060000000, 1060000001, 0};
	const auto status = mount.setattr(id, attributes).status;
	require((status.st_mode & 0777) == 0640 && status.st_uid == 2020 && status.st_gid == 3030 &&
		status.st_size == 2 && status.st_atime == 1060000000 && status.st_mtime == 1060000001, "setattr");
	require(mount.getattr(id).status.st_size == 2, "stale file size");
	const Inode sl = mount.symlink(dir, "symlink", "old", 1000, 1001).status.st_ino;
	require(mount.readlink(sl) == "old", "symlink target");
	mount.link(id, dir, "Hard");
	mount.link(id, dir, "Hard2");
	require(mount.lookup(dir, "Hard2").status.st_ino == id && mount.getattr(id).status.st_nlink == 3, "hard link CNID");
	mount.unlink(dir, "HARD");
	mount.unlink(dir, "hard2");
	mount.unlink(dir, "OLD");
	require(mount.getattr(id).status.st_nlink == 0 && bytes(mount, id, made.handle, 16) == Bytes({'N', 'e'}),
		"unlinked hard-linked file lost its data");
	expect(ENOENT, [&] { mount.lookup(dir, "old"); });
	mount.write(id, made.handle, "1", 1, 2);
	mount.flush(id, made.handle);
	mount.fsync(id, made.handle);
	mount.release(id, made.handle);
	expect(ENOENT, [&] { mount.getattr(id); });
	const auto fresh = mount.create(dir, "Cafe\xcc\x81:1", 0600, 1000, 1001, O_RDWR);
	const Inode survivor = fresh.entry.status.st_ino;
	mount.write(survivor, fresh.handle, "xy", 2, 0);
	const auto angstrom = mount.mknod(dir, "\xe2\x84\xab", 0600, 1000, 1001).status.st_ino;
	const auto ring = mount.mknod(dir, "\xc3\x85", 0600, 1000, 1001).status.st_ino;
	require(angstrom != ring, "TN1150 exempt name lost a distinct file");
	const auto newest = mount.opendir(dir);
	const auto names = mount.readdir(dir, newest);
	require(std::any_of(names->begin(), names->end(), [](const Session::DirEntry& item) { return item.name == "Caf\xc3\xa9:1"; }),
		"directory name is not NFC or lost colon mapping");
	require(mount.lookup(dir, "Caf\xc3\xa9:1").status.st_ino == survivor, "composed lookup");
	for (const auto& entry : *names)
		require(mount.lookup(dir, entry.name).status.st_ino == entry.entry.status.st_ino, "directory name cannot be looked up");
	require(mount.readdir(dir, directory)->size() == 2, "directory offsets lost their snapshot");
	mount.releasedir(dir, directory);
	mount.fsyncdir(dir, newest);
	mount.releasedir(dir, newest);

	mount.setxattr(survivor, "user.note", {1, 2}, XATTR_CREATE);
	expect(EEXIST, [&] { mount.setxattr(survivor, "user.note", {1}, XATTR_CREATE); });
	mount.setxattr(survivor, "user.note", {3}, XATTR_REPLACE);
	mount.setxattr(survivor, "user.com.apple.ResourceFork", {4, 5, 6}, 0);
	Bytes finder(32);
	finder[0] = 0xa5;
	mount.setxattr(survivor, "user.com.apple.FinderInfo", finder, 0);
	require(mount.getxattr(survivor, "user.note") == Bytes({3}) &&
		mount.getxattr(survivor, "user.com.apple.ResourceFork") == Bytes({4, 5, 6}) &&
		mount.getxattr(survivor, "user.com.apple.FinderInfo") == finder, "extended attribute mapping");
	const auto list = mount.listxattr(survivor);
	std::string listed(list.begin(), list.end());
	require(listed.find("user.note") != std::string::npos &&
		listed.find("user.com.apple.ResourceFork") != std::string::npos &&
		listed.find("user.com.apple.FinderInfo") != std::string::npos, "attribute list namespace");
	mount.removexattr(survivor, "user.note");
	expect(ENODATA, [&] { mount.getxattr(survivor, "user.note"); });
	expect(ENODATA, [&] { mount.getxattr(sl, "user.com.apple.FinderInfo"); });
	finder[9] = 1;
	mount.setxattr(sl, "user.com.apple.FinderInfo", finder, XATTR_CREATE);
	finder[0] = 0;
	require(mount.getxattr(sl, "user.com.apple.FinderInfo") == finder, "symlink Finder information exposed type");
	mount.removexattr(sl, "user.com.apple.FinderInfo");
	require(mount.readlink(sl) == "old", "Finder information damaged symlink");
	const auto usage = mount.statfs();
	require(usage.f_bsize == 4096 && usage.f_blocks == 2048 && usage.f_bfree < usage.f_blocks, "statfs");
	mount.release(survivor, fresh.handle);
	mount.link(survivor, dir, "saved-link");
	mount.mkdir(Root, "Empty", 0755, 1000, 1001);
	mount.rmdir(Root, "empty");
	mount.finish();
	check(image);
	DiskImage reopened;
	openDiskImage(image.path.c_str(), reopened);
	require(reopened.volume->stat("/Dir/saved-link").st_ino == survivor &&
		reopened.volume->stat("/Dir/saved-link").st_nlink == 2, "read-only reopen lost the hard link");

	auto volume = HFSWriteVolume::open(image.path);
	volume->setXattr(Ref::inode(survivor), "org.example.64k", Bytes(65536, 1));
	volume->setXattr(Ref::inode(survivor), "org.example.larger", Bytes(65537, 1));
	volume->chflags(Ref::inode(survivor), 2);
	volume->close();
	server = Session::openImage(image.path);
	const auto readable = server->listxattr(survivor);
	const std::string attributes64(readable.begin(), readable.end());
	require(attributes64.find("user.org.example.64k") != std::string::npos &&
		attributes64.find("larger") == std::string::npos, "the list has an attribute which Linux cannot return");
	require(server->getxattr(survivor, "user.org.example.64k").size() == 65536, "64 KiB attribute");
	expect(E2BIG, [&] { server->getxattr(survivor, "user.org.example.larger"); });
	expect(EPERM, [&] { server->open(survivor, O_WRONLY); });
	expect(EPERM, [&] { server->unlink(dir, "Caf\xc3\xa9:1"); });
	const auto temporary = server->create(Root, "fill", 0600, 1000, 1001, O_RDWR);
	Bytes large(MiB, 'x');
	expect(ENOSPC, [&] {
		for (uint32_t slot = 0; slot < 9; ++slot)
			server->write(temporary.entry.status.st_ino, temporary.handle, large.data(), large.size(), slot * MiB);
	});
	server->release(temporary.entry.status.st_ino, temporary.handle);
	server->unlink(Root, "fill");
	server->finish();
	check(image);
	std::cout << "All writable request operations, inode retention, case aliases and POSIX errors passed\n";
}

using ImageHash = std::array<unsigned char, SHA256_DIGEST_LENGTH>;

ImageHash hashImage(const std::string& path)
{
	FileReader file(path);
	Bytes data(file.length());
	require(file.read(data.data(), data.size(), 0) == ssize_t(data.size()), "read admission fixture for SHA-256");
	ImageHash digest;
	SHA256(data.data(), data.size(), digest.data());
	return digest;
}

void refused(const std::string& path, const std::string& reason)
{
	const auto before = hashImage(path);
	struct stat old{}, current{};
	require(stat(path.c_str(), &old) == 0, "stat image before refusal");
	if (getuid())
		require(chmod(path.c_str(), 0444) == 0, "protect refusal fixture from writable opens");
	bool denied = false;
	try { Session::openImage(path); }
	catch (const StorageError& failure)
	{
		require(failure.code().value() == EROFS && std::string(failure.what()).find(reason) != std::string::npos,
			std::string("wrong refusal reason: ") + failure.what());
		denied = true;
	}
	if (getuid())
		require(chmod(path.c_str(), old.st_mode & 0777) == 0, "restore refusal fixture permissions");
	require(denied && stat(path.c_str(), &current) == 0 &&
		old.st_mtim.tv_sec == current.st_mtim.tv_sec && old.st_mtim.tv_nsec == current.st_mtim.tv_nsec &&
		before == hashImage(path), "refusal changed image bytes or mtime");
	DiskImage reader;
	openMountedDiskImage(path.c_str(), reader);
	require(S_ISDIR(reader.volume->stat("/").st_mode), "refused volume is not readable");
}

void markCompressed(WritableStore& store, Inode id)
{
	// TN1150. Find this fixture's catalog record by its ID before changing its BSD flags.
	HFSPlusVolumeHeader header{};
	require(store.read(&header, sizeof(header), 1024) == sizeof(header), "read catalog fork");
	const auto extent = header.catalogFile.extents[0];
	const unsigned blockSize = be(header.blockSize);
	for (uint32_t block = 1; block < be(extent.blockCount); ++block)
	{
		const auto at = uint64_t(be(extent.startBlock) + block) * blockSize;
		Bytes node(blockSize);
		require(store.read(node.data(), node.size(), at) == ssize_t(node.size()), "read catalog node");
		BTNodeDescriptor descriptor{};
		memcpy(&descriptor, node.data(), sizeof(descriptor));
		if (int8_t(descriptor.kind) != -1)
			continue;
		for (unsigned i = 0; i < be(descriptor.numRecords); ++i)
		{
			uint16_t value;
			memcpy(&value, node.data() + node.size() - 2 * (i + 1), 2);
			const size_t key = be(value);
			require(key + 2 <= node.size(), "invalid test catalog key");
			memcpy(&value, node.data() + key, 2);
			const size_t record = key + 2 + be(value);
			HFSPlusCatalogFile file{};
			if (record + sizeof(file) > node.size())
				continue;
			memcpy(&file, node.data() + record, sizeof(file));
			if (be(file.recordType) == RecordType::kHFSPlusFileRecord && be(file.fileID) == id)
			{
				file.permissions.ownerFlags |= HFS_PERM_OFLAG_COMPRESSED;
				store.write(&file, sizeof(file), at + record);
				return;
			}
		}
	}
	throw std::runtime_error("cannot find the file to mark compressed");
}

void admission()
{
	const char* rw[] = {"dmg", "disk", "mount", "-o", "rw,allow_other", "-f"};
	const auto chosen = writableMountOptions(6, rw);
	require(chosen.writable && chosen.arguments == std::vector<std::string>({"dmg", "mount", "-oallow_other", "-f"}),
		"writable options");
	const char* ro[] = {"dmg", "disk", "mount", "-orw,ro"};
	require(!writableMountOptions(4, ro).writable && !writableMountOptions(3, ro).writable, "read-only default or override");
	for (const auto type : {StoreFormat::Raw, StoreFormat::SparseImage, StoreFormat::SparseBundle})
	{
		Image image(8 * MiB, type, type == StoreFormat::SparseImage);
		auto server = Session::openImage(image.path);
		server->mkdir(Root, "Directory", 0700, getuid(), getgid());
		server->mknod(Root, "A", 0600, getuid(), getgid());
		if (type == StoreFormat::SparseImage)
			server->mknod(Root, "a", 0600, getuid(), getgid());
		expect(EBUSY, [&] { Session::openImage(image.path); });
		std::string message;
		try { DiskImage disk; openMountedDiskImage(image.path.c_str(), disk); }
		catch (const StorageError& error)
		{
			require(error.code().value() == EBUSY, "reader failed with a different errno");
			message = error.what();
		}
		require(message.find("EBUSY") != std::string::npos, "reader lock error lacks EBUSY text");
		server->finish();
		{
			DiskImage disk, second;
			openMountedDiskImage(image.path.c_str(), disk);
			openMountedDiskImage(image.path.c_str(), second);
			expect(EBUSY, [&] { Session::openImage(image.path); });
		}
		server = Session::openImage(image.path);
		if (type == StoreFormat::SparseImage)
			require(server->lookup(Root, "A").status.st_ino != server->lookup(Root, "a").status.st_ino,
				"HFSX must distinguish case");
		server->finish();
		DiskImage decoded;
		openDiskImage(image.path.c_str(), decoded);
		auto payload = decoded.file;
		if (type == StoreFormat::SparseImage)
			payload = openSparseImage(decoded.file);
		else if (type == StoreFormat::SparseBundle)
		{
			const int fd = decoded.duplicateDescriptor();
			require(fd >= 0, "cannot duplicate test bundle descriptor");
			payload = openSparseBundle(fd);
			close(fd);
		}
		checkHFSImage(*payload, 0, payload->length());
		if (type == StoreFormat::Raw)
			fsck(image.path);
		else if (*checker)
		{
			Image raw(8 * MiB, StoreFormat::Raw, false, false);
			auto output = WritableStore::open(raw.path);
			Bytes buffer(MiB);
			for (uint64_t at = 0; at < 8 * MiB; at += buffer.size())
			{
				require(payload->read(buffer.data(), buffer.size(), at) == ssize_t(buffer.size()), "short image decode");
				for (size_t offset = 0; offset < buffer.size(); offset += 4096)
				{
					const auto begin = buffer.begin() + offset;
					if (std::any_of(begin, begin + 4096, [](uint8_t byte) { return byte != 0; }))
						output->write(buffer.data() + offset, 4096, at + offset);
				}
			}
			output.reset();
			fsck(raw.path);
		}
	}

	Image image(8 * MiB);
	// A file system without locks, or NFS, which refuses only this one, still allows a read-only mount.
	for (const int code : {ENOLCK, EBADF})
	{
		lockFailure = code;
		expect(EROFS, [&] { Session::openImage(image.path); });
		lockFailure = 0;
	}
	if (getuid() != 0)
	{
		require(chmod(image.path.c_str(), 0444) == 0, "cannot restrict backing image permissions");
		expect(EACCES, [&] { Session::openImage(image.path); });
		require(chmod(image.path.c_str(), 0600) == 0, "cannot restore backing image permissions");
	}
	auto raw = WritableStore::open(image.path);
	const auto marker = offsetof(HFSPlusVolumeHeader, lastMountedVersion);
	raw.reset();
	// TN1150 lists "8.10", "10.0" and "HFSJ" as markers of other systems' implementations, "fsck" as fsck_hfs's.
	for (const uint32_t writer : {0x46524e47, 0x382e3130, 0x31302e30, 0x4846534a, 0x6673636b})
	{
		raw = WritableStore::open(image.path);
		const uint32_t foreign = be(writer);
		raw->write(&foreign, sizeof(foreign), 1024 + marker);
		raw->write(&foreign, sizeof(foreign), raw->length() - 1024 + marker);
		raw.reset();
		refused(image.path, "foreign writer");
	}
	raw = WritableStore::open(image.path);
	const uint32_t own = be(HFSWriteVolume::WriterVersion);
	raw->write(&own, sizeof(own), 1024 + marker);
	raw->write(&own, sizeof(own), raw->length() - 1024 + marker);
	raw.reset();
	check(image);
	auto owned = Session::openImage(image.path);
	const auto compressed = owned->mknod(Root, "compressed", 0644, 1000, 1001).status.st_ino;
	owned->finish();
	raw = WritableStore::open(image.path);
	const auto flags = offsetof(HFSPlusVolumeHeader, attributes);
	uint32_t oldFlags;
	require(raw->read(&oldFlags, sizeof(oldFlags), 1024 + flags) == sizeof(oldFlags), "read header flags");
	for (unsigned bit : {8, 13, 15})
	{
		const uint32_t changed = be(bit == 8 ? be(oldFlags) & ~(1U << bit) : be(oldFlags) | (1U << bit));
		raw->write(&changed, sizeof(changed), 1024 + flags);
		raw.reset();
		refused(image.path, bit == 8 ? "not cleanly unmounted" : bit == 13 ? "Journaled" : "Locked");
		raw = WritableStore::open(image.path);
	}
	raw->write(&oldFlags, sizeof(oldFlags), 1024 + flags);
	markCompressed(*raw, compressed);
	raw.reset();
	refused(image.path, "Compressed HFS+ files");
	raw = WritableStore::open(image.path);
	const uint64_t end = raw->length();
	raw->grow(end + 512);
	raw->write("koly", 4, end);
	raw.reset();
	expect(EROFS, [&] { Session::openImage(image.path); });
	std::cout << "Raw, sparse image, bundle lock exclusion, HFSX and refusal cases passed\n";
}

class FaultStore : public WritableStore
{
public:
	explicit FaultStore(std::shared_ptr<WritableStore> backing) : disk(std::move(backing)) {}
	int32_t read(void* data, int32_t count, uint64_t at) override { return disk->read(data, count, at); }
	uint64_t length() override { return disk->length(); }
	void write(const void* data, int32_t count, uint64_t at) override
	{
		if (fail)
			throw StorageError(EIO, "Injected image write error");
		disk->write(data, count, at);
	}
	void grow(uint64_t size) override { disk->grow(size); }
	void flush() override { ++syncs; disk->flush(); }

	std::shared_ptr<WritableStore> disk;
	bool fail = false;
	unsigned syncs = 0;
};

void durability()
{
	Image image(8 * MiB);
	auto store = std::make_shared<FaultStore>(WritableStore::open(image.path));
	Session session(HFSWriteVolume::open(store, {0, store->length()}));
	const auto opened = session.create(Root, "old", 0600, 1000, 1001, O_RDWR);
	const Inode id = opened.entry.status.st_ino;
	const unsigned initial = store->syncs;
	session.write(id, opened.handle, "data", 4, 0);
	session.flush(id, opened.handle);
	require(store->syncs == initial && session.millisecondsToFlush() >= 0 &&
		session.millisecondsToFlush() <= 5000, "write or FUSE flush synchronized the volume");
	WritableMountSignals signals;
	const auto start = std::chrono::steady_clock::now();
	session.fsync(id, opened.handle);
	require(store->syncs > initial && session.millisecondsToFlush() == -1, "fsync did not publish");
	session.mknod(Root, "timer", 0600, 1000, 1001);
	require(session.millisecondsToFlush() >= 0, "timer was not rearmed");
	int timeoutPipe[2];
	require(pipe(timeoutPipe) == 0, "create timer channel");
	const pid_t timer = fork();
	require(timer >= 0, "fork timer notification");
	if (!timer)
	{
		close(timeoutPipe[0]);
		usleep(5200000);
		const char stop = 1;
		_exit(write(timeoutPipe[1], &stop, 1) == 1 ? 0 : 1);
	}
	close(timeoutPipe[1]);
	const unsigned beforeTimer = store->syncs;
	runWritableMountLoop(session, signals, timeoutPipe[0], [&] {
		require(store->syncs > beforeTimer, "timer failed to flush before channel requested shutdown");
		DiskImage disk;
		openDiskImage(image.path.c_str(), disk);
		require(S_ISREG(disk.volume->stat("/timer").st_mode), "timer flush did not publish the file");
		return false;
	});
	close(timeoutPipe[0]);
	require(waitChild(timer) == 0, "timer child failed");
	store.reset();
	check(image);

	Image failed(8 * MiB);
	store = std::make_shared<FaultStore>(WritableStore::open(failed.path));
	Session readonly(HFSWriteVolume::open(store, {0, store->length()}));
	const auto retained = readonly.create(Root, "saved", 0600, 1000, 1001, O_RDWR);
	const Inode saved = retained.entry.status.st_ino;
	readonly.write(saved, retained.handle, "good", 4, 0);
	readonly.fsync(saved, retained.handle);
	store->fail = true;
	expect(EIO, [&] { readonly.write(saved, retained.handle, "x", 1, 4); });
	expect(EROFS, [&] { readonly.mknod(Root, "later", 0600, 1000, 1001); });
	expect(EIO, [&] { readonly.flush(saved, retained.handle); });
	require(bytes(readonly, saved, retained.handle, 20) == Bytes({'g', 'o', 'o', 'd'}), "read failed after write error");
	readonly.release(saved, retained.handle);
	expect(EIO, [&] { readonly.finish(); });
	store.reset();
	expect(EROFS, [&] { Session::openImage(failed.path); });
	DiskImage preserved;
	openDiskImage(failed.path.c_str(), preserved);
	require(preserved.volume->stat("/saved").st_size == 4, "published file missing after I/O error");
	std::cout << "Periodic flush observed before 5.2-second channel shutdown, explicit fsync and EIO/EROFS passed ("
		<< std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << " s)\n";
}

void termination()
{
	for (int signal : {SIGTERM, SIGINT, SIGHUP})
	{
		Image image(8 * MiB);
		int ready[2];
		require(pipe(ready) == 0, "create ready channel");
		const pid_t child = fork();
		require(child >= 0, "fork writable server");
		if (!child)
		{
			close(ready[0]);
			try
			{
				WritableMountSignals signals;
				auto mount = Session::openImage(image.path);
				const auto file = mount->create(Root, "stop", 0600, 1000, 1001, O_RDWR);
				const auto id = file.entry.status.st_ino;
				mount->write(id, file.handle, "signal", 6, 0);
				const auto open = mount->create(Root, "deleted", 0600, 1000, 1001, O_RDWR);
				mount->write(open.entry.status.st_ino, open.handle, "gone", 4, 0);
				mount->unlink(Root, "deleted");
				const char prepared = 1;
				if (write(ready[1], &prepared, 1) != 1)
					_exit(2);
				close(ready[1]);
				runWritableMountLoop(*mount, signals, -1, [] { return true; });
				_exit(0);
			}
			catch (const std::exception& error)
			{
				std::cerr << error.what() << '\n';
				_exit(1);
			}
		}
		close(ready[1]);
		char prepared = 0;
		const auto count = read(ready[0], &prepared, 1);
		close(ready[0]);
		if (count == 1)
			require(kill(child, signal) == 0, "signal mount server");
		const int status = waitChild(child);
		require(count == 1 && prepared && WIFEXITED(status) && WEXITSTATUS(status) == 0, "server did not stop cleanly");
		auto mounted = Session::openImage(image.path);
		require(mounted->lookup(Root, "stop").status.st_size == 6, "signal lost data");
		expect(ENOENT, [&] { mounted->lookup(Root, "deleted"); });
		mounted->finish();
		check(image);
	}
	std::cout << "SIGTERM, SIGINT and SIGHUP published clean images with open handles reclaimed\n";
}

struct ModelFile
{
	Inode id = 0;
	mode_t mode = 0600;
	Bytes data, attribute;
	bool xattr = false;
	time_t mtime = -1;
};

std::string directoryName(unsigned index) { return "d" + std::to_string(index); }
std::string fileName(unsigned index) { return "f" + std::to_string(index); }

void model(uint32_t seed)
{
	std::mt19937 random(seed);
	auto store = std::make_shared<MemoryStore>(8 * MiB);
	const VolumeRange range{0, store->length()};
	HFSWriteVolume::format(store, range, {});
	auto reopen = [&] {
		return std::unique_ptr<Session>(new Session(HFSWriteVolume::open(store, range)));
	};
	auto session = reopen();
	std::array<Inode, 4> dirs;
	std::array<std::map<unsigned, ModelFile>, 4> contents;
	for (unsigned i = 0; i < dirs.size(); ++i)
		dirs[i] = session->mkdir(Root, directoryName(i), 0755, 1000, 1001).status.st_ino;
	for (unsigned step = 0; step < 2000; ++step)
	{
		const unsigned d = random() % dirs.size();
		const unsigned slot = random() % 80;
		auto& files = contents[d];
		const auto id = dirs[d];
		const auto name = fileName(slot);
		auto item = files.find(slot);
		const unsigned op = random() % 12;
		if (item == files.end())
		{
			if (op >= 10)
				expect(ENOENT, [&] { session->lookup(id, name); });
			else
			{
				auto file = session->create(id, name, 0600, 1000, 1001, O_RDWR);
				const auto fileID = file.entry.status.st_ino;
				auto& record = files[slot];
				record.id = fileID;
				if (op % 2 == 0)
				{
					record.data.assign(random() % 100 + 1, random() % 256);
					session->write(fileID, file.handle, record.data.data(), record.data.size(), 0);
				}
				session->release(fileID, file.handle);
			}
		}
		else
		{
			auto& record = item->second;
			const Inode file = record.id;
			require(session->lookup(id, "F" + std::to_string(slot)).status.st_ino == file, "stale case lookup");
			switch (op)
			{
				case 0:
					session->unlink(id, name);
					files.erase(item);
					break;
				case 1:
				{
					const unsigned to = random() % dirs.size();
					const unsigned number = random() % 80;
					session->rename(id, name, dirs[to], fileName(number));
					if (to != d || number != slot)
					{
						contents[to][number] = std::move(record);
						files.erase(item);
					}
					require(session->lookup(dirs[to], fileName(number)).status.st_ino == file, "rename changed CNID");
					break;
				}
				case 2:
				case 3:
				{
					const size_t offset = random() % 6000;
					const Bytes data(random() % 300 + 1, random() % 256);
					const auto handle = session->open(file, O_RDWR);
					session->write(file, handle, data.data(), data.size(), offset);
					session->release(file, handle);
					record.data.resize(std::max(record.data.size(), offset + data.size()));
					std::copy(data.begin(), data.end(), record.data.begin() + offset);
					record.mtime = -1;
					break;
				}
				case 4:
				{
					Changes attributes;
					attributes.fields = Changes::Size;
					attributes.size = random() % 7001;
					session->setattr(file, attributes);
					record.data.resize(attributes.size);
					record.mtime = -1;
					break;
				}
				case 5:
					record.attribute.assign(random() % 50, random() % 256);
					session->setxattr(file, "user.model", record.attribute, 0);
					record.xattr = true;
					break;
				case 6:
					if (record.xattr)
					{
						session->removexattr(file, "user.model");
						record.xattr = false;
					}
					break;
				case 7:
				{
					Changes attributes;
					attributes.fields = Changes::Mode | Changes::Modification;
					attributes.mode = record.mode = 0600 | (random() % 64);
					attributes.times.modification = record.mtime = 1100000000 + step;
					session->setattr(file, attributes);
					break;
				}
				case 8:
				{
					const auto handle = session->open(file, O_RDONLY);
					require(bytes(*session, file, handle, record.data.size() + 1) == record.data, "model read mismatch");
					session->release(file, handle);
					break;
				}
				case 9:
					session->rename(id, name, id, "F" + std::to_string(slot));
					break;
				case 10:
					if (record.xattr)
						require(session->getxattr(file, "user.model") == record.attribute, "model attribute mismatch");
					else
						expect(ENODATA, [&] { session->getxattr(file, "user.model"); });
					break;
				case 11:
					require(session->getattr(file).status.st_size == off_t(record.data.size()), "model size mismatch");
					break;
			}
		}
		if (random() % 117 == 0)
		{
			const auto directory = session->opendir(id);
			session->fsyncdir(id, directory);
			session->releasedir(id, directory);
		}
		if (random() % 347 == 0)
		{
			session->finish();
			session = reopen();
		}
	}
	session->finish();
	Image image(8 * MiB, StoreFormat::Raw, false, false);
	auto raw = WritableStore::open(image.path);
	store->save(*raw);
	raw.reset();
	DiskImage reopened;
	openDiskImage(image.path.c_str(), reopened);
	for (unsigned d = 0; d < dirs.size(); ++d)
	{
		const auto directory = "/" + directoryName(d);
		const auto entries = reopened.volume->listDirectory(directory);
		require(entries.size() == contents[d].size(), "model directory count after reopen");
		for (const auto& pair : contents[d])
		{
			const auto name = fileName(pair.first);
			const auto& record = pair.second;
			const auto path = directory + "/" + name;
			const auto status = reopened.volume->stat(path);
			require(status.st_ino == record.id && status.st_size == off_t(record.data.size()) &&
				(status.st_mode & 0777) == record.mode && status.st_uid == 1000 && status.st_gid == 1001 &&
				(record.mtime == -1 || status.st_mtime == record.mtime), "model metadata after reopen " + path);
			const auto fork = reopened.volume->openFile(path);
			Bytes actual(record.data.size());
			if (!actual.empty())
				require(fork->read(actual.data(), actual.size(), 0) == ssize_t(actual.size()), "model file short read");
			require(actual == record.data, "model data after reopen");
			Bytes attr;
			bool found = true;
			try { attr = reopened.volume->getXattr(path, "model"); }
			catch (const attribute_not_found_error&) { found = false; }
			require(found == record.xattr && (!record.xattr || attr == record.attribute), "model attribute after reopen");
		}
	}
	checkHFSImage(*reopened.file, 0, reopened.file->length());
	fsck(image.path);
}

void bsdFlags()
{
	Image image(8 * MiB);
	auto server = Session::openImage(image.path);
	auto& mount = *server;
	const Inode file = mount.mknod(Root, "File", S_IFREG | 0644, 1000, 1001).status.st_ino;
	const std::string name = "user.darling.bsdflags";
	const auto set = [&](uint32_t flags) {
		const auto* data = reinterpret_cast<const uint8_t*>(&flags);
		mount.setxattr(file, name, Bytes(data, data + sizeof(flags)), 0);
	};
	const auto get = [&] {
		const auto data = mount.getxattr(file, name);
		uint32_t flags;
		require(data.size() == sizeof(flags), "size of the BSD flags");
		memcpy(&flags, data.data(), sizeof(flags));
		return flags;
	};
	expect(ENODATA, [&] { get(); });
	// UF_IMMUTABLE and SF_ARCHIVED are kept, UF_COMPRESSED and UF_HIDDEN are not.
	set(0x00010002 | 0x20 | 0x8000);
	require(get() == 0x00010002 && mount.listxattr(file).empty(), "BSD flags of an entry");
	expect(EINVAL, [&] { mount.setxattr(file, name, {1}, 0); });
	server->finish();
	{
		DiskImage disk;
		openDiskImage(image.path.c_str(), disk);
		try { disk.volume->getXattr("/File", "darling.bsdflags"); throw std::runtime_error("flags became an attribute"); }
		catch (const attribute_not_found_error&) {}
	}
	check(image);
	server = Session::openImage(image.path);
	const auto again = server->lookup(Root, "File").status.st_ino;
	require(again == file && server->getxattr(file, name).size() == 4, "BSD flags after reopen");
	server->removexattr(file, name);
	expect(ENODATA, [&] { server->getxattr(file, name); });
	expect(ENODATA, [&] { server->removexattr(file, name); });
	server->finish();
	check(image);
	std::cout << "BSD flags are in the catalog record\n";
}
}

int main(int argc, char** argv)
{
	try
	{
		require(argc == 3, "usage: FuseWriteTest operations|admission|durability|termination|model checker-path-or-empty");
		checker = argv[2];
		const std::string choice = argv[1];
		if (choice == "operations")
		{
			operations();
			bsdFlags();
		}
		else if (choice == "admission")
			admission();
		else if (choice == "durability")
			durability();
		else if (choice == "termination")
			termination();
		else if (choice == "model")
		{
			for (uint32_t seed = 0x2260; seed < 0x226a; ++seed)
			{
				try { model(seed); }
				catch (const std::exception& error)
				{
					throw std::runtime_error("seed " + std::to_string(seed) + ": " + error.what());
				}
			}
			std::cout << "10 seeds x 2000 operations, writable reopens and independent read-only comparisons";
			if (*checker)
				std::cout << ", 10 fsck images OK";
			std::cout << '\n';
		}
		else
			throw std::runtime_error("unknown test");
	}
	catch (const std::exception& error)
	{
		std::cerr << error.what() << '\n';
		return 1;
	}
	return 0;
}
