// darling-dmg-mount: runs the FUSE file system for one image attached through libdarling-dmg.
//
// Usage: darling-dmg-mount <image> <mount point> <ready fd> [<image fd> <flags> <uid> <gid> [<device>]]
//
// <ready fd> is normally 2: until the helper reports, its stderr (and so whatever FUSE or fusermount print) goes
// to the attaching process. Once the volume is mounted, "0\n" is written to it; if it cannot be mounted,
// "<errno>\n" is. Either way the descriptor is then pointed at /dev/null. The process that started the helper gets its exit status right away: the
// file system runs in a child in a session of its own, so it outlives whoever attached the image.
#include <cstdlib>
#include <darling-dmg/darling_dmg.h>
#include <cstring>
#include <string>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <elfcalls.h>
#include "FuseWriteMount.h"
#include "WritableStore.h"

#define main main_fuse
#define BEFORE_MOUNT_EXTRA g_start = mountReady
#define REPORT_MOUNT_ERROR reportMount
static void reportMount(int err);
static void* mountReady(struct fuse_conn_info* conn);
#include "main-fuse.cpp"
#undef main

extern "C"
{
	extern const struct elf_calls* _elfcalls;
	int __darling_vchroot_expand(const char* path, char* out);
}

static int g_readyFd = -1;

static void reportMount(int err)
{
	if (g_readyFd < 0)
		return;
	std::string report = std::to_string(err) + "\n";
	write(g_readyFd, report.c_str(), report.size());

	int devNull = open("/dev/null", O_WRONLY);
	if (devNull >= 0)
	{
		dup2(devNull, g_readyFd);
		close(devNull);
	}
	else
		close(g_readyFd);
	g_readyFd = -1;
}

static void* mountReady(struct fuse_conn_info* conn)
{
	reportMount(0);
	return startCacheExpiry(conn);
}

// libfuse runs fusermount itself, through the host's environment rather than ours.
static void addFusermountIntoPath()
{
	int (*elf_setenv)(const char* name, const char* value, int overwrite);
	const char* path = getenv("PATH");
	std::string newPath = path ? path : "/usr/bin:/bin";

	newPath += ":/Volumes/SystemRoot/bin:/Volumes/SystemRoot/usr/bin";
	*((void**)(&elf_setenv)) = _elfcalls->dlsym_fatal(nullptr, "setenv");
	elf_setenv("PATH", newPath.c_str(), true);
}

// FUSE splits -o values at commas; a backslash keeps one in a value.
static std::string escapeOption(const std::string& value)
{
	std::string escaped;
	for (char c : value)
	{
		if (c == ',' || c == '\\')
			escaped += '\\';
		escaped += c;
	}
	return escaped;
}

int main(int argc, char** argv)
{
	if (argc != 4 && argc != 8 && argc != 9)
		return 2;

	g_readyFd = atoi(argv[3]);
	uint32_t flags = 0, uid = UINT32_MAX, gid = UINT32_MAX;
	if (argc >= 8)
	{
		g_imageFd = atoi(argv[4]);
		if (g_imageFd < 3)
		{
			reportMount(EINVAL);
			return 2;
		}
		flags = strtoul(argv[5], nullptr, 10);
		uid = strtoul(argv[6], nullptr, 10);
		gid = strtoul(argv[7], nullptr, 10);
		g_noBrowse = (flags & DARLING_DMG_MOUNT_NOBROWSE) != 0;
	}
	const char* source = argv[1];
	if (argc == 9)
	{
		source = argv[8];
		g_backingImagePath = argv[1];
	}
	for (int fd = getdtablesize() - 1; fd > 2; fd--)
	{
		if (fd != g_readyFd && fd != g_imageFd)
			close(fd);
	}

	pid_t pid = fork();
	if (pid < 0)
	{
		reportMount(errno);
		return 1;
	}
	if (pid > 0)
		_exit(0);
	setsid();

	addFusermountIntoPath();

	char hostMountPoint[4096];
	__darling_vchroot_expand(argv[2], hostMountPoint);

	std::string options = "subtype=darling-dmg,fsname=" + escapeOption(source) + ",nonempty";
	if (flags & DARLING_DMG_MOUNT_NODEV)
		options += ",nodev";
	if (flags & DARLING_DMG_MOUNT_NOSUID)
		options += ",nosuid";
	if (flags & DARLING_DMG_MOUNT_NOATIME)
		options += ",noatime";
	if (flags & DARLING_DMG_MOUNT_TRY_WRITE)
	{
		WritableMountOptions writable;
		writable.writable = true;
		writable.arguments = {"darling-dmg-mount", hostMountPoint, "-f", "-o", options};
		try
		{
			return mountWritableImage(argv[1], writable, g_imageFd, g_noBrowse, [] { reportMount(0); });
		}
		catch (const StorageError& failure)
		{
			const int code = failure.code().value();
			// EBUSY: the image may be in use by readers only, and there can be any number of them. If a writer has
			// it, the read-only mount below fails with the same error.
			if (code != EROFS && code != EACCES && code != EPERM && code != EBUSY)
			{
				std::cerr << failure.what() << '\n';
				reportMount(code);
				return 1;
			}
			if (flags & DARLING_DMG_MOUNT_REPORT_READONLY)
				std::cerr << "Mounting read-only: " << failure.what() << '\n';
		}
		catch (const std::exception& failure)
		{
			std::cerr << failure.what() << '\n';
			reportMount(EIO);
			return 1;
		}
	}
	if (uid != UINT32_MAX)
		options += ",uid=" + std::to_string(uid);
	if (gid != UINT32_MAX)
		options += ",gid=" + std::to_string(gid);
	const char* args[] = { "darling-dmg-mount", argv[1], hostMountPoint, "-f", "-o", options.c_str(), nullptr };

	int result = main_fuse(6, args);
	reportMount(EIO); // only reaches the caller if the file system never came up
	return result;
}
