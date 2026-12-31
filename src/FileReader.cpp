#include "FileReader.h"
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <cerrno>
#include <cstring>
#include <stdexcept>
#include "exceptions.h"

FileReader::FileReader(const std::string& path)
: m_fd(-1)
{
	m_fd = ::open(path.c_str(), O_RDONLY);

	if (m_fd == -1)
	{
		const char* reason = strerror(errno); // before anything else can change errno
		throw file_not_found_error(path + ": " + reason);
	}
}

FileReader::FileReader(int fd)
: m_fd(fcntl(fd, F_DUPFD_CLOEXEC, 0))
{
	if (m_fd < 0)
		throw io_error("Unable to duplicate the image descriptor");
}

FileReader::~FileReader()
{
	if (m_fd != -1)
		::close(m_fd);
}

int32_t FileReader::read(void* buf, int32_t count, uint64_t offset)
{
	if (m_fd == -1)
		return -1;
	
	static_assert(sizeof(off_t) == 8, "off_t is too small");
	
	return ::pread(m_fd, buf, count, offset);
}

bool FileReader::isDirectory() const
{
	struct stat info;
	return fstat(m_fd, &info) == 0 && S_ISDIR(info.st_mode);
}

int FileReader::duplicateDescriptor(int minimum) const
{
	return fcntl(m_fd, F_DUPFD_CLOEXEC, minimum);
}

uint64_t FileReader::length()
{
	return ::lseek(m_fd, 0, SEEK_END);
}
