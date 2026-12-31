// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "ImageCommands.h"
#include "DMGDisk.h"
#include "DiskImage.h"
#include "FileReader.h"
#include "HFSWriteVolume.h"
#include "SubReader.h"
#include <algorithm>
#include <cerrno>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <map>
#include <set>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace
{
constexpr uint64_t MiB = 1024 * 1024;
constexpr uint64_t MaxLength = std::numeric_limits<off_t>::max() - MiB;

[[noreturn]] void fail(const std::string& message)
{
	throw StorageError(errno, message);
}

void require(bool condition, const char* message, int code = EINVAL)
{
	if (!condition)
		throw StorageError(code, message);
}

uint64_t checkedAdd(uint64_t a, uint64_t b)
{
	require(a <= MaxLength && b <= MaxLength - a, "Image size exceeds the file limit", EFBIG);
	return a + b;
}

uint64_t sizeArgument(const std::string& argument, unsigned power, bool suffix)
{
	// hdiutil(1) uses binary size units and defaults -size to 512-byte sectors.
	require(!argument.empty(), "Missing image size");
	size_t end = 0;
	uint64_t number = 0;
	while (end < argument.size() && argument[end] >= '0' && argument[end] <= '9')
	{
		const auto digit = argument[end++] - '0';
		require(number <= (MaxLength - digit) / 10, "Image size exceeds the file limit", EFBIG);
		number = number * 10 + digit;
	}
	require(end && number, "Image size must be a positive number");
	if (end < argument.size())
	{
		const std::string units = "bkmgtpe";
		const auto position = units.find(char(std::tolower(static_cast<unsigned char>(argument[end]))));
		require(suffix && end + 1 == argument.size() && position != std::string::npos, "Invalid image size suffix");
		power = 10 * position;
	}
	require(number <= (MaxLength >> power), "Image size exceeds the file limit", EFBIG);
	const uint64_t size = number << power;
	return checkedAdd(size, 511) & ~uint64_t(511);
}

ImageFormat imageFormat(const std::string& text)
{
	if (text == "UDRW")
		return ImageFormat::UDRW;
	if (text == "UDRO")
		return ImageFormat::UDRO;
	if (text == "UDZO")
		return ImageFormat::UDZO;
	if (text == "UDSP")
		return ImageFormat::UDSP;
	if (text == "UDSB")
		return ImageFormat::UDSB;
	throw StorageError(EINVAL, "Unsupported image format " + text);
}

struct Descriptor
{
	const int fd;
	Descriptor(int descriptor, const std::string& message) : fd(descriptor) { if (fd < 0) fail(message); }
	~Descriptor() { close(fd); }
	Descriptor(const Descriptor&) = delete;
	Descriptor& operator=(const Descriptor&) = delete;
};

using Directory = std::unique_ptr<DIR, int(*)(DIR*)>;

Directory entries(int directory)
{
	const int fd = openat(directory, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0)
		fail("Open directory for enumeration");
	DIR* stream = fdopendir(fd);
	if (!stream)
	{
		const int code = errno;
		close(fd);
		throw StorageError(code, "Enumerate directory");
	}
	return Directory(stream, closedir);
}

bool dot(const char* name)
{
	return !strcmp(name, ".") || !strcmp(name, "..");
}

std::string realPath(const std::string& path)
{
	std::unique_ptr<char, decltype(&free)> name(realpath(path.c_str(), nullptr), free);
	if (!name)
		fail("Resolve " + path);
	return name.get();
}

void removeStaging(const std::string& path)
{
	struct stat info;
	if (lstat(path.c_str(), &info))
		return;
	if (!S_ISDIR(info.st_mode))
	{
		unlink(path.c_str());
		return;
	}
	Directory stream(opendir(path.c_str()), closedir);
	if (stream)
	{
		while (const dirent* child = readdir(stream.get()))
			if (!dot(child->d_name))
				removeStaging(path + "/" + child->d_name);
	}
	rmdir(path.c_str());
}

class Staging
{
public:
	explicit Staging(const std::string& target)
	{
		const auto slash = target.rfind('/');
		directory = realPath(slash == std::string::npos ? "." : slash == 0 ? "/" : target.substr(0, slash));
		destination = directory + "/" + (slash == std::string::npos ? target : target.substr(slash + 1));
		std::string pattern = directory + "/.hdiutil-XXXXXX";
		if (!mkdtemp(&pattern[0]))
			fail("Create image staging directory");
		privatePath = std::move(pattern);
	}
	~Staging() { removeStaging(privatePath); }
	std::string file(const char* name) const { return privatePath + "/" + name; }

	void checkTarget(bool overwrite, bool bundle);
	void publish(const std::string& path, bool overwrite, bool bundle);

	std::string privatePath;
private:
	std::string directory, destination;
};

void Staging::checkTarget(bool overwrite, bool bundle)
{
	struct stat info;
	if (lstat(destination.c_str(), &info))
	{
		if (errno != ENOENT)
			fail("Check output image");
		return;
	}
	require(overwrite, "Output image already exists", EEXIST);
	require(bundle ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode),
		"Existing output has a different file type", EEXIST);
	if (bundle)
	{
		Descriptor fd(open(destination.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC),
			"Open existing sparse bundle");
		openSparseBundle(fd.fd);
	}
}

