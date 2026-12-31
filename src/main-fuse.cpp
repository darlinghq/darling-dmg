#include "main-fuse.h"
#include <cstring>
#include <iostream>
#include <cstdio>
#include "be.h"
#include <errno.h>
#include <stdexcept>
#include <limits>
#include <functional>
#include <new>
#include <chrono>
#include "AppleDisk.h"
#include "GPTDisk.h"
#include "DMGDisk.h"
#include "FileReader.h"
#include "CachedReader.h"
#include "exceptions.h"
#include "DiskImage.h"
#include "fuse-nodes.h"
#if defined(__linux__) && !defined(DARLING)
#	include "FuseWriteMount.h"
#	include "HFSHighLevelVolume.h"
#	include "HFSWriteVolume.h"
#endif
#ifdef DARLING
#	include <darling-dmg/darling_dmg.h>
#	include "FloppyAttributes.h"
#	include "stat_xlate.h"
#endif

std::shared_ptr<ReadOnlyVolume> g_volume;
static std::shared_ptr<PartitionedDisk> g_disk; // null for an image without partitions

// The page cache has what programs read, and it shrinks when memory is short. The decompressed blocks below it only
// save work while more of the same run is read, so they do not have to stay.
static const std::chrono::seconds UNUSED_BLOCK_AGE(30);

// FUSE calls this when the file system runs, in the process that stays.
static void* startCacheExpiry(struct fuse_conn_info*)
{
	try
	{
		if (g_disk)
			g_disk->expireCache(UNUSED_BLOCK_AGE);
	}
	catch (const std::exception&)
	{
		// Without the thread, the blocks stay
	}
	return nullptr;
}

// The volume's name, given to Darling's kernel layer (see volumeAttribute).
static std::string g_volumeName;
// Its size and free space, for statfs.
static uint32_t g_blockSize;
static uint64_t g_totalBytes, g_freeBytes;
// The value of the "darling.volume.info" attribute, read by Darling's system call layer
static struct
{
	uint32_t files, folders;
	int64_t createTime;
} g_volumeInfo;
static bool g_hasVolumeInfo;
#ifdef DARLING
static int g_imageFd = -1;
static bool g_noBrowse = false;
static const char* g_backingImagePath = nullptr;
static std::shared_ptr<MOOFReader> g_floppy; // null for an image that does not hold a floppy's tracks
#endif

void showHelp(const char* argv0)
{
	std::cerr << "Usage: " << argv0 << " <file> <mount-point> [fuse args]\n\n";
	std::cerr << ".DMG files and raw disk images can be mounted.\n";
	std::cerr << argv0 << " mounts MFS, HFS, HFS+, HFSX, ISO 9660, and APFS (when enabled).\n";
#if defined(__linux__) && !defined(DARLING)
	std::cerr << "Use -o rw to request a writable HFS+/HFSX mount.\n";
#endif
}


void openDisk(const char* path)
{
	static DiskImage image;

#ifdef DARLING
	if (g_imageFd >= 0)
		openMountedDiskImage(path, image, g_imageFd);
	else
#endif
#if defined(__linux__) && !defined(DARLING)
		openMountedDiskImage(path, image);
#else
		openDiskImage(path, image);
#endif
	g_volume = image.openVolume();
	g_disk = image.partitions;
#ifdef DARLING
	g_floppy = image.floppy;
#endif
	g_volumeName = g_volume->volumeName();
	g_blockSize = g_volume->blockSize();
	g_volume->usage(g_totalBytes, g_freeBytes);
	g_hasVolumeInfo = g_volume->itemCounts(g_volumeInfo.files, g_volumeInfo.folders);
#ifdef __APPLE__
	if (g_hasVolumeInfo)
		g_volumeInfo.createTime = g_volume->stat("/").st_birthtime;
#endif
}

static int handle_exceptions_bsd(std::function<int()> func);

