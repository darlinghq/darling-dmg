// libdarling-dmg: see include/darling-dmg/darling_dmg.h.
#include <darling-dmg/darling_dmg.h>

#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <spawn.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <strings.h>
#include <vector>

#include "DiskImage.h"
#include "DMGDisk.h"
#include "LicenseAgreement.h"
#include "HFSWriteVolume.h"
#include "MountPointName.h"
#include "exceptions.h"

extern "C" char** environ;

static thread_local std::string g_openError;

// Runs the FUSE file system for one attached image; see main-mount.cpp for its arguments and readiness report.
static const char kMountHelper[] = "/usr/libexec/darling-dmg-mount";

struct darling_dmg_image
{
	std::string path;
	std::string volumeName;
	std::string filesystemKind;
	std::string partitionScheme;
	DiskImage image;
	std::vector<LicenseAgreement> agreements;
	std::vector<darling_dmg_license> licenses; // views of agreements for the C API
	std::string attachMessages;                // what the mount helper said when the last attach failed
};

static void loadLicenses(darling_dmg_image* image)
{
	DMGDisk* dmg = dynamic_cast<DMGDisk*>(image->image.partitions.get());
	if (dmg == nullptr)
		return;

	image->agreements = loadLicenseAgreements([dmg](const std::string& type, int id, std::vector<uint8_t>& data) {
		return dmg->resource(type, id, data);
	});

	for (const LicenseAgreement& agreement : image->agreements)
	{
		darling_dmg_license license = {};
		license.language = agreement.language.c_str();
		license.is_default = agreement.isDefault;
		license.is_rtf = agreement.isRTF;
		license.text = agreement.text.c_str();
		if (agreement.hasStrings)
		{
			license.language_name = agreement.languageName.c_str();
			license.agree = agreement.agree.c_str();
			license.disagree = agreement.disagree.c_str();
			license.print = agreement.print.c_str();
			license.save = agreement.save.c_str();
			license.message = agreement.message.c_str();
		}
		image->licenses.push_back(license);
	}
}

static int readImage(int fd, const char* path, darling_dmg_image** out)
{
	g_openError.clear();
	struct stat st;
	if (fstat(fd, &st) != 0)
		return errno;
	// A sparse bundle is a folder with a property list and a token file.
	const bool bundle = S_ISDIR(st.st_mode) && faccessat(fd, "Info.plist", F_OK, 0) == 0 && faccessat(fd, "token", F_OK, 0) == 0;
	if (!S_ISREG(st.st_mode) && !S_ISBLK(st.st_mode) && !bundle)
		return EFTYPE;

	auto image = std::make_unique<darling_dmg_image>();
	image->path = path;
	try
	{
		openDiskImage(fd, path, image->image);
		image->volumeName = image->image.volumeName();
		image->filesystemKind = image->image.openVolume()->filesystemKind();
		image->partitionScheme = partitionScheme(image->image);
		loadLicenses(image.get());
	}
	catch (const io_error& error)
	{
		g_openError = error.what();
		return EIO;
	}
	catch (const std::exception& error)
	{
		g_openError = error.what();
		return EFTYPE;
	}

	*out = image.release();
	return 0;
}