void Staging::publish(const std::string& path, bool overwrite, bool bundle)
{
	checkTarget(overwrite, bundle);
	std::shared_ptr<void> lock;
	if (overwrite)
	{
		const int fd = open(destination.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
		if (fd >= 0)
		{
			Descriptor existing(fd, "Open existing image");
			lock = lockImageForMount(fd, bundle, true);
		}
		else if (errno != ENOENT)
			fail("Open existing image");
	}
	if (!bundle && !overwrite)
	{
		// POSIX link gives the no-overwrite check and publication in one operation.
		if (!link(path.c_str(), destination.c_str()))
			return;
		// Some file systems have no hard links. checkTarget() has found no output there.
		if (errno != EPERM && errno != ENOTSUP && errno != EOPNOTSUPP && errno != ENOSYS)
			fail("Publish image");
		checkTarget(false, false);
		if (rename(path.c_str(), destination.c_str()))
			fail("Publish image");
		return;
	}
	if (!bundle)
	{
		if (rename(path.c_str(), destination.c_str()))
			fail("Replace image");
		return;
	}

	const std::string previous = file("previous");
	bool saved = false;
	if (mkdir(destination.c_str(), 0700))
	{
		if (errno != EEXIST || !overwrite)
			fail("Publish sparse bundle");
		checkTarget(true, true);
		if (rename(destination.c_str(), previous.c_str()))
			fail("Stage previous sparse bundle");
		saved = true;
		if (mkdir(destination.c_str(), 0700))
		{
			const int code = errno;
			if (rename(previous.c_str(), destination.c_str()))
			{
				removeStaging(path);
				removeStaging(file("raw"));
				privatePath.clear(); // A failed restore must preserve the previous image.
			}
			throw StorageError(code, "Reserve sparse bundle destination");
		}
	}
	if (rename(path.c_str(), destination.c_str()))
	{
		const int code = errno;
		rmdir(destination.c_str());
		if (saved && rename(previous.c_str(), destination.c_str()))
		{
			removeStaging(path);
			removeStaging(file("raw"));
			privatePath.clear();
		}
		throw StorageError(code, "Publish sparse bundle");
	}
}

const char* extension(ImageFormat format)
{
	if (format == ImageFormat::UDSP)
		return ".sparseimage";
	if (format == ImageFormat::UDSB)
		return ".sparsebundle";
	return ".dmg";
}

std::string outputPath(const std::string& name, ImageFormat format)
{
	const std::string suffix = extension(format);
	require(!name.empty() && name.back() != '/', "Missing output image name");
	// hdiutil(1) supplies an extension for the selected format.
	// macOS 26.7.3 also appends it to a name with the suffix of a different format.
	if (name.size() >= suffix.size() && std::equal(suffix.rbegin(), suffix.rend(), name.rbegin(),
		[](unsigned char a, unsigned char b) { return a == std::tolower(b); }))
		return name;
	return name + suffix;
}

using Attributes = HFSWriteVolume::Attributes;
using Ref = HFSWriteVolume::Reference;
using Inode = HFSWriteVolume::CNID;
using Identity = std::pair<dev_t, ino_t>;
const char ResourceFork[] = "com.apple.ResourceFork";

Identity identity(const struct stat& info) { return {info.st_dev, info.st_ino}; }

ssize_t attrList(int fd, const std::string& path, char* names, size_t count)
{
#ifdef __APPLE__
	return fd >= 0 ? flistxattr(fd, names, count, 0) : listxattr(path.c_str(), names, count, XATTR_NOFOLLOW);
#else
	return fd >= 0 ? flistxattr(fd, names, count) : llistxattr(path.c_str(), names, count);
#endif
}

ssize_t attrData(int fd, const std::string& path, const char* name, void* bytes, size_t size, uint32_t offset = 0)
{
#ifdef __APPLE__
	return fd >= 0 ? fgetxattr(fd, name, bytes, size, offset, 0) :
		getxattr(path.c_str(), name, bytes, size, offset, XATTR_NOFOLLOW);
#else
	if (offset)
	{
		errno = EINVAL;
		return -1;
	}
	return fd >= 0 ? fgetxattr(fd, name, bytes, size) : lgetxattr(path.c_str(), name, bytes, size);
#endif
}

struct SourceXattr
{
	std::string host, native;
	uint64_t size;
};

std::vector<SourceXattr> sourceAttrs(int fd, const std::string& path)
{
	const auto length = attrList(fd, path, nullptr, 0);
	if (length < 0)
	{
		if (errno == ENOTSUP || errno == EOPNOTSUPP)
			return {};
		fail("List extended attributes in " + path);
	}
	require(length <= 1024 * 1024, "Source has too many extended attributes", E2BIG);
	std::vector<char> names(length);
	if (length && attrList(fd, path, names.data(), names.size()) != length)
		throw StorageError(EIO, "Source extended attributes changed during import");
	std::vector<SourceXattr> result;
	for (size_t at = 0; at < names.size();)
	{
		const auto end = std::find(names.begin() + at, names.end(), '\0');
		require(end != names.end() && end != names.begin() + at, "Invalid source extended attribute list", EIO);
		std::string host(names.begin() + at, end);
		std::string native = host;
#ifndef __APPLE__
		if (host.compare(0, 5, "user.") == 0)
			native.erase(0, 5);
#endif
		const auto size = attrData(fd, path, host.c_str(), nullptr, 0);
		if (size < 0)
			fail("Read extended attribute size in " + path);
		result.push_back({std::move(host), std::move(native), uint64_t(size)});
		at = end - names.begin() + 1;
	}
	return result;
}

class Import
{
public:
	Import(const std::string& source, const std::string& staging)
		: m_root(realPath(source)), m_source(open(m_root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC), "Open source folder")
	{
		struct stat ignored{};
		if (lstat(staging.c_str(), &ignored))
			fail("Stat image staging directory");
		m_skip = identity(ignored);
	}
	uint64_t estimate();
	std::string folderName() const
	{
		const auto name = m_root.substr(m_root.rfind('/') + 1);
		return name.empty() ? "untitled" : name;
	}
	void copyTo(HFSWriteVolume& volume);
private:
	void walk(int fd, const std::string& path, Inode folder, HFSWriteVolume* volume, unsigned depth);
	void metadata(HFSWriteVolume& volume, Inode id, const struct stat& info,
		int parent, const char* name);
	void attributes(int fd, const std::string& path, HFSWriteVolume* volume, Inode id);
	void copyData(int fd, HFSWriteVolume& volume, Inode id, uint64_t size);
	void addSpace(uint64_t bytes);

	std::string m_root;
	Descriptor m_source;
	Identity m_skip;
	std::map<Identity, Inode> m_links;
	uint64_t m_bytes = 0;
};

void Import::addSpace(uint64_t bytes)
{
	m_bytes = checkedAdd(m_bytes, checkedAdd(bytes, 4095) & ~uint64_t(4095));
}

void Import::attributes(int fd, const std::string& path, HFSWriteVolume* volume, Inode id)
{
	for (const auto& attribute : sourceAttrs(fd, path))
	{
		const bool fork = attribute.native == ResourceFork;
		require(attribute.size <= (fork ? UINT32_MAX : HFSWriteVolume::MaximumXattrSize),
			"Source extended attribute exceeds the HFS+ import limit", E2BIG);
		if (!volume)
		{
			addSpace(attribute.size);
			addSpace(4096);
			continue;
		}
		const auto ref = Ref::inode(id);
		if (fork && attribute.size > HFSWriteVolume::MaximumXattrSize)
		{
			// Darwin's getxattr offset is defined for the resource fork.
			std::vector<uint8_t> bytes(MiB);
			for (uint64_t at = 0; at < attribute.size;)
			{
				const size_t request = std::min<uint64_t>(attribute.size - at, bytes.size());
				const auto n = attrData(fd, path, attribute.host.c_str(), bytes.data(), request, at);
				if (n < 0)
					fail("Read source resource fork");
				require(n == ssize_t(request), "Short read of resource fork", EIO);
				volume->write(ref, bytes.data(), n, at, true);
				at += n;
			}
			continue;
		}
		std::vector<uint8_t> bytes(attribute.size);
		if (attrData(fd, path, attribute.host.c_str(), bytes.data(), bytes.size()) != ssize_t(bytes.size()))
			throw StorageError(EIO, "Source extended attribute changed during import");
		volume->setXattr(ref, attribute.native, bytes, HFSWriteVolume::XattrMode::Set);
	}
}

void Import::metadata(HFSWriteVolume& volume, Inode id, const struct stat& info, int parent, const char* name)
{
	Attributes changes;
	changes.fields = Attributes::Access | Attributes::Modification | Attributes::Owner | Attributes::Group;
	changes.uid = info.st_uid;
	changes.gid = info.st_gid;
	changes.times.access = info.st_atime;
	changes.times.modification = info.st_mtime;
#ifdef __APPLE__
	changes.fields |= Attributes::Creation;
	changes.times.creation = info.st_birthtime;
#elif defined(__linux__) && defined(STATX_BTIME)
	struct statx extra{};
	if (!statx(parent, name, AT_SYMLINK_NOFOLLOW, STATX_BTIME, &extra) && (extra.stx_mask & STATX_BTIME))
	{
		changes.fields |= Attributes::Creation;
		changes.times.creation = extra.stx_btime.tv_sec;
	}
#endif
	volume.setattr(Ref::inode(id), changes);
	changes.fields = Attributes::Mode;
	changes.mode = info.st_mode & 07777;
	volume.setattr(Ref::inode(id), changes);
}

void Import::copyData(int fd, HFSWriteVolume& volume, Inode id, uint64_t size)
{
	std::vector<uint8_t> bytes(std::min(size, MiB));
	for (uint64_t at = 0; at < size;)
	{
		const auto n = read(fd, bytes.data(), std::min<uint64_t>(size - at, bytes.size()));
		if (n < 0 && errno == EINTR)
			continue;
		if (n < 0)
			fail("Read source file");
		require(n > 0, "Source file became shorter during import", EIO);
		volume.write(Ref::inode(id), bytes.data(), n, at);
		at += n;
	}
}

void Import::walk(int fd, const std::string& path, Inode folder, HFSWriteVolume* volume, unsigned depth)
{
	require(depth < 256, "Source folder nesting exceeds the import limit", ENAMETOOLONG);
	auto stream = entries(fd);
	for (;;)
	{
		errno = 0;
		const dirent* child = readdir(stream.get());
		if (!child)
		{
			if (errno)
				fail("Enumerate " + path);
			break;
		}
		const std::string name = child->d_name;
		if (dot(name.c_str()))
			continue;
		const std::string source = path + "/" + name;
		struct stat info;
		if (fstatat(fd, name.c_str(), &info, AT_SYMLINK_NOFOLLOW))
			fail("Stat " + source);
		if (identity(info) == m_skip)
			continue;
		const auto ref = Ref::child(folder, name);
		if (!volume)
			addSpace(16384);
		if (S_ISDIR(info.st_mode))
		{
			Descriptor input(openat(fd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC),
				"Open " + source);
			struct stat opened;
			if (fstat(input.fd, &opened))
				fail("Stat " + source);
			require(identity(info) == identity(opened), "Source directory changed during import", ESTALE);
			const auto id = volume ? volume->mkdir(ref, 0755, info.st_uid, info.st_gid).status.st_ino : 0;
			walk(input.fd, source, id, volume, depth + 1);
			attributes(input.fd, source, volume, id);
			if (volume)
				metadata(*volume, id, info, fd, name.c_str());
			continue;
		}
		const bool symlink = S_ISLNK(info.st_mode);
		if (!symlink && !S_ISREG(info.st_mode))
			throw StorageError(ENOTSUP, "Unsupported source entry " + source);
		auto link = m_links.end();
		if (info.st_nlink > 1)
			link = m_links.find(identity(info));
		if (link != m_links.end())
		{
			if (volume)
				volume->link(Ref::inode(link->second), ref);
			continue;
		}
		Inode id = 0;
		if (symlink)
		{
			char target[4096];
			const auto n = readlinkat(fd, name.c_str(), target, sizeof(target));
			if (n < 0)
				fail("Read symbolic link " + source);
			require(n < ssize_t(sizeof(target)), "Source symbolic link is too long", ENAMETOOLONG);
			if (volume)
				id = volume->symlink(std::string(target, n), ref, info.st_uid, info.st_gid).status.st_ino;
			else
				addSpace(n);
			attributes(-1, source, volume, id);
		}
		else
		{
			Descriptor input(openat(fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC), "Open " + source);
			struct stat opened;
			if (fstat(input.fd, &opened))
				fail("Stat " + source);
			require(S_ISREG(opened.st_mode) && identity(info) == identity(opened) && opened.st_size >= 0,
				"Source entry changed during import", ESTALE);
			if (volume)
			{
				id = volume->create(ref, 0600, opened.st_uid, opened.st_gid).status.st_ino;
				copyData(input.fd, *volume, id, opened.st_size);
			}
			else
				addSpace(opened.st_size);
			attributes(input.fd, source, volume, id);
			info = opened;
		}
		if (info.st_nlink > 1)
			m_links.emplace(identity(info), id);
		if (volume)
			metadata(*volume, id, info, fd, name.c_str());
	}
}

uint64_t Import::estimate()
{
	walk(m_source.fd, m_root, HFSWriteVolume::Root, nullptr, 0);
	attributes(m_source.fd, m_root, nullptr, 0);
	m_links.clear();
	// Allow for catalog clumps, attributes, and the partition map.
	const auto reserve = checkedAdd(checkedAdd(m_bytes, m_bytes / 4), 16 * MiB);
	return checkedAdd(reserve, MiB - 1) & ~(MiB - 1);
}

void Import::copyTo(HFSWriteVolume& volume)
{
	struct stat info;
	if (fstat(m_source.fd, &info))
		fail("Stat source folder");
	walk(m_source.fd, m_root, HFSWriteVolume::Root, &volume, 0);
	attributes(m_source.fd, m_root, &volume, HFSWriteVolume::Root);
	metadata(volume, HFSWriteVolume::Root, info, AT_FDCWD, m_root.c_str());
}

std::string escaped(const std::string& text)
{
	std::string result;
	for (char ch : text)
	{
		if (ch == '&') result += "&amp;";
		else if (ch == '<') result += "&lt;";
		else if (ch == '>') result += "&gt;";
		else result += ch;
	}
	return result;
}
}