// Runs a FUSE operation; a negative result is an error number for the kernel
int handle_exceptions(std::function<int()> func)
{
	int result = handle_exceptions_bsd(func);
#ifdef DARLING
	if (result < 0)
		result = -bsd_errno_to_linux(-result);
#endif
	return result;
}

// The operation's result, with Darwin error numbers (this module's own headers' ones)
static int handle_exceptions_bsd(std::function<int()> func)
{
	try
	{
		return func();
	}
	// Programs ask for files and attributes that may not exist all the time, so these answers are not logged.
	catch (const file_not_found_error&)
	{
		return -ENOENT;
	}
	catch (const function_not_implemented_error& e)
	{
		std::cerr << "Error: " << e.what() << std::endl;
		// Not ENOSYS: the kernel would take that as "no such operation" and, after one refused open(), never open
		// a file of this mount again.
		return -ENOTSUP;
	}
	catch (const io_error& e)
	{
		std::cerr << "I/O error: " << e.what() << std::endl;
		return -EIO;
	}
	catch (const no_data_error&)
	{
		return -ENODATA;
	}
	catch (const attribute_not_found_error&)
	{
		return -ENODATA;
	}
	catch (const operation_not_permitted_error& e)
	{
		std::cerr << e.what() << std::endl;
		return -EPERM;
	}
	catch (const not_a_directory_error&)
	{
		return -ENOTDIR;
	}
	catch (const is_a_directory_error&)
	{
		return -EISDIR;
	}
	catch (const attribute_too_large_error&)
	{
		return -E2BIG;
	}
	catch (const std::bad_alloc&)
	{
		return -ENOMEM;
	}
	catch (const std::logic_error& e)
	{
		std::cerr << "Fatal error: " << e.what() << std::endl;
		abort();
	}
	catch (const std::exception& e)
	{
		std::cerr << "Unknown error: " << e.what() << std::endl;
		return -EIO;
	}
}

int hfs_getattr(const char* path, struct stat* stat)
{
	return handle_exceptions([&]() {
#ifndef DARLING
		*stat = g_volume->stat(path);
#else
		struct stat st = g_volume->stat(path);
		bsd_stat_to_linux_stat(&st, reinterpret_cast<linux_stat*>(stat));
#endif
		return 0;
	});
}

int hfs_readlink(const char* path, char* buf, size_t size)
{
	return handle_exceptions([&]() {

		std::shared_ptr<Reader> file;
		size_t rd;

		file = g_volume->openFile(path);
		rd = file->read(buf, size-1, 0);
		
		buf[rd] = '\0';
		return 0;
	});
}

int hfs_open(const char* path, struct fuse_file_info* info)
{
	return handle_exceptions([&]() {

		std::shared_ptr<Reader> file;
		std::shared_ptr<Reader>* fh;

		file = g_volume->openFile(path);
		fh = new std::shared_ptr<Reader>(file);

		info->fh = uint64_t(fh);
		return 0;
	});
}

int hfs_read(const char* path, char* buf, size_t bytes, off_t offset, struct fuse_file_info* info)
{
	return handle_exceptions([&]() {
		if (!info->fh)
			return -EIO;

		std::shared_ptr<Reader>& file = *(std::shared_ptr<Reader>*) info->fh;
		return file->read(buf, bytes, offset);
	});
}

int hfs_release(const char* path, struct fuse_file_info* info)
{
	// std::cout << "File cache zone: hit rate: " << g_volume->getFileZone()->hitRate() << ", size: " << g_volume->getFileZone()->size() << " blocks\n";

	return handle_exceptions([&]() {

		std::shared_ptr<Reader>* file = (std::shared_ptr<Reader>*) info->fh;
		delete file;
		info->fh = 0;
		
		return 0;
	});
}

