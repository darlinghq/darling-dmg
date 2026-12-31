// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#ifndef DARLING_DMG_FUSE_WRITE_MOUNT_H
#define DARLING_DMG_FUSE_WRITE_MOUNT_H

#include <functional>
#include <signal.h>
#include <stdexcept>
#include <string>
#include <vector>

class FuseWriteSession;

struct WritableMountOptions
{
	bool writable = false;
	std::vector<std::string> arguments;
};

// The mount was up and ended with an error. It is no reason to mount the image another way.
class WritableMountFailed : public std::runtime_error
{
public:
	using std::runtime_error::runtime_error;
};

WritableMountOptions writableMountOptions(int argc, const char** argv);
int mountWritableImage(const char* path, const WritableMountOptions& options,
	int expectedDescriptor = -1, bool noBrowse = false, const std::function<void()>& ready = {});

class WritableMountSignals
{
public:
	WritableMountSignals();
	~WritableMountSignals();
	WritableMountSignals(const WritableMountSignals&) = delete;
	WritableMountSignals& operator=(const WritableMountSignals&) = delete;

	int fd() const { return m_fd; }
private:
	int m_fd = -1;
	#ifdef DARLING
	int m_send = -1;
	struct sigaction m_previous[3]{};
#else
	sigset_t m_previous{};
#endif
};

// Dispatch one channel message. False means the channel has unmounted.
void runWritableMountLoop(FuseWriteSession& session, const WritableMountSignals& signals,
	int channel, const std::function<bool()>& dispatch);

#endif