ImageCommand parseImageCommand(bool convert, int argc, const char* const* argv)
{
	ImageCommand command;
	command.convert = convert;
	std::string type, format;
	std::vector<std::string> paths;
	bool positional = false;
	for (int i = 0; i < argc; ++i)
	{
		const std::string flag = argv[i];
		if (!positional && flag == "--")
		{
			positional = true;
			continue;
		}
		if (positional || flag.empty() || flag[0] != '-')
		{
			paths.push_back(flag);
			continue;
		}
		auto value = [&]() -> std::string {
			if (++i == argc)
				throw StorageError(EINVAL, "Missing value for " + flag);
			return argv[i];
		};
		if (flag == "-ov") command.overwrite = true;
		else if (flag == "-quiet") command.quiet = true;
		else if (flag == "-verbose") command.verbose = true;
		else if (flag == "-plist") command.plist = true;
		else if (flag == "-format") format = value();
		else if (convert && flag == "-o") command.destination = value();
		else if (!convert && flag == "-attach") command.attach = true;
		else if (!convert && flag == "-volname") command.name = value();
		else if (!convert && (flag == "-srcfolder" || flag == "-srcdir")) command.source = value();
		else if (!convert && flag == "-type") type = value();
		else if (!convert && (flag == "-size" || flag == "-sectors" || flag == "-megabytes"))
		{
			require(!command.size, "Specify image size only once");
			command.size = sizeArgument(value(), flag == "-megabytes" ? 20 : 9, flag == "-size");
		}
		else if (!convert && flag == "-layout")
		{
			const auto layout = value();
			if (layout == "NONE") command.map = PartitionMap::None;
			else if (layout == "SPUD") command.map = PartitionMap::Apple;
			else if (layout == "GPTSPUD") command.map = PartitionMap::GPT;
			else throw StorageError(EINVAL, "Unsupported partition layout " + layout);
		}
		else if (!convert && flag == "-fs")
		{
			const auto fs = value();
			if (fs == "HFS+") command.caseSensitive = false;
			else if (fs == "Case-sensitive HFS+" || fs == "HFSX") command.caseSensitive = true;
			else throw StorageError(EINVAL, "Unsupported file system " + fs);
		}
		else
			throw StorageError(EINVAL, "Unsupported option " + flag);
	}
	require(paths.size() == 1, convert ? "Specify one source image" : "Specify one output image");
	if (convert)
	{
		require(!format.empty() && !command.destination.empty(), "Convert requires -format and -o");
		command.source = paths[0];
		command.format = imageFormat(format);
	}
	else
	{
		require(command.size || !command.source.empty(), "Create requires a size or -srcfolder");
		require(format.empty() || !command.source.empty(), "-format requires -srcfolder");
		if (type.empty() || type == "UDIF")
			command.format = !format.empty() ? imageFormat(format) :
				command.source.empty() ? ImageFormat::UDRW : ImageFormat::UDZO;
		else
		{
			require(format.empty(), "-format cannot be combined with a sparse image type");
			if (type == "SPARSE") command.format = ImageFormat::UDSP;
			else if (type == "SPARSEBUNDLE") command.format = ImageFormat::UDSB;
			else throw StorageError(EINVAL, "Unsupported image type " + type);
		}
		command.destination = paths[0];
	}
	command.destination = outputPath(command.destination, command.format);
	return command;
}