int hfs_readdir(const char* path, void* buf, fuse_fill_dir_t filler, off_t offset, struct fuse_file_info* info)
{
	return handle_exceptions([&]() {
		std::map<std::string, struct stat> contents;

		// All the kernel takes from a listing: it asks for the attributes of the files it needs one by one
		contents = g_volume->listNames(path);

		for (auto it = contents.begin(); it != contents.end(); it++)
		{
#ifdef DARLING
			// A directory listing on macOS names no resource fork as a file of its own. The volume lists
			// "<file>#..namedfork#rsrc" next to each file that has one; the path still opens, it is only not listed.
			static const std::string forkSuffix = "#..namedfork#rsrc";
			const std::string& name = it->first;
			if (name.size() > forkSuffix.size()
					&& name.compare(name.size() - forkSuffix.size(), forkSuffix.size(), forkSuffix) == 0
					&& contents.count(name.substr(0, name.size() - forkSuffix.size())))
				continue;
#endif
#ifdef DARLING
			// The filler belongs to the host libfuse and reads Linux stat fields.
			struct linux_stat linuxEntry = {};
			bsd_stat_to_linux_stat(&it->second, &linuxEntry);
			const auto* entry = reinterpret_cast<const struct stat*>(&linuxEntry);
#else
			const auto* entry = &it->second;
#endif
			if (filler(buf, it->first.c_str(), entry, 0) != 0)
				return -ENOMEM;
		}

		return 0;
	});

}

// Darling's kernel layer asks the root of a FUSE volume for these two attributes to answer getattrlist(ATTR_VOL_NAME)
// and statfs().f_fstypename the way macOS does: "darling.volume.name" is the volume name (UTF-8, unterminated) and
// "darling.volume.kind" the file system kind. They are not listed; guests cannot see them, because guest xattrs are
// all "user." ones on the host. "darling.volume.xattrs" is there for every file of a volume whose extended attributes
// are all given here: Darling does not look for more of them in "._" files then.
static bool volumeAttribute(const char* path, const char* name, std::vector<uint8_t>& data)
{
	if (strcmp(name, "darling.volume.xattrs") == 0 && g_volume->xattrsAreComplete())
	{
		data = {1};
		return true;
	}
	if (strcmp(path, "/") != 0)
		return false;

#ifdef DARLING
	if (g_noBrowse && strcmp(name, "darling.volume.nobrowse") == 0)
	{
		data = {1};
		return true;
	}
	if (g_backingImagePath && strcmp(name, LINUX_XATTR_GUEST_PREFIX DARLING_DMG_IMAGE_PATH_XATTR) == 0)
	{
		data.assign(g_backingImagePath, g_backingImagePath + strlen(g_backingImagePath));
		return true;
	}
	// For the floppy drive of classic programs. Not listed either, so that a copy of the volume does not get them.
	if (g_floppy && strncmp(name, LINUX_XATTR_GUEST_PREFIX, strlen(LINUX_XATTR_GUEST_PREFIX)) == 0
			&& floppyAttribute(*g_floppy, name + strlen(LINUX_XATTR_GUEST_PREFIX), data))
		return true;
#endif

	if (g_hasVolumeInfo && strcmp(name, "darling.volume.info") == 0)
	{
		const uint8_t* info = reinterpret_cast<const uint8_t*>(&g_volumeInfo);
		data.assign(info, info + sizeof(g_volumeInfo));
		return true;
	}

	const char* value;
	if (strcmp(name, "darling.volume.name") == 0)
		value = g_volumeName.c_str();
	else if (strcmp(name, "darling.volume.kind") == 0)
		value = g_volume->filesystemKind();
	else
		return false;

	data.assign(value, value + strlen(value));
	return true;
}

// Linux has no BSD file flags, so Darling's kernel layer keeps those that chflags() sets in this attribute and asks for
// it at every stat(). No image contains it. The kernel does not cache extended attributes, and answering from the volume
// would mean reading the attribute list of every file that is looked at.
static const char BSD_FLAGS_XATTR[] = "user.darling.bsdflags";

