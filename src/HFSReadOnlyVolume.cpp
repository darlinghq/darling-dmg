// SPDX-License-Identifier: GPL-3.0-or-later

#include "HFSReadOnlyVolume.h"
#include "be.h"
#include "exceptions.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <utility>

namespace
{
constexpr size_t HeaderSize = 38;
constexpr uint64_t MaxSidecarFork = std::numeric_limits<uint32_t>::max() - HeaderSize;

std::string sidecarName(const std::string& path)
{
	const size_t filename = path.find_last_of('/') + 1;
	// Linux allows at most 255 bytes per component. Darling never looks up sidecars of sidecars.
	if (filename == path.size() || path.size() - filename > 253 ||
			path.compare(filename, 2, "._") == 0)
		return {};
	return path.substr(0, filename) + "._" + path.substr(filename);
}

class AppleDoubleReader final : public Reader
{
public:
	explicit AppleDoubleReader(std::shared_ptr<Reader> fork)
		: m_fork(std::move(fork)), m_length(m_fork->length() + HeaderSize)
	{
		// RFC 1740 Appendix B. One entry, ID 2, describes the resource fork.
		const uint16_t entries = htobe16(1);
		const uint32_t magic = htobe32(0x00051607);
		const uint32_t version = htobe32(0x00020000);
		const uint32_t entry[] = { htobe32(2), htobe32(HeaderSize), htobe32(m_fork->length()) };
		std::memcpy(m_header.data(), &magic, sizeof(magic));
		std::memcpy(m_header.data() + 4, &version, sizeof(version));
		std::memcpy(m_header.data() + 24, &entries, sizeof(entries));
		std::memcpy(m_header.data() + 26, entry, sizeof(entry));
	}

	uint64_t length() override { return m_length; }

	int32_t read(void* buf, int32_t count, uint64_t offset) override
	{
		if (count <= 0 || offset >= m_length)
			return 0;
		count = std::min<uint64_t>(count, m_length - offset);
		int32_t headerBytes = 0;
		if (offset < HeaderSize)
		{
			headerBytes = std::min<uint64_t>(count, HeaderSize - offset);
			std::memcpy(buf, m_header.data() + offset, headerBytes);
			offset += headerBytes;
		}
		if (headerBytes == count)
			return count;
		const auto forkBytes = m_fork->read(static_cast<char*>(buf) + headerBytes,
			count - headerBytes, offset - HeaderSize);
		if (forkBytes != count - headerBytes)
			throw io_error("Short HFS resource fork read");
		return count;
	}

private:
	std::shared_ptr<Reader> m_fork;
	uint64_t m_length;
	std::array<uint8_t, HeaderSize> m_header{};
};
}

bool HFSReadOnlyVolume::hasCatalogPath(const std::string& path)
{
	try
	{
		statPath(path);
		return true;
	}
	catch (const file_not_found_error&)
	{
		return false;
	}
}

std::vector<uint8_t> HFSReadOnlyVolume::readResourceForkXattr(const std::string& path,
	const std::shared_ptr<Reader>& fork)
{
	if (!fork || fork->length() == 0)
		throw attribute_not_found_error();
	const uint64_t length = fork->length();
	if (length > MaxResourceXattr)
	{
		const std::string sidecar = sidecarName(path);
		if (length > MaxSidecarFork || sidecar.empty() || hasCatalogPath(sidecar))
			throw attribute_too_large_error(path);

		// Darling falls back to AppleDouble on ENODATA. Returning E2BIG here bypasses that lookup.
		throw no_data_error();
	}

	std::vector<uint8_t> data(length);
	if (fork->read(data.data(), data.size(), 0) != int32_t(data.size()))
		throw io_error("Short HFS resource fork xattr read");
	return data;
}

std::shared_ptr<Reader> HFSReadOnlyVolume::openSidecar(const std::string& path)
{
	const size_t filename = path.find_last_of('/') + 1;
	if (path.compare(filename, 2, "._") != 0)
		return nullptr;
	const std::string original = path.substr(0, filename) + path.substr(filename + 2);
	if (sidecarName(original) != path)
		return nullptr;

	const auto fork = resourceFork(original);
	if (!fork || fork->length() <= MaxResourceXattr || fork->length() > MaxSidecarFork)
		return nullptr;
	return std::make_shared<AppleDoubleReader>(fork);
}

struct stat HFSReadOnlyVolume::stat(const std::string& path)
{
	try
	{
		return statPath(path);
	}
	catch (const file_not_found_error&)
	{
		const auto sidecar = openSidecar(path);
		if (!sidecar)
			throw;
		struct stat st{};
		st.st_mode = S_IFREG | 0444;
		st.st_nlink = 1;
		st.st_size = sidecar->length();
		st.st_blksize = 512;
		st.st_blocks = (sidecar->length() + 511) / 512;
		return st;
	}
}

std::shared_ptr<Reader> HFSReadOnlyVolume::openFile(const std::string& path)
{
	try
	{
		return openPath(path);
	}
	catch (const file_not_found_error&)
	{
		const size_t filename = path.find_last_of('/') + 1;
		if (path.compare(filename, 2, "._") != 0 || hasCatalogPath(path))
			throw;
		const auto sidecar = openSidecar(path);
		if (!sidecar)
			throw;
		return sidecar;
	}
}
