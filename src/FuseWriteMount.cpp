// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "FuseWriteMount.h"
#include "FuseWriteSession.h"
#include "main-fuse.h"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <limits>
#include <poll.h>
#include <pthread.h>
#ifdef DARLING
#include "stat_xlate.h"
#include <fcntl.h>
#else
#include <sys/signalfd.h>
#endif
#include <unistd.h>

namespace
{
using Session = FuseWriteSession;
using Inode = Session::Inode;

Session& server(fuse_req_t req)
{
	return *static_cast<Session*>(fuse_req_userdata(req));
}

Inode inode(fuse_ino_t id)
{
	if (id > std::numeric_limits<Inode>::max())
		throw StorageError(ENOENT, "Invalid HFS+ inode number");
	return id == FUSE_ROOT_ID ? HFSWriteVolume::Root : id;
}

#ifdef DARLING
using HostStat = linux_stat;
struct HostEntry
{
	fuse_ino_t ino;
	unsigned long generation;
	HostStat attr;
	double attr_timeout, entry_timeout;
};

HostStat hostStat(const struct stat& status)
{
	HostStat result{};
	bsd_stat_to_linux_stat(&status, &result);
	return result;
}

int kernelError(int code)
{
	if (code == EAGAIN) return 11;
	if (code == ENAMETOOLONG) return 36;
	if (code == ENOTEMPTY) return 39;
	if (code == ELOOP) return 40;
	if (code == EOVERFLOW) return 75;
	if (code == EOPNOTSUPP) return 95;
	return bsd_errno_to_linux(code);
}

int openFlags(int host)
{
	// The wrapped libfuse supplies Linux's stable access, append and truncate bits.
	return (host & 3) | ((host & 0x400) ? O_APPEND : 0) | ((host & 0x200) ? O_TRUNC : 0);
}

time_t accessTime(const HostStat& st) { return st.st_atime_sec; }
time_t modificationTime(const HostStat& st) { return st.st_mtime_sec; }
#else
using HostEntry = struct fuse_entry_param;
using HostStat = struct stat;
HostStat hostStat(const struct stat& st) { return st; }
int kernelError(int code) { return code; }
int openFlags(int flags) { return flags; }
time_t accessTime(const HostStat& st) { return st.st_atime; }
time_t modificationTime(const HostStat& st) { return st.st_mtime; }
#endif

HostEntry entry(const Session::Entry& value)
{
	HostEntry result{};
	result.ino = value.status.st_ino == HFSWriteVolume::Root ? FUSE_ROOT_ID : value.status.st_ino;
	result.attr = hostStat(value.status);
	// HFS+ aliases of a name have separate Linux dentries.
	return result;
}

void replyAttributes(fuse_req_t req, const Session::Entry& value)
{
	const auto result = hostStat(value.status);
	fuse_reply_attr(req, reinterpret_cast<const struct stat*>(&result), 0);
}

template<typename Operation>
void reply(fuse_req_t req, Operation operation)
{
	try
	{
		operation(server(req));
	}
	catch (const StorageError& error)
	{
		fuse_reply_err(req, kernelError(error.code().value()));
	}
	catch (const std::bad_alloc&)
	{
		fuse_reply_err(req, ENOMEM);
	}
	catch (const std::exception&)
	{
		fuse_reply_err(req, EIO);
	}
}

void replyEntry(fuse_req_t req, const Session::Entry& value)
{
	const auto result = entry(value);
	fuse_reply_entry(req, reinterpret_cast<const struct fuse_entry_param*>(&result));
}

void init(void* data, fuse_conn_info* connection)
{
	connection->want |= connection->capable & FUSE_CAP_BIG_WRITES;
#ifdef FUSE_CAP_WRITEBACK_CACHE
	connection->want &= ~FUSE_CAP_WRITEBACK_CACHE;
#endif
	connection->max_write = std::min<size_t>(connection->max_write, Session::MaximumIO);
	static_cast<Session*>(data)->ready();
}

void lookup(fuse_req_t req, fuse_ino_t parent, const char* name)
{
	reply(req, [&](Session& s) { replyEntry(req, s.lookup(inode(parent), name)); });
}

void forget(fuse_req_t req, fuse_ino_t, unsigned long)
{
	fuse_reply_none(req);
}

void forgetMany(fuse_req_t req, size_t, fuse_forget_data*)
{
	fuse_reply_none(req);
}

void getattr(fuse_req_t req, fuse_ino_t id, fuse_file_info*)
{
	reply(req, [&](Session& s) {
		const auto result = s.getattr(inode(id));
		replyAttributes(req, result);
	});
}

void setattr(fuse_req_t req, fuse_ino_t id, struct stat* attributes, int mask, fuse_file_info*)
{
	reply(req, [&](Session& s) {
		using Attributes = HFSWriteVolume::Attributes;
		const auto* st = reinterpret_cast<const HostStat*>(attributes);
		Attributes changes;
		if (mask & FUSE_SET_ATTR_MODE)
		{
			changes.fields |= Attributes::Mode;
			changes.mode = st->st_mode;
		}
		if (mask & FUSE_SET_ATTR_UID)
		{
			changes.fields |= Attributes::Owner;
			changes.uid = st->st_uid;
		}
		if (mask & FUSE_SET_ATTR_GID)
		{
			changes.fields |= Attributes::Group;
			changes.gid = st->st_gid;
		}
		if (mask & FUSE_SET_ATTR_SIZE)
		{
			if (int64_t(st->st_size) < 0)
				throw StorageError(EINVAL, "Negative truncate size");
			changes.fields |= Attributes::Size;
			changes.size = st->st_size;
		}
		if (mask & (FUSE_SET_ATTR_ATIME | FUSE_SET_ATTR_ATIME_NOW))
		{
			changes.fields |= Attributes::Access;
			changes.times.access = mask & FUSE_SET_ATTR_ATIME_NOW ? time(nullptr) : accessTime(*st);
		}
		if (mask & (FUSE_SET_ATTR_MTIME | FUSE_SET_ATTR_MTIME_NOW))
		{
			changes.fields |= Attributes::Modification;
			changes.times.modification = mask & FUSE_SET_ATTR_MTIME_NOW ? time(nullptr) : modificationTime(*st);
		}
		const auto result = s.setattr(inode(id), changes);
		replyAttributes(req, result);
	});
}

void readlink(fuse_req_t req, fuse_ino_t id)
{
	reply(req, [&](Session& s) { fuse_reply_readlink(req, s.readlink(inode(id)).c_str()); });
}

void mknod(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode, dev_t)
{
	reply(req, [&](Session& s) {
		const auto* context = fuse_req_ctx(req);
		replyEntry(req, s.mknod(inode(parent), name, mode, context->uid, context->gid));
	});
}

void mkdir(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode)
{
	reply(req, [&](Session& s) {
		const auto* context = fuse_req_ctx(req);
		replyEntry(req, s.mkdir(inode(parent), name, mode, context->uid, context->gid));
	});
}

void unlink(fuse_req_t req, fuse_ino_t parent, const char* name)
{
	reply(req, [&](Session& s) { s.unlink(inode(parent), name); fuse_reply_err(req, 0); });
}

void rmdir(fuse_req_t req, fuse_ino_t parent, const char* name)
{
	reply(req, [&](Session& s) { s.rmdir(inode(parent), name); fuse_reply_err(req, 0); });
}

void symlink(fuse_req_t req, const char* target, fuse_ino_t parent, const char* name)
{
	reply(req, [&](Session& s) {
		const auto* context = fuse_req_ctx(req);
		replyEntry(req, s.symlink(inode(parent), name, target, context->uid, context->gid));
	});
}

void rename(fuse_req_t req, fuse_ino_t parent, const char* name, fuse_ino_t destination, const char* newName)
{
	reply(req, [&](Session& s) { s.rename(inode(parent), name, inode(destination), newName); fuse_reply_err(req, 0); });
}

void link(fuse_req_t req, fuse_ino_t id, fuse_ino_t parent, const char* name)
{
	reply(req, [&](Session& s) { replyEntry(req, s.link(inode(id), inode(parent), name)); });
}

void open(fuse_req_t req, fuse_ino_t id, fuse_file_info* info)
{
	reply(req, [&](Session& s) {
		info->fh = s.open(inode(id), openFlags(info->flags));
		if (fuse_reply_open(req, info))
			try { s.release(inode(id), info->fh); }
			catch (const std::exception&) {}
	});
}

void create(fuse_req_t req, fuse_ino_t parent, const char* name, mode_t mode, fuse_file_info* info)
{
	reply(req, [&](Session& s) {
		const auto* context = fuse_req_ctx(req);
		const auto opened = s.create(inode(parent), name, mode, context->uid, context->gid, openFlags(info->flags));
		const auto result = entry(opened.entry);
		info->fh = opened.handle;
		if (fuse_reply_create(req, reinterpret_cast<const struct fuse_entry_param*>(&result), info))
			try { s.release(opened.entry.status.st_ino, opened.handle); }
			catch (const std::exception&) {}
	});
}

void read(fuse_req_t req, fuse_ino_t id, size_t size, off_t offset, fuse_file_info* info)
{
	reply(req, [&](Session& s) {
		if (size > Session::MaximumIO)
			throw StorageError(EINVAL, "Read request exceeds the negotiated limit");
		std::vector<char> buffer(size);
		const auto length = s.read(inode(id), info->fh, buffer.data(), size, offset);
		fuse_reply_buf(req, buffer.data(), length);
	});
}

void write(fuse_req_t req, fuse_ino_t id, const char* buf, size_t size, off_t offset, fuse_file_info* info)
{
	reply(req, [&](Session& s) { fuse_reply_write(req, s.write(inode(id), info->fh, buf, size, offset, info->writepage)); });
}

void flush(fuse_req_t req, fuse_ino_t id, fuse_file_info* info)
{
	reply(req, [&](Session& s) { s.flush(inode(id), info->fh); fuse_reply_err(req, 0); });
}

void release(fuse_req_t req, fuse_ino_t id, fuse_file_info* info)
{
	reply(req, [&](Session& s) { s.release(inode(id), info->fh); fuse_reply_err(req, 0); });
}

void fsync(fuse_req_t req, fuse_ino_t id, int, fuse_file_info* info)
{
	reply(req, [&](Session& s) { s.fsync(inode(id), info->fh); fuse_reply_err(req, 0); });
}

void opendir(fuse_req_t req, fuse_ino_t id, fuse_file_info* info)
{
	reply(req, [&](Session& s) {
		info->fh = s.opendir(inode(id));
		if (fuse_reply_open(req, info))
			s.releasedir(inode(id), info->fh);
	});
}

void readdir(fuse_req_t req, fuse_ino_t id, size_t size, off_t offset, fuse_file_info* info)
{
	reply(req, [&](Session& s) {
		if (offset < 0 || size > Session::MaximumIO)
			throw StorageError(EINVAL, "Invalid directory read range");
		const auto entries = s.readdir(inode(id), info->fh);
		std::vector<char> buffer(size);
		size_t used = 0;
		for (uint64_t i = offset; i < entries->size() && used < size; ++i)
		{
			const auto& item = (*entries)[i];
			const auto status = hostStat(item.entry.status);
			const size_t length = fuse_add_direntry(req, buffer.data() + used, size - used, item.name.c_str(),
				reinterpret_cast<const struct stat*>(&status), i + 1);
			if (length > size - used)
				break;
			used += length;
		}
		fuse_reply_buf(req, buffer.data(), used);
	});
}

void releasedir(fuse_req_t req, fuse_ino_t id, fuse_file_info* info)
{
	reply(req, [&](Session& s) { s.releasedir(inode(id), info->fh); fuse_reply_err(req, 0); });
}

void fsyncdir(fuse_req_t req, fuse_ino_t id, int, fuse_file_info* info)
{
	reply(req, [&](Session& s) { s.fsyncdir(inode(id), info->fh); fuse_reply_err(req, 0); });
}

void statfs(fuse_req_t req, fuse_ino_t)
{
	reply(req, [&](Session& s) {
		const auto result = s.statfs();
#ifdef DARLING
		struct linux_statvfs host{};
		host.f_bsize = result.f_bsize;
		host.f_frsize = result.f_frsize;
		host.f_blocks = result.f_blocks;
		host.f_bfree = result.f_bfree;
		host.f_bavail = result.f_bavail;
		host.f_files = result.f_files;
		host.f_ffree = result.f_ffree;
		host.f_favail = result.f_favail;
		host.f_flag = result.f_flag;
		host.f_namemax = result.f_namemax;
		fuse_reply_statfs(req, reinterpret_cast<const struct statvfs*>(&host));
#else
		fuse_reply_statfs(req, &result);
#endif
	});
}

void setxattr(fuse_req_t req, fuse_ino_t id, const char* name, const char* value, size_t size, int flags)
{
	reply(req, [&](Session& s) {
		if (size > 65536)
			throw StorageError(E2BIG, "Linux extended attribute exceeds 64 KiB");
		std::vector<uint8_t> bytes;
		if (size)
			bytes.assign(value, value + size);
		s.setxattr(inode(id), name, bytes, flags);
		fuse_reply_err(req, 0);
	});
}

void replyXattr(fuse_req_t req, const std::vector<uint8_t>& bytes, size_t size)
{
	if (!size)
		fuse_reply_xattr(req, bytes.size());
	else if (size < bytes.size())
		fuse_reply_err(req, ERANGE);
	else
		fuse_reply_buf(req, reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

void getxattr(fuse_req_t req, fuse_ino_t id, const char* name, size_t size)
{
	reply(req, [&](Session& s) { replyXattr(req, s.getxattr(inode(id), name), size); });
}

void listxattr(fuse_req_t req, fuse_ino_t id, size_t size)
{
	reply(req, [&](Session& s) { replyXattr(req, s.listxattr(inode(id)), size); });
}

void removexattr(fuse_req_t req, fuse_ino_t id, const char* name)
{
	reply(req, [&](Session& s) { s.removexattr(inode(id), name); fuse_reply_err(req, 0); });
}

struct fuse_lowlevel_ops operations()
{
	struct fuse_lowlevel_ops ops{};
	ops.init = init;
	ops.lookup = lookup;
	ops.forget = forget;
	ops.forget_multi = forgetMany;
	ops.getattr = getattr;
	ops.setattr = setattr;
	ops.readlink = readlink;
	ops.mknod = mknod;
	ops.mkdir = mkdir;
	ops.unlink = unlink;
	ops.rmdir = rmdir;
	ops.symlink = symlink;
	ops.rename = rename;
	ops.link = link;
	ops.open = open;
	ops.create = create;
	ops.read = read;
	ops.write = write;
	ops.flush = flush;
	ops.release = release;
	ops.fsync = fsync;
	ops.opendir = opendir;
	ops.readdir = readdir;
	ops.releasedir = releasedir;
	ops.fsyncdir = fsyncdir;
	ops.statfs = statfs;
	ops.setxattr = setxattr;
	ops.getxattr = getxattr;
	ops.listxattr = listxattr;
	ops.removexattr = removexattr;
	return ops;
}

struct FuseMount
{
	struct fuse_args args = FUSE_ARGS_INIT(0, nullptr);
	char* point = nullptr;
	struct fuse_chan* channel = nullptr;
	struct fuse_session* session = nullptr;
	bool attached = false;

	~FuseMount()
	{
		if (attached)
			fuse_session_remove_chan(channel);
		if (session)
			fuse_session_destroy(session);
		if (channel)
			fuse_unmount(point, channel);
		free(point);
		fuse_opt_free_args(&args);
	}
};
}

WritableMountOptions writableMountOptions(int argc, const char** argv)
{
	WritableMountOptions options;
	options.arguments.emplace_back(argv[0]);
	for (int i = 2; i < argc; ++i)
	{
		const std::string argument(argv[i]);
		if (argument == "--")
		{
			for (; i < argc; ++i)
				options.arguments.emplace_back(argv[i]);
			break;
		}
		if (argument.compare(0, 2, "-o") != 0)
		{
			options.arguments.push_back(argument);
			continue;
		}
		if (argument == "-o" && i + 1 == argc)
			throw StorageError(EINVAL, "Missing mount options after -o");
		const std::string group = argument == "-o" ? argv[++i] : argument.substr(2);
		std::string kept;
		size_t start = 0;
		while (start < group.size())
		{
			size_t end = start;
			while (end < group.size() && group[end] != ',')
			{
				if (group[end] == '\\' && end + 1 < group.size())
					++end;
				++end;
			}
			const auto option = group.substr(start, end - start);
			if (option == "rw" || option == "ro")
				options.writable = option == "rw";
			else if (!option.empty())
			{
				if (!kept.empty())
					kept += ',';
				kept += option;
			}
			start = end + 1;
		}
		if (!kept.empty())
			options.arguments.push_back("-o" + kept);
	}
	return options;
}

#ifdef DARLING
namespace
{
volatile sig_atomic_t signalEndpoint = -1;
constexpr int terminationSignals[] = {SIGINT, SIGTERM, SIGHUP};

void notifyMount(int)
{
	const int saved = errno;
	const char byte = 1;
	if (signalEndpoint >= 0)
		::write(signalEndpoint, &byte, 1);
	errno = saved;
}
}

WritableMountSignals::WritableMountSignals()
{
	int pipeEnds[2];
	if (pipe(pipeEnds))
		throw StorageError(errno, "Open mount signal pipe");
	m_fd = pipeEnds[0];
	m_send = pipeEnds[1];
	struct sigaction action{};
	action.sa_handler = notifyMount;
	sigemptyset(&action.sa_mask);
	size_t installed = 0;
	try
	{
		for (int fd : pipeEnds)
			if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0 || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
				throw StorageError(errno, "Configure mount signal pipe");
		signalEndpoint = m_send;
		for (; installed < 3; ++installed)
			if (sigaction(terminationSignals[installed], &action, &m_previous[installed]))
				throw StorageError(errno, "Install mount termination handler");
	}
	catch (...)
	{
		signalEndpoint = -1;
		while (installed)
		{
			--installed;
			sigaction(terminationSignals[installed], &m_previous[installed], nullptr);
		}
		close(m_fd);
		close(m_send);
		throw;
	}
}

WritableMountSignals::~WritableMountSignals()
{
	signalEndpoint = -1;
	for (size_t i = 0; i < 3; ++i)
		sigaction(terminationSignals[i], &m_previous[i], nullptr);
	close(m_send);
	close(m_fd);
}
#else
WritableMountSignals::WritableMountSignals()
{
	sigset_t set;
	sigemptyset(&set);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGHUP);
	const int error = pthread_sigmask(SIG_BLOCK, &set, &m_previous);
	if (error)
		throw StorageError(error, "Block mount termination signals");
	m_fd = signalfd(-1, &set, SFD_CLOEXEC | SFD_NONBLOCK);
	if (m_fd < 0)
	{
		const int code = errno;
		pthread_sigmask(SIG_SETMASK, &m_previous, nullptr);
		throw StorageError(code, "Open mount signal descriptor");
	}
}

WritableMountSignals::~WritableMountSignals()
{
	close(m_fd);
	pthread_sigmask(SIG_SETMASK, &m_previous, nullptr);
}

#endif

void runWritableMountLoop(Session& session, const WritableMountSignals& signals,
	int channel, const std::function<bool()>& dispatch)
{
	struct pollfd fds[] = {{signals.fd(), POLLIN, 0}, {channel, POLLIN, 0}};
	try
	{
		for (;;)
		{
			const int result = poll(fds, 2, session.millisecondsToFlush());
			if (result < 0)
			{
				if (errno == EINTR)
					continue;
				throw StorageError(errno, "Wait for a FUSE request");
			}
			if (fds[0].revents & POLLIN)
			{
#ifdef DARLING
				char signal;
#else
				struct signalfd_siginfo signal;
#endif
				if (::read(signals.fd(), &signal, sizeof(signal)) == sizeof(signal))
					break;
			}
			if (fds[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
				if (!dispatch())
					break;
			try
			{
				session.flushIfDue();
			}
			catch (const StorageError& error)
			{
				std::cerr << "Writable image flush: " << error.what() << '\n';
			}
		}
	}
	catch (...)
	{
		try { session.finish(); }
		catch (const std::exception& error) { std::cerr << "Writable image close: " << error.what() << '\n'; }
		throw;
	}
	session.finish();
}

int mountWritableImage(const char* path, const WritableMountOptions& options,
	int expectedDescriptor, bool noBrowse, const std::function<void()>& ready)
{
	WritableMountSignals signals;
	std::shared_ptr<WritableStore> imageLock;
	auto server = Session::openImage(path, &imageLock, expectedDescriptor);
	if (expectedDescriptor >= 0)
		server->configureGuest(path, noBrowse);
	server->onReady(ready);
	FuseMount mount;
	for (const auto& argument : options.arguments)
		if (fuse_opt_add_arg(&mount.args, argument.c_str()) != 0)
			throw std::bad_alloc();
	if (fuse_opt_add_arg(&mount.args, "-orw,default_permissions,big_writes,max_read=1048576") != 0)
		throw std::bad_alloc();
	int foreground = 0;
	if (fuse_parse_cmdline(&mount.args, &mount.point, nullptr, &foreground) != 0 || !mount.point)
		throw StorageError(EINVAL, "Invalid writable mount arguments");
	mount.channel = fuse_mount(mount.point, &mount.args);
	if (!mount.channel)
		throw StorageError(EIO, "Cannot mount writable FUSE channel");
	const auto ops = operations();
	mount.session = fuse_lowlevel_new(&mount.args, &ops, sizeof(ops), server.get());
	if (!mount.session)
		throw StorageError(EIO, "Cannot start writable FUSE session");
	if (fuse_daemonize(foreground) != 0)
		throw StorageError(errno, "Cannot detach writable FUSE session");
	fuse_session_add_chan(mount.session, mount.channel);
	mount.attached = true;
	std::vector<char> receive(fuse_chan_bufsize(mount.channel));
	try
	{
		runWritableMountLoop(*server, signals, fuse_chan_fd(mount.channel), [&] {
			auto* channel = mount.channel;
			const int count = fuse_chan_recv(&channel, receive.data(), receive.size());
			if (count == -EINTR || count == -kernelError(EAGAIN))
				return true;
			if (!count || count == -ENODEV)
				return false;
			if (count < 0)
				throw StorageError(-count, "Read writable FUSE channel");
			fuse_session_process(mount.session, receive.data(), count, channel);
			return !fuse_session_exited(mount.session);
		});
	}
	catch (const std::exception& failure)
	{
		throw WritableMountFailed(failure.what());
	}
	return 0;
}