#if defined(__linux__) && !defined(DARLING)
static bool findHostXattr(const char* path, const char* name, std::vector<uint8_t>& data)
{
	const auto* hfs = dynamic_cast<HFSHighLevelVolume*>(g_volume.get());
	if (strncmp(name, "user.", 5) != 0 || !hfs || hfs->lastMountedVersion() != HFSWriteVolume::WriterVersion)
		return g_volume->findXattr(path, name, data);
	try
	{
		if (g_volume->findXattr(path, name, data))
			return true;
	}
	catch (const attribute_not_found_error&) {}
	catch (const no_data_error&) {}
	return g_volume->findXattr(path, name + 5, data);
}
#endif

#if defined(__APPLE__) && !defined(DARLING)
int hfs_getxattr(const char* path, const char* name, char* value, size_t vlen, uint32_t position)
#else
int hfs_getxattr(const char* path, const char* name, char* value, size_t vlen)
#endif
{
#if defined(__APPLE__) && !defined(DARLING)
	if (position > 0) return -ENOTSUP; // it's not supported... yet. I think it doesn't happen anymore since osx use less ressource fork
#endif

	return handle_exceptions([&]() -> int {
		std::vector<uint8_t> data;

		if (strcmp(name, BSD_FLAGS_XATTR) == 0)
			return -ENODATA;
#ifdef DARLING
		if (strcmp(name, LINUX_XATTR_GUEST_PREFIX DARLING_DMG_IMAGE_WRITABLE_XATTR) == 0)
			return -ENODATA;
#endif

		if (!volumeAttribute(path, name, data))
		{
#ifdef DARLING
			// A guest's attribute "<name>" is "user.<name>" here; the volume has no others
			if (strncmp(name, LINUX_XATTR_GUEST_PREFIX, strlen(LINUX_XATTR_GUEST_PREFIX)) != 0)
				return -ENODATA;
			if (!g_volume->findXattr(path, name + strlen(LINUX_XATTR_GUEST_PREFIX), data))
				return -ENODATA;
#else
#if defined(__linux__)
			if (!findHostXattr(path, name, data))
#else
			if (!g_volume->findXattr(path, name, data))
#endif
				return -ENODATA;
#endif
		}

		if (value == nullptr)
			return data.size();

		if (vlen < data.size())
			return -ERANGE;

		if (!data.empty())
			memcpy(value, data.data(), data.size());
		return data.size();
	});
}

// The volume's size and free space in its own allocation blocks.
int hfs_statfs(const char* path, struct statvfs* st)
{
	if (g_blockSize == 0)
		return -EIO;
#ifdef DARLING
	linux_statvfs usage{};
#else
	struct statvfs usage{};
#endif
	usage.f_bsize = g_blockSize;
	usage.f_frsize = g_blockSize;
	usage.f_blocks = g_totalBytes / g_blockSize;
	usage.f_bfree = g_freeBytes / g_blockSize;
	usage.f_bavail = usage.f_bfree;
	usage.f_namemax = 255;
	if (g_hasVolumeInfo)
	{
		// QUIRK: an HFS or HFS+ volume reports 2^32 - 17 as f_files, and f_files - f_ffree is the number of its files and folders.
		// Not documented. Evidence: black-box observation on macOS 10.14.4 (tier 2), an HFS and an HFS+ disk image.
		// Test: tests/src/file_manager_volumes.c of darlinghq/darling.
		usage.f_files = 0xFFFFFFEF;
		usage.f_ffree = usage.f_files - g_volumeInfo.files - g_volumeInfo.folders;
		usage.f_favail = usage.f_ffree;
	}
	memcpy(st, &usage, sizeof(usage));
	return 0;
}