int darling_dmg_open(const char* path, darling_dmg_image** out)
{
	g_openError.clear();
	if (out == nullptr)
		return EINVAL;
	*out = nullptr;
	if (path == nullptr)
		return EINVAL;

	char absolute[PATH_MAX];
	if (realpath(path, absolute) == nullptr)
		return errno;

	int fd = open(absolute, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return errno;
	int error = readImage(fd, absolute, out);
	close(fd);
	return error;
}

int darling_dmg_open_fd(int fd, darling_dmg_image** out)
{
	g_openError.clear();
	if (out == nullptr)
		return EINVAL;
	*out = nullptr;
	char path[PATH_MAX];
	if (fcntl(fd, F_GETPATH, path) != 0)
		return errno;
	return readImage(fd, path, out);
}

const char* darling_dmg_open_error_message(void)
{
	return g_openError.empty() ? nullptr : g_openError.c_str();
}

int darling_dmg_copy_attachment_info(darling_dmg_image* image, int* fd, struct darling_dmg_attachment_info* info)
{
	if (image == nullptr || fd == nullptr || info == nullptr)
		return EINVAL;

	*fd = -1;
	auto volume = image->image.openVolume();
	uint64_t totalBytes, freeBytes;
	try
	{
		volume->usage(totalBytes, freeBytes);
	}
	catch (const std::exception&)
	{
		return EIO;
	}

	int descriptor = image->image.duplicateDescriptor();
	if (descriptor < 0)
		return errno;
	*info = {volume->filesystemKind(), image->volumeName.c_str(), totalBytes, volume->blockSize()};
	*fd = descriptor;
	return 0;
}

size_t darling_dmg_license_count(darling_dmg_image* image)
{
	return image->licenses.size();
}

const struct darling_dmg_license* darling_dmg_license_at(darling_dmg_image* image, size_t index)
{
	return index < image->licenses.size() ? &image->licenses[index] : nullptr;
}

// A BCP 47 tag with '_' read as '-', and its language subtag alone.
static std::string normalizedTag(const char* tag)
{
	std::string result = tag;
	for (char& c : result)
	{
		if (c == '_')
			c = '-';
	}
	return result;
}

static std::string languageSubtag(const std::string& tag)
{
	return tag.substr(0, tag.find('-'));
}

const struct darling_dmg_license* darling_dmg_license_for_languages(darling_dmg_image* image,
	const char* const* preferred, size_t count)
{
	for (size_t i = 0; preferred != nullptr && i < count; i++)
	{
		if (preferred[i] == nullptr)
			continue;
		std::string wanted = normalizedTag(preferred[i]);

		for (const darling_dmg_license& license : image->licenses)
		{
			if (strcasecmp(license.language, wanted.c_str()) == 0)
				return &license;
		}
		for (const darling_dmg_license& license : image->licenses)
		{
			if (strcasecmp(languageSubtag(license.language).c_str(), languageSubtag(wanted).c_str()) == 0)
				return &license;
		}
	}

	for (const darling_dmg_license& license : image->licenses)
	{
		if (license.is_default)
			return &license;
	}
	return nullptr;
}

void darling_dmg_close(darling_dmg_image* image)
{
	delete image;
}

const char* darling_dmg_attach_messages(darling_dmg_image* image)
{
	return image->attachMessages.empty() ? nullptr : image->attachMessages.c_str();
}

const char* darling_dmg_volume_name(darling_dmg_image* image)
{
	return image->volumeName.c_str();
}

const char* darling_dmg_filesystem_kind(darling_dmg_image* image)
{
	return image->filesystemKind.c_str();
}

const char* darling_dmg_partition_scheme(darling_dmg_image* image)
{
	return image->partitionScheme.c_str();
}

static bool isMountPoint(const char* path)
{
	struct statfs sfs;
	return statfs(path, &sfs) == 0 && strcmp(sfs.f_mntonname, path) == 0;
}

// The mount point of the volume darling-dmg mounted from the file at path (a real path), or "". A disk image's volume
// is mounted from its file, and names its macOS kind ("hfs") through the kernel layer instead of "fuse.<subtype>",
// the test diskarbitrationd uses too.
static std::string attachedMountPoint(const std::string& path)
{
	int count = getfsstat(nullptr, 0, MNT_NOWAIT);
	if (count <= 0)
		return std::string();
	std::vector<struct statfs> volumes(count + 8);
	count = getfsstat(volumes.data(), volumes.size() * sizeof(struct statfs), MNT_NOWAIT);
	for (int i = 0; i < count; i++)
	{
		const struct statfs& volume = volumes[i];
		if (strncmp(volume.f_fstypename, "fuse", 4) == 0)
			continue;
		if (path == volume.f_mntfromname)
			return volume.f_mntonname;
		if (strncmp(volume.f_mntfromname, "/dev/disk", 9) == 0)
		{
			char backing[PATH_MAX];
			const ssize_t size = getxattr(volume.f_mntonname, DARLING_DMG_IMAGE_PATH_XATTR,
				backing, sizeof(backing), 0, 0);
			if (size >= 0 && path.size() == static_cast<size_t>(size) && path.compare(0, size, backing, size) == 0)
				return volume.f_mntonname;
		}
	}
	return std::string();
}

int darling_dmg_attached_mount_point(darling_dmg_image* image, char* mount_point, size_t mount_point_size)
{
	if (image == nullptr || mount_point == nullptr)
		return EINVAL;
	std::string attached = attachedMountPoint(image->path);
	if (attached.empty())
		return ENOENT;
	if (attached.size() + 1 > mount_point_size)
		return ENAMETOOLONG;
	strcpy(mount_point, attached.c_str());
	return 0;
}

// Starts the helper and waits until it reports that the volume is mounted, or why it is not. The helper's stderr
// is the report pipe: whatever it (FUSE, fusermount) says before the final "<errno>" line is returned in messages.
static int runMountHelper(const darling_dmg_image& image, const std::string& mountPoint,
	const struct darling_dmg_mount_options* mountOptions, std::string& messages)
{
	int ready[2];
	if (pipe(ready) != 0)
		return errno;
	// Neither end may leak into processes other threads of the caller start; the helper gets its own copy as stderr.
	fcntl(ready[0], F_SETFD, FD_CLOEXEC);
	fcntl(ready[1], F_SETFD, FD_CLOEXEC);

	// The helper inherits the same open image that was inspected by the caller.
	int descriptor = image.image.duplicateDescriptor(4);
	if (descriptor < 0)
	{
		int error = errno;
		close(ready[0]);
		close(ready[1]);
		return error;
	}
	const std::string flags = std::to_string(mountOptions ? mountOptions->flags : 0);
	const std::string uid = std::to_string(mountOptions ? mountOptions->uid : UINT32_MAX);
	const std::string gid = std::to_string(mountOptions ? mountOptions->gid : UINT32_MAX);
	const char* source = mountOptions ? mountOptions->source_name : nullptr;
	const char* argv[] = { kMountHelper, image.path.c_str(), mountPoint.c_str(), "2", "3",
		flags.c_str(), uid.c_str(), gid.c_str(), source, nullptr };

	// The helper must not hold on to the caller's standard streams: a caller reading our output through a pipe
	// would otherwise wait for as long as the volume stays mounted.
	posix_spawn_file_actions_t actions;
	posix_spawn_file_actions_init(&actions);
	posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
	posix_spawn_file_actions_adddup2(&actions, ready[1], 2);
	posix_spawn_file_actions_adddup2(&actions, descriptor, 3);

	pid_t pid;
	int err = posix_spawn(&pid, kMountHelper, &actions, nullptr, const_cast<char* const*>(argv), environ);
	posix_spawn_file_actions_destroy(&actions);
	close(descriptor);
	close(ready[1]);
	if (err != 0)
	{
		close(ready[0]);
		return err;
	}

	// The helper hands the file system over to a detached child of its own and exits, so this does not wait
	// for the volume to be unmounted.
	int status;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;

	// The child stops writing to the pipe once it has reported, so this reads until it is done.
	std::string report;
	char buffer[512];
	for (;;)
	{
		ssize_t got = read(ready[0], buffer, sizeof(buffer));
		if (got > 0)
			report.append(buffer, got);
		else if (got == 0 || errno != EINTR)
			break;
	}
	close(ready[0]);

	while (!report.empty() && report.back() == '\n')
		report.pop_back();
	size_t lastLine = report.rfind('\n');
	std::string statusLine = report.substr(lastLine == std::string::npos ? 0 : lastLine + 1);
	std::string before = lastLine == std::string::npos ? std::string() : report.substr(0, lastLine);

	if (statusLine.empty() || statusLine.find_first_not_of("0123456789") != std::string::npos)
	{
		messages = report; // the helper died without saying how it ended
		return EIO;
	}
	int result = atoi(statusLine.c_str());
	messages = before;
	return result;
}

// Keeps other attaches from choosing a mount point name in the same directory until this one's volume is mounted
// (see makeMountPoint). Advisory; without it (lock unavailable) attaching still works.
class MountRootLock
{
public:
	explicit MountRootLock(const std::string& mountRoot)
	{
		m_fd = open(mountRoot.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
		if (m_fd >= 0)
		{
			while (flock(m_fd, LOCK_EX) != 0 && errno == EINTR)
				;
		}
	}
	~MountRootLock()
	{
		if (m_fd >= 0)
			close(m_fd);
	}
private:
	int m_fd;
};

int darling_dmg_attach(darling_dmg_image* image, const struct darling_dmg_attach_options* options,
	char* mount_point, size_t mount_point_size)
{
	return darling_dmg_attach_with_mount_options(image, options, nullptr, mount_point, mount_point_size);
}

int darling_dmg_attach_with_mount_options(darling_dmg_image* image, const struct darling_dmg_attach_options* options,
	const struct darling_dmg_mount_options* mount_options, char* mount_point, size_t mount_point_size)
{
	if (image == nullptr || mount_point == nullptr)
		return EINVAL;

	image->attachMessages.clear();
	// As hdiutil attach does on macOS, an image that is attached already is not mounted again.
	int attached = darling_dmg_attached_mount_point(image, mount_point, mount_point_size);
	if (!attached)
		return 0;
	if (attached != ENOENT)
		return attached;

	std::unique_ptr<MountRootLock> lock;
	std::string mountPoint;
	bool created;
	if (options != nullptr && options->mount_point != nullptr)
	{
		mountPoint = options->mount_point;
		created = mkdir(mountPoint.c_str(), 0777) == 0;
		if (!created)
		{
			if (errno != EEXIST)
				return errno;
			struct stat st;
			if (stat(mountPoint.c_str(), &st) != 0)
				return errno;
			if (!S_ISDIR(st.st_mode))
				return ENOTDIR;
			if (isMountPoint(mountPoint.c_str()))
				return EBUSY;
		}
	}
	else
	{
		std::string mountRoot = (options != nullptr && options->mount_root != nullptr) ? options->mount_root : "/Volumes";
		while (mountRoot.size() > 1 && mountRoot.back() == '/')
			mountRoot.pop_back();
		lock.reset(new MountRootLock(mountRoot));
		int err = makeMountPoint(mountRoot, mountPointName(image->volumeName), mountPoint);
		if (err != 0)
			return err;
		created = true;
	}

	if (mountPoint.size() + 1 > mount_point_size)
	{
		if (created)
			rmdir(mountPoint.c_str());
		return ENAMETOOLONG;
	}

	int err = runMountHelper(*image, mountPoint, mount_options, image->attachMessages);
	if (err != 0)
	{
		if (created)
			rmdir(mountPoint.c_str());
		return err;
	}

	strcpy(mount_point, mountPoint.c_str());
	return 0;
}

int darling_dmg_prepare_detach(const char* mount_point, int* fd)
{
	if (!fd || !mount_point)
		return EINVAL;
	*fd = -1;
	char marker;
	if (getxattr(mount_point, DARLING_DMG_IMAGE_WRITABLE_XATTR, &marker, sizeof(marker), 0, 0) != 1)
		return 0;
	char backing[PATH_MAX];
	const auto size = getxattr(mount_point, DARLING_DMG_IMAGE_PATH_XATTR, backing, sizeof(backing) - 1, 0, 0);
	if (size <= 0 || size >= ssize_t(sizeof(backing)) || memchr(backing, '\0', size))
		return EIO;
	backing[size] = '\0';
	*fd = open(backing, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	return 0;
}

int darling_dmg_finish_detach(int fd, int force)
{
	if (fd < 0)
		return 0;
	int result = 0;
	struct stat info;
	if (fstat(fd, &info))
		result = errno;
	else
	{
		try { result = HFSWriteVolume::waitForMountClose(fd, S_ISDIR(info.st_mode), force ? 5 : 300) || force ? 0 : EBUSY; }
		catch (const std::exception&) { result = EIO; }
	}
	close(fd);
	return result;
}

int darling_dmg_detach(const char* mount_point, int force)
{
	if (mount_point == nullptr)
		return EINVAL;

	char path[PATH_MAX];
	if (realpath(mount_point, path) == nullptr || !isMountPoint(path))
		return ENOENT;

	int fd;
	const int prepared = darling_dmg_prepare_detach(path, &fd);
	if (prepared)
		return prepared;
	if (unmount(path, force ? MNT_FORCE : 0) != 0)
	{
		const int code = errno;
		if (fd >= 0)
			close(fd);
		return code;
	}
	const int result = darling_dmg_finish_detach(fd, force);
	rmdir(path);
	return result;
}