std::shared_ptr<Reader> openImagePayload(const std::string& path)
{
	if (access(path.c_str(), R_OK))
		fail("Open " + path);
	auto file = std::make_shared<FileReader>(path);
	const int fd = file->duplicateDescriptor();
	Descriptor descriptor(fd, "Duplicate input image descriptor");
	auto lock = lockImageForMount(fd, file->isDirectory());
	auto payload = file->isDirectory() ? openSparseBundle(fd) : openSparseImage(file);
	if (!payload)
		payload = file;
	if (DMGDisk::isDMG(payload))
		payload = DMGDisk(payload).readerForWholeImage();
	// Keep the shared lock for the entire conversion.
	struct Input
	{
		std::shared_ptr<Reader> reader;
		std::shared_ptr<void> lock;
	};
	auto owner = std::make_shared<Input>(Input{payload, std::move(lock)});
	return std::shared_ptr<Reader>(owner, payload.get());
}

void runImageCommand(const ImageCommand& command)
{
	require(!command.destination.empty(), "Missing output image name");
	require(command.convert ? !command.source.empty() : command.size || !command.source.empty(),
		command.convert ? "Missing source image" : "Create requires a size or -srcfolder");
	const bool bundle = command.format == ImageFormat::UDSB;
	const bool sparse = bundle || command.format == ImageFormat::UDSP;
	const auto storeType = bundle ? StoreFormat::SparseBundle : sparse ? StoreFormat::SparseImage : StoreFormat::Raw;
	Staging staging(command.destination);
	staging.checkTarget(command.overwrite, bundle);
	const std::string output = staging.file("image");

	if (command.convert)
	{
		auto input = openImagePayload(command.source);
		const auto size = input->length();
		require(size && size % 512 == 0, "Input has an invalid disk image length");
		auto target = WritableStore::create(output, storeType,
			sparse || command.format == ImageFormat::UDRW ? size : 0);
		if (sparse || command.format == ImageFormat::UDRW)
		{
			copyImageBytes(*input, *target);
			target->flush();
		}
		else
			writeUDIF(*input, *target, command.format);
		input.reset();
		target.reset();
		staging.publish(output, command.overwrite, bundle);
		return;
	}

	std::unique_ptr<Import> source;
	if (!command.source.empty())
		source.reset(new Import(command.source, staging.privatePath));
	const uint64_t size = command.size ? command.size : source->estimate();
	const bool separate = command.format == ImageFormat::UDRO || command.format == ImageFormat::UDZO;
	auto target = WritableStore::create(separate ? staging.file("raw") : output, storeType, size);
	const auto range = writePartitionMap(*target, command.map);
	HFSWriteVolume::Format format;
	// Like hdiutil on macOS 26.7.3: a volume made from a folder has the folder's name.
	format.name = !command.name.empty() ? command.name : source ? source->folderName() : "untitled";
	format.caseSensitive = command.caseSensitive;
	format.blockSize = range.length % 4096 ? 512 : 4096;
	format.rootOwner = getuid();
	format.rootGroup = getgid();
	HFSWriteVolume::format(target, range, format);
	if (source)
	{
		auto volume = HFSWriteVolume::open(target, range);
		source->copyTo(*volume);
		volume->close();
	}
	if (separate)
	{
		auto encoded = WritableStore::create(output, StoreFormat::Raw, 0);
		writeUDIF(*target, *encoded, command.format);
	}
	else
		target->flush();
	target.reset();
	staging.publish(output, command.overwrite, bundle);
}

std::string imageCommandResult(const ImageCommand& command)
{
	const auto path = command.destination[0] == '/' ? command.destination : realPath(command.destination);
	// macOS 26.7.3 prints an array of output paths in plist mode.
	if (command.plist)
		return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
			"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
			"<plist version=\"1.0\">\n<array>\n\t<string>" + escaped(path) + "</string>\n</array>\n</plist>\n";
	return command.quiet ? "" : "created: " + path + "\n";
}