int hfs_listxattr(const char* path, char* buffer, size_t size)
{
	return handle_exceptions([&]() -> int {
		std::vector<std::string> attrs;
		std::vector<char> output;

		attrs = g_volume->listXattr(path);

		for (const std::string& str : attrs)
		{
#ifdef DARLING
			const char* prefix = LINUX_XATTR_GUEST_PREFIX;
			output.insert(output.end(), prefix, prefix + strlen(prefix));
#endif
			output.insert(output.end(), str.c_str(), str.c_str() + str.length() + 1);
		}

		if (buffer == nullptr)
			return output.size();

		if (size < output.size())
			return -ERANGE;

		if (!output.empty())
			memcpy(buffer, output.data(), output.size());
		return output.size();
	});
}

#if !defined(__APPLE__) || defined(DARLING)
#define LOW_LEVEL_FUSE
// The file system as the kernel sees it: requests name files by the numbers in g_nodes, and the functions above, which
// take paths, answer them. libfuse's path interface does the same, but it opens and releases each directory in two
// requests of their own, and each listing of it again in two or more. Here the answer to the first open is that there is
// nothing to open. The kernel then sends no such request any more and keeps the listings, as it does the attributes.
static FuseNodes g_nodes;
static void* (*g_start)(struct fuse_conn_info*) = startCacheExpiry;
static bool g_openDirectories = true;
static int g_uid = -1, g_gid = -1;

static constexpr double UNCHANGED = 86400; // seconds that an answer is valid: always, the volume is read-only

// libfuse is the host's, so these have its layouts
#ifdef DARLING
typedef linux_stat HostStat;
struct HostEntry
{
	fuse_ino_t ino;
	unsigned long generation;
	linux_stat attr;
	double attr_timeout, entry_timeout;
};
static int hostError(int error) { return bsd_errno_to_linux(error); }
#else
typedef struct stat HostStat;
typedef struct fuse_entry_param HostEntry;
static int hostError(int error) { return error; }
#endif

static int nodeAttributes(const std::string& path, HostStat& st)
{
	if (path.empty())
		return -hostError(ESTALE);
	const int result = hfs_getattr(path.c_str(), reinterpret_cast<struct stat*>(&st));
	if (g_uid >= 0)
		st.st_uid = g_uid;
	if (g_gid >= 0)
		st.st_gid = g_gid;
	return result;
}

static void nodeInit(void*, struct fuse_conn_info* conn)
{
	// Linux 5.1, protocol 7.29, takes ENOSYS for an answer to opendir
	g_openDirectories = conn->proto_major == 7 && conn->proto_minor < 29;
	g_start(conn);
}

// No exception may pass through libfuse, which is C. The functions above answer those of the volume; this is for what
// remains, such as no memory for a path. Nothing here throws after it has answered.
template <typename Handler>
static void guarded(fuse_req_t req, Handler handler)
{
	int error;
	try
	{
		handler();
		return;
	}
	catch (const std::bad_alloc&)
	{
		error = ENOMEM;
	}
	catch (...)
	{
		error = EIO;
	}
	fuse_reply_err(req, hostError(error));
}

static void nodeLookup(fuse_req_t req, fuse_ino_t parent, const char* name)
{
	guarded(req, [&] {
		HostEntry entry{};
		const int result = nodeAttributes(g_nodes.path(parent, name), entry.attr);
		entry.attr_timeout = entry.entry_timeout = UNCHANGED;
		if (result == -hostError(ENOENT))
			entry.attr = HostStat{}; // number 0: the kernel remembers that there is no such file
		else if (result < 0)
		{
			fuse_reply_err(req, -result);
			return;
		}
		else
		{
			const FuseNodes::Found node = g_nodes.lookup(parent, name);
			entry.ino = node.id;
			entry.generation = node.generation;
		}
		if (fuse_reply_entry(req, reinterpret_cast<struct fuse_entry_param*>(&entry)) != 0 && entry.ino != 0)
			g_nodes.forget(entry.ino, 1); // the kernel did not get it
	});
}

static void nodeForget(fuse_req_t req, fuse_ino_t node, unsigned long lookups)
{
	g_nodes.forget(node, lookups);
	fuse_reply_none(req);
}

