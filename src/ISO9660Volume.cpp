// SPDX-License-Identifier: GPL-3.0-or-later

// Read-only ISO 9660, from ECMA-119. The image is untrusted: every length and location is checked.

#include "ISO9660Volume.h"
#include "exceptions.h"
#include <algorithm>
#include <cstring>
#include <ctime>
#include <set>
#include <utility>

namespace
{
constexpr uint32_t SectorSize = 2048;
constexpr uint64_t FirstDescriptor = 16 * SectorSize;
constexpr unsigned MaxDescriptors = 64;
constexpr uint32_t MaxDirectorySize = 16 * 1024 * 1024;
constexpr size_t RecordHeaderSize = 33;

enum FileFlags { Directory = 0x02, Associated = 0x04, MultiExtent = 0x80 };

// ECMA-119 records numbers in both byte orders, little-endian first; only that half is read.
uint16_t le16(const uint8_t* p) { return p[0] | p[1] << 8; }
uint32_t le32(const uint8_t* p) { return le16(p) | uint32_t(le16(p + 2)) << 16; }

void readExact(Reader& reader, void* buffer, int32_t count, uint64_t offset)
{
	if (reader.read(buffer, count, offset) != count)
		throw io_error("Truncated ISO 9660 image");
}

struct Extent
{
	uint64_t offset, size;
};

void checkExtent(Reader& reader, const Extent& extent)
{
	const uint64_t length = reader.length();
	if (extent.offset > length || extent.size > length - extent.offset)
		throw io_error("ISO 9660 extent past the end of the image");
}

// A file's data: one extent, or the sections of a multi-extent file in order.
class ExtentReader final : public Reader
{
public:
	ExtentReader(std::shared_ptr<Reader> image, std::vector<Extent> extents)
		: m_image(std::move(image)), m_extents(std::move(extents))
	{
		for (const Extent& extent : m_extents)
		{
			checkExtent(*m_image, extent);
			m_length += extent.size;
		}
	}

	uint64_t length() override { return m_length; }

	int32_t read(void* buf, int32_t count, uint64_t offset) override
	{
		int32_t done = 0;
		for (const Extent& extent : m_extents)
		{
			if (done >= count)
				break;
			if (offset >= extent.size)
			{
				offset -= extent.size;
				continue;
			}
			const int32_t part = std::min<uint64_t>(count - done, extent.size - offset);
			readExact(*m_image, static_cast<char*>(buf) + done, part, extent.offset + offset);
			done += part;
			offset = 0;
		}
		return done;
	}

private:
	std::shared_ptr<Reader> m_image;
	std::vector<Extent> m_extents;
	uint64_t m_length = 0;
};

struct Node
{
	mode_t mode = 0;
	uint64_t inode = 0; // where a directory's data, or a file's record, starts
	time_t time = 0;
	std::vector<Extent> extents;

