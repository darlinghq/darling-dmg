#include "main-fuse.h"
#include <cstring>
#include <iostream>
#include <cstdio>
#include "be.h"
#include <errno.h>
#include <stdexcept>
#include <limits>
#include <functional>
#include <chrono>
#include "AppleDisk.h"
#include "GPTDisk.h"
#include "DMGDisk.h"
#include "FileReader.h"
#include "CachedReader.h"
#include "exceptions.h"
#include "DiskImage.h"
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
#ifdef DARLING
static int g_imageFd = -1;
static bool g_noBrowse = false;
static const char* g_backingImagePath = nullptr;
static std::shared_ptr<MOOFReader> g_floppy; // null for an image that does not hold a floppy's tracks
#endif

int main(int argc, const char** argv)
{
	try
	{
		struct fuse_operations ops;
		struct fuse_args args = FUSE_ARGS_INIT(0, NULL);
	
		if (argc < 3)
		{
			showHelp(argv[0]);
			return 1;
		}
	
		openDisk(argv[1]);
	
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
	
		for (int i = 0; i < argc; i++)
		{
			if (i == 1)
				;
			else
				fuse_opt_add_arg(&args, argv[i]);
		}
		fuse_opt_add_arg(&args, "-oro");
		// The volume is read-only and never changes while mounted, so what the kernel has learned about it stays valid,
		// also that a file does not exist. The kernel still drops what it has no memory for.
		fuse_opt_add_arg(&args, "-okernel_cache,entry_timeout=86400,negative_timeout=86400,attr_timeout=86400");
		// The volume's own file identifiers (APFS inode ids, HFS catalog node ids) become the inode numbers. Without
		// this the host kernel numbers the files in the order they are first looked up, so the same file has a
		// different inode in every mount and in the directory listing, and programs that remember files by
		// device-independent identity (dyld cache validation, backup and sync tools) never see a match.
		fuse_opt_add_arg(&args, "-ouse_ino");
		fuse_opt_add_arg(&args, "-s");
	
#ifndef BEFORE_MOUNT_EXTRA // the mount helper reports through its stderr, which must only carry errors
		std::cerr << "Everything looks OK, disk mounted\n";
#endif

#ifdef BEFORE_MOUNT_EXTRA // Darling only
		BEFORE_MOUNT_EXTRA;
#endif

		return fuse_main(args.argc, args.argv, &ops, 0);
	}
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

void showHelp(const char* argv0)
{
	std::cerr << "Usage: " << argv0 << " <file> <mount-point> [fuse args]\n\n";
	std::cerr << ".DMG files and raw disk images can be mounted.\n";
	std::cerr << argv0 << " mounts MFS, HFS, HFS+, HFSX, ISO 9660, and APFS (when enabled).\n";
}


void openDisk(const char* path)
{
	static DiskImage image;

#ifdef DARLING
	if (g_imageFd >= 0)
		openDiskImage(g_imageFd, path, image);
	else
#endif
		openDiskImage(path, image);
	g_volume = image.openVolume();
	g_disk = image.partitions;
#ifdef DARLING
	g_floppy = image.floppy;
#endif
	g_volumeName = g_volume->volumeName();
	g_blockSize = g_volume->blockSize();
	g_volume->usage(g_totalBytes, g_freeBytes);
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

		if (!volumeAttribute(path, name, data))
		{
#ifdef DARLING
			// A guest's attribute "<name>" is "user.<name>" here; the volume has no others
			if (strncmp(name, LINUX_XATTR_GUEST_PREFIX, strlen(LINUX_XATTR_GUEST_PREFIX)) != 0)
				return -ENODATA;
			if (!g_volume->findXattr(path, name + strlen(LINUX_XATTR_GUEST_PREFIX), data))
				return -ENODATA;
#else
			if (!g_volume->findXattr(path, name, data))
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