static void nodeForgetMany(fuse_req_t req, size_t count, struct fuse_forget_data* forgets)
{
	for (size_t i = 0; i < count; i++)
		g_nodes.forget(forgets[i].ino, forgets[i].nlookup);
	fuse_reply_none(req);
}

static void nodeGetattr(fuse_req_t req, fuse_ino_t node, struct fuse_file_info*)
{
	guarded(req, [&] {
		HostStat st{};
		const int result = nodeAttributes(g_nodes.path(node), st);
		if (result < 0)
			fuse_reply_err(req, -result);
		else
			fuse_reply_attr(req, reinterpret_cast<struct stat*>(&st), UNCHANGED);
	});
}

static void nodeReadlink(fuse_req_t req, fuse_ino_t node)
{
	guarded(req, [&] {
		char target[4097];
		const int result = hfs_readlink(g_nodes.path(node).c_str(), target, sizeof(target));
		if (result < 0)
			fuse_reply_err(req, -result);
		else
			fuse_reply_readlink(req, target);
	});
}

static void nodeOpen(fuse_req_t req, fuse_ino_t node, struct fuse_file_info* info)
{
	guarded(req, [&] {
		const std::string path = g_nodes.path(node);
		const int result = hfs_open(path.c_str(), info);
		if (result < 0)
		{
			fuse_reply_err(req, -result);
			return;
		}
		info->keep_cache = 1;
		if (fuse_reply_open(req, info) != 0)
			hfs_release(path.c_str(), info);
	});
}

static void nodeRead(fuse_req_t req, fuse_ino_t, size_t size, off_t offset, struct fuse_file_info* info)
{
	guarded(req, [&] {
		static std::vector<char> buffer; // one thread answers all requests
		if (buffer.size() < size)
			buffer.resize(size);
		const int result = hfs_read(nullptr, buffer.data(), size, offset, info);
		if (result < 0)
			fuse_reply_err(req, -result);
		else
			fuse_reply_buf(req, buffer.data(), result);
	});
}

static void nodeRelease(fuse_req_t req, fuse_ino_t, struct fuse_file_info* info)
{
	fuse_reply_err(req, -hfs_release(nullptr, info));
}

static void nodeOpendir(fuse_req_t req, fuse_ino_t, struct fuse_file_info* info)
{
	if (g_openDirectories)
		fuse_reply_open(req, info);
	else
		fuse_reply_err(req, hostError(ENOSYS));
}

static void nodeReleasedir(fuse_req_t req, fuse_ino_t, struct fuse_file_info*)
{
	fuse_reply_err(req, 0);
}

static void nodeReaddir(fuse_req_t req, fuse_ino_t node, size_t size, off_t offset, struct fuse_file_info* info)
{
	guarded(req, [&] {
		typedef std::vector<std::pair<std::string, HostStat>> Listing;
		// What the last request had no room for. The order of a listing is always the same, so an offset is also valid when
		// another directory was read in between.
		static Listing listing;
		static fuse_ino_t listed = 0;

		if (listed != node || offset == 0)
		{
			listed = 0;
			listing.clear();
			const auto add = [](void* to, const char* name, const struct stat* st, off_t) -> int {
				static_cast<Listing*>(to)->emplace_back(name, *reinterpret_cast<const HostStat*>(st));
				return 0;
			};
			const std::string path = g_nodes.path(node);
			const int result = path.empty() ? -hostError(ESTALE) : hfs_readdir(path.c_str(), &listing, add, 0, info);
			if (result < 0)
			{
				fuse_reply_err(req, -result);
				return;
			}
			listed = node;
		}

		std::vector<char> buffer(size);
		size_t used = 0;
		for (uint64_t i = offset; i < listing.size(); i++)
		{
			const size_t length = fuse_add_direntry(req, buffer.data() + used, size - used, listing[i].first.c_str(),
				reinterpret_cast<const struct stat*>(&listing[i].second), i + 1);
			if (length > size - used)
				break;
			used += length;
		}
		fuse_reply_buf(req, buffer.data(), used);
	});
}