	bool directory() const { return S_ISDIR(mode); }
	uint64_t size() const
	{
		uint64_t total = 0;
		for (const Extent& extent : extents)
			total += extent.size;
		return total;
	}
};

time_t recordingTime(const uint8_t* p)
{
	// Years since 1900, month, day, hour, minute, second, offset from GMT in quarter hours.
	if (p[1] < 1 || p[1] > 12 || p[2] < 1)
		return 0;
	struct tm when{};
	when.tm_year = p[0];
	when.tm_mon = p[1] - 1;
	when.tm_mday = p[2];
	when.tm_hour = p[3];
	when.tm_min = p[4];
	when.tm_sec = p[5];
	return timegm(&when) - int8_t(p[6]) * 15 * 60;
}

Node readRecord(const uint8_t* record, uint64_t position)
{
	if (record[26] || record[27])
		throw function_not_implemented_error("Interleaved ISO 9660 files are not supported");

	Node node;
	const bool directory = record[25] & Directory;
	// An extended attribute record, if any, precedes the data.
	const Extent extent = {(uint64_t(le32(record + 2)) + record[1]) * SectorSize, le32(record + 10)};
	node.mode = directory ? S_IFDIR | 0555 : S_IFREG | 0444;
	node.inode = directory ? extent.offset : position;
	node.time = recordingTime(record + 18);
	node.extents.push_back(extent);
	return node;
}

// "NAME.EXT;1" without the version, and without the dot of a name that has no extension.
std::string primaryName(const uint8_t* identifier, size_t length)
{
	std::string name(reinterpret_cast<const char*>(identifier), length);
	name.erase(std::min(name.find(';'), name.size()));
	if (!name.empty() && name.back() == '.')
		name.pop_back();
	return name;
}

std::string volumeIdentifier(const uint8_t* descriptor)
{
	std::string name(reinterpret_cast<const char*>(descriptor + 40), 32);
	name.erase(name.find_last_not_of(std::string(" \0", 2)) + 1);
	return name;
}

class Volume final : public ReadOnlyVolume
{
public:
	Volume(std::shared_ptr<Reader> reader, const uint8_t* descriptor)
		: m_reader(std::move(reader)), m_name(volumeIdentifier(descriptor)),
		  m_totalBytes(uint64_t(le32(descriptor + 80)) * SectorSize)
	{
		if (le16(descriptor + 128) != SectorSize)
			throw function_not_implemented_error("Unsupported ISO 9660 logical block size");
		const uint8_t* root = descriptor + 156;
		if (root[0] < RecordHeaderSize + 1 || !(root[25] & Directory))
			throw io_error("Invalid ISO 9660 root directory record");
		m_root = readRecord(root, 0);
		checkDirectory(m_root);
	}

	const char* filesystemKind() const override { return "cd9660"; }
	std::string volumeName() override { return m_name; }
	uint32_t blockSize() const override { return SectorSize; }
	void usage(uint64_t& totalBytes, uint64_t& freeBytes) const override
	{
		totalBytes = m_totalBytes;
		freeBytes = 0;
	}

	struct stat stat(const std::string& path) override { return nodeStat(resolve(path)); }

	std::map<std::string, struct stat> listDirectory(const std::string& path) override
	{
		const Node node = resolve(path);
		if (!node.directory())
			throw not_a_directory_error(path);
		std::map<std::string, struct stat> output;
		for (const auto& child : readDirectory(node))
			output.emplace(child.first, nodeStat(child.second));
		return output;
	}

	std::shared_ptr<Reader> openFile(const std::string& path) override
	{
		const Node node = resolve(path);
		if (node.directory())
			throw is_a_directory_error(path);
		return std::make_shared<ExtentReader>(m_reader, node.extents);
	}

	std::vector<std::string> listXattr(const std::string& path) override
	{
		resolve(path);
		return {};
	}

	std::vector<uint8_t> getXattr(const std::string& path, const std::string&) override
	{
		resolve(path);
		throw attribute_not_found_error();
	}

private:
	static struct stat nodeStat(const Node& node)
	{
		struct stat result{};
		result.st_ino = node.inode;
		result.st_mode = node.mode;
		result.st_nlink = node.directory() ? 2 : 1;
		result.st_size = node.size();
		result.st_blocks = (node.size() + 511) / 512;
		result.st_blksize = SectorSize;
		result.st_atime = result.st_mtime = result.st_ctime = node.time;
		return result;
	}

	void checkDirectory(const Node& node) const
	{
		if (node.size() > MaxDirectorySize)
			throw io_error("ISO 9660 directory too large");
		checkExtent(*m_reader, node.extents.front());
	}