static void replyXattr(fuse_req_t req, int result, const std::vector<char>& value, size_t size)
{
	if (result < 0)
		fuse_reply_err(req, -result);
	else if (size == 0)
		fuse_reply_xattr(req, result);
	else
		fuse_reply_buf(req, value.data(), result);
}

static void nodeGetxattr(fuse_req_t req, fuse_ino_t node, const char* name, size_t size)
{
	guarded(req, [&] {
		std::vector<char> value(size);
		replyXattr(req, hfs_getxattr(g_nodes.path(node).c_str(), name, size ? value.data() : nullptr, size), value, size);
	});
}

static void nodeListxattr(fuse_req_t req, fuse_ino_t node, size_t size)
{
	guarded(req, [&] {
		std::vector<char> value(size);
		replyXattr(req, hfs_listxattr(g_nodes.path(node).c_str(), size ? value.data() : nullptr, size), value, size);
	});
}

static void nodeStatfs(fuse_req_t req, fuse_ino_t)
{
#ifdef DARLING
	linux_statvfs usage{};
#else
	struct statvfs usage{};
#endif
	const int result = hfs_statfs("/", reinterpret_cast<struct statvfs*>(&usage));
	if (result < 0)
		fuse_reply_err(req, -result);
	else
		fuse_reply_statfs(req, reinterpret_cast<struct statvfs*>(&usage));
}

static int runFileSystem(struct fuse_args* args)
{
	struct Owner
	{
		int uid, gid;
	} owner = {-1, -1};
	const struct fuse_opt options[] = {
		{"uid=%d", offsetof(Owner, uid), 0},
		{"gid=%d", offsetof(Owner, gid), 0},
		FUSE_OPT_END
	};
	char* mountPoint = nullptr;
	int foreground = 0, result = -1;
	if (fuse_opt_parse(args, &owner, options, nullptr) != 0 || fuse_parse_cmdline(args, &mountPoint, nullptr, &foreground) != 0 || !mountPoint)
		return 1;
	g_uid = owner.uid;
	g_gid = owner.gid;

	struct fuse_lowlevel_ops ops;
	memset(&ops, 0, sizeof(ops));
	ops.init = nodeInit;
	ops.lookup = nodeLookup;
	ops.forget = nodeForget;
	ops.forget_multi = nodeForgetMany;
	ops.getattr = nodeGetattr;
	ops.readlink = nodeReadlink;
	ops.open = nodeOpen;
	ops.read = nodeRead;
	ops.release = nodeRelease;
	ops.opendir = nodeOpendir;
	ops.readdir = nodeReaddir;
	ops.releasedir = nodeReleasedir;
	ops.getxattr = nodeGetxattr;
	ops.listxattr = nodeListxattr;
	ops.statfs = nodeStatfs;

	if (struct fuse_chan* channel = fuse_mount(mountPoint, args))
	{
		if (struct fuse_session* session = fuse_lowlevel_new(args, &ops, sizeof(ops), nullptr))
		{
			if (fuse_daemonize(foreground) == 0 && fuse_set_signal_handlers(session) == 0)
			{
				fuse_session_add_chan(session, channel);
				result = fuse_session_loop(session);
				fuse_remove_signal_handlers(session);
				fuse_session_remove_chan(channel);
			}
			fuse_session_destroy(session);
		}
		fuse_unmount(mountPoint, channel);
	}
	free(mountPoint);
	return result == 0 ? 0 : 1;
}
#endif