	std::map<std::string, Node> readDirectory(const Node& directory) const
	{
		checkDirectory(directory);
		const Extent extent = directory.extents.front();
		std::map<std::string, Node> children;
		// The sections of a multi-extent file are consecutive records with the same identifier.
		std::string section;
		Node file;
		uint8_t sector[SectorSize];

		for (uint64_t start = 0; start < extent.size; start += SectorSize)
		{
			const size_t available = std::min<uint64_t>(SectorSize, extent.size - start);
			readExact(*m_reader, sector, available, extent.offset + start);
			// Records do not cross sectors; a zero length ends the ones in this sector.
			for (size_t at = 0; at < available && sector[at] != 0; at += sector[at])
			{
				const uint8_t* record = sector + at;
				const size_t length = record[0];
				if (length < RecordHeaderSize + 1 || length > available - at ||
						RecordHeaderSize + record[32] > length)
					throw io_error("Invalid ISO 9660 directory record");
				const uint8_t* identifier = record + RecordHeaderSize;
				const size_t identifierLength = record[32];
				// 0 and 1 stand for "." and "..". Associated files (Mac resource forks) share their file's name.
				if ((identifierLength == 1 && identifier[0] <= 1) || (record[25] & Associated))
					continue;

				const std::string raw(reinterpret_cast<const char*>(identifier), identifierLength);
				Node node = readRecord(record, extent.offset + start + at);
				if (!section.empty())
				{
					if (raw != section || node.directory())
						throw io_error("Incomplete multi-extent ISO 9660 file");
					file.extents.push_back(node.extents.front());
				}
				else
					file = node;
				if (record[25] & MultiExtent)
				{
					if (node.directory())
						throw function_not_implemented_error("Multi-extent directories are not supported");
					section = raw;
					continue;
				}
				section.clear();

				const std::string name = primaryName(identifier, identifierLength);
				if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos ||
						name.find('\0') != std::string::npos)
					throw io_error("Invalid ISO 9660 file name");
				// Versions of a file are recorded highest first, so the first one stays.
				children.emplace(name, std::move(file));
			}
		}
		if (!section.empty())
			throw io_error("Incomplete multi-extent ISO 9660 file");
		return children;
	}

	Node resolve(const std::string& path) const
	{
		if (path.empty() || path.front() != '/')
			throw file_not_found_error(path);
		Node current = m_root;
		std::set<uint64_t> ancestors = {current.inode};
		for (size_t start = path.find_first_not_of('/'); start != std::string::npos;)
		{
			if (!current.directory())
				throw not_a_directory_error(path);
			const size_t end = path.find('/', start);
			auto children = readDirectory(current);
			const auto found = children.find(path.substr(start, end - start));
			if (found == children.end())
				throw file_not_found_error(path);
			current = std::move(found->second);
			if (current.directory() && !ancestors.insert(current.inode).second)
				throw io_error("ISO 9660 directory loop");
			start = end == std::string::npos ? end : path.find_first_not_of('/', end);
		}
		if (path.back() == '/' && !current.directory())
			throw not_a_directory_error(path);
		return current;
	}

	std::shared_ptr<Reader> m_reader;
	std::string m_name;
	uint64_t m_totalBytes;
	Node m_root;
};
}

std::shared_ptr<ReadOnlyVolume> openISO9660Volume(std::shared_ptr<Reader> reader)
{
	// The descriptors start at sector 16 and end with a terminator.
	uint8_t descriptor[SectorSize], primary[SectorSize];
	bool found = false;
	for (unsigned i = 0; i < MaxDescriptors; ++i)
	{
		const auto read = reader->read(descriptor, SectorSize, FirstDescriptor + i * SectorSize);
		if (read != int32_t(SectorSize) || memcmp(descriptor + 1, "CD001", 5) != 0)
		{
			if (i == 0)
				return nullptr;
			break;
		}
		if (descriptor[0] == 255)
			break;
		if (descriptor[0] == 1 && !found)
		{
			memcpy(primary, descriptor, SectorSize);
			found = true;
		}
	}
	if (!found)
		throw io_error("ISO 9660 image without a primary volume descriptor");
	return std::make_shared<Volume>(std::move(reader), primary);
}