int main(int argc, const char** argv)
{
	try
	{
		struct fuse_args args = FUSE_ARGS_INIT(0, NULL);
	
		if (argc < 3)
		{
			showHelp(argv[0]);
			return 1;
		}
	
#if defined(__linux__) && !defined(DARLING)
		const auto options = writableMountOptions(argc, argv);
		bool refusedWrite = false;
		if (options.writable)
		{
			try { return mountWritableImage(argv[1], options); }
			catch (const StorageError& error)
			{
				const auto code = error.code().value();
				if (code != EROFS && code != EACCES && code != EPERM)
					throw;
				std::cerr << "Mounting read-only: " << error.what() << '\n';
				refusedWrite = true;
			}
		}
		openDisk(argv[1]);
		for (const auto& argument : options.arguments)
			if (fuse_opt_add_arg(&args, argument.c_str()) != 0)
				throw std::bad_alloc();
#else
		openDisk(argv[1]);

		for (int i = 0; i < argc; i++)
		{
			if (i == 1)
				;
			else
				fuse_opt_add_arg(&args, argv[i]);
		}
#endif
		fuse_opt_add_arg(&args, "-oro");
#ifndef LOW_LEVEL_FUSE
		// The volume is read-only and never changes while mounted, so what the kernel has learned about it stays valid,
		// also that a file does not exist. The kernel still drops what it has no memory for.
		fuse_opt_add_arg(&args, "-okernel_cache,entry_timeout=86400,negative_timeout=86400,attr_timeout=86400");
		// The volume's own file identifiers (APFS inode ids, HFS catalog node ids) become the inode numbers. Without
		// this the host kernel numbers the files in the order they are first looked up, so the same file has a
		// different inode in every mount and in the directory listing, and programs that remember files by
		// device-independent identity (dyld cache validation, backup and sync tools) never see a match.
		fuse_opt_add_arg(&args, "-ouse_ino");
		fuse_opt_add_arg(&args, "-s");
#endif

#ifndef BEFORE_MOUNT_EXTRA // the mount helper reports through its stderr, which must only carry errors
#if defined(__linux__) && !defined(DARLING)
		if (!refusedWrite)
#endif
			std::cerr << "Everything looks OK, disk mounted\n";
#endif

#ifdef BEFORE_MOUNT_EXTRA // Darling only
		BEFORE_MOUNT_EXTRA;
#endif

#ifdef LOW_LEVEL_FUSE
		return runFileSystem(&args);
#else
		struct fuse_operations ops;
		memset(&ops, 0, sizeof(ops));

		ops.init = startCacheExpiry;
		ops.getattr = hfs_getattr;
		ops.open = hfs_open;
		ops.read = hfs_read;
		ops.release = hfs_release;
		//ops.opendir = hfs_opendir;
		ops.readdir = hfs_readdir;
		ops.readlink = hfs_readlink;
		//ops.releasedir = hfs_releasedir;
		ops.getxattr = hfs_getxattr;
		ops.listxattr = hfs_listxattr;
		ops.statfs = hfs_statfs;

		return fuse_main(args.argc, args.argv, &ops, 0);
#endif
	}
#if defined(__linux__) && !defined(DARLING)
	catch (const StorageError& e)
	{
		std::cerr << "Error: " << e.what() << '\n';
		return 1;
	}
#endif
#ifdef REPORT_MOUNT_ERROR
	catch (const StorageError& error)
	{
		std::cerr << "Error: " << error.what() << '\n';
		REPORT_MOUNT_ERROR(error.code().value());
		return 1;
	}
#endif
	catch (const file_not_found_error& e)
	{
		// The image could not be opened, so nothing is known about its contents.
		std::cerr << "Error: " << e.what() << std::endl;
		return 1;
	}
	catch (const std::exception& e)
	{
		std::cerr << "Error: " << e.what() << std::endl;
		std::cerr << std::endl;

		std::cerr << "Possible reasons:\n"
			"1) The file is corrupt.\n"
			"2) The file is not really a DMG file, although it resembles one.\n"
			"3) There is a bug in darling-dmg.\n";

		return 1;
	}
}
