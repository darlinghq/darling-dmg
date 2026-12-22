// SPDX-License-Identifier: GPL-3.0-or-later

// Read-only ISO 9660, from ECMA-119, with Joliet names (Microsoft's Joliet Specification) and Rock Ridge names,
// modes and symbolic links (IEEE P1281 SUSP, P1282 RRIP). The image is untrusted: every length and location is
// checked.

#include "ISO9660Volume.h"
#include "MemoryReader.h"
#include "exceptions.h"
#include <algorithm>
#include <cstring>
#include <ctime>
#include <mutex>
#include <set>
#include <utility>
#include <unicode/unistr.h>

namespace
{
constexpr uint32_t SectorSize = 2048;
constexpr uint64_t FirstDescriptor = 16 * SectorSize;
constexpr unsigned MaxDescriptors = 64;
constexpr uint32_t MaxDirectorySize = 16 * 1024 * 1024;
// What the parsed entries of one directory may occupy; also the size of the cache of parsed directories.
constexpr size_t MaxDirectoryMemory = 32 * 1024 * 1024;
// Charged for each cached directory besides its entries, so that empty ones count too.
constexpr size_t DirectoryCost = 1024;
constexpr size_t RecordHeaderSize = 33;
constexpr unsigned MaxContinuations = 32;
constexpr size_t MaxName = 1023, MaxLinkTarget = 4095;

enum FileFlags { Directory = 0x02, Associated = 0x04, MultiExtent = 0x80 };

// ECMA-119 records numbers in both byte orders, little-endian first; only that half is read.
uint16_t le16(const uint8_t* p) { return p[0] | p[1] << 8; }
uint32_t le32(const uint8_t* p) { return le16(p) | uint32_t(le16(p + 2)) << 16; }

void readExact(Reader& reader, void* buffer, int32_t count, uint64_t offset)
{
	// Locations come from the image; no reader is asked for data past its end.
	const uint64_t length = reader.length();
	if (offset > length || uint64_t(count) > length - offset || reader.read(buffer, count, offset) != count)
		throw io_error("Truncated ISO 9660 image");
}

struct Extent
{
	uint64_t offset, size;
};

void checkExtent(Reader& reader, const Extent& extent)
{
	const uint64_t length = reader.length();
	// An empty file may record any location.
	if (extent.size && (extent.offset > length || extent.size > length - extent.offset))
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
	std::string target; // of a symbolic link
	const char* unsupported = nullptr; // why the data cannot be read

	bool directory() const { return S_ISDIR(mode); }
	uint64_t size() const
	{
		uint64_t total = target.size();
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
	Node node;
	if (record[26] || record[27])
		node.unsupported = "Interleaved ISO 9660 files are not supported";
	const bool directory = record[25] & Directory;
	// An extended attribute record, if any, precedes the data.
	const Extent extent = {(uint64_t(le32(record + 2)) + record[1]) * SectorSize, le32(record + 10)};
	node.mode = directory ? S_IFDIR | 0555 : S_IFREG | 0444;
	node.inode = directory ? extent.offset : position;
	node.time = recordingTime(record + 18);
	node.extents.push_back(extent);
	return node;
}

// Joliet names are big-endian UCS-2.
std::string fromUCS2(const uint8_t* bytes, size_t length)
{
	icu::UnicodeString unicode;
	for (size_t i = 0; i + 1 < length; i += 2)
		unicode.append(char16_t(bytes[i] << 8 | bytes[i + 1]));
	std::string utf8;
	unicode.toUTF8String(utf8);
	return utf8;
}

std::string volumeIdentifier(const uint8_t* descriptor, bool joliet)
{
	std::string name = joliet ? fromUCS2(descriptor + 40, 32) :
			std::string(reinterpret_cast<const char*>(descriptor + 40), 32);
	name.erase(name.find_last_not_of(std::string(" \0", 2)) + 1);
	return name;
}

bool isJoliet(const uint8_t* descriptor)
{
	// The escape sequences of UCS-2 levels 1 to 3.
	const char* escape = reinterpret_cast<const char*>(descriptor + 88);
	return descriptor[0] == 2 && escape[0] == '%' && escape[1] == '/' &&
			(escape[2] == '@' || escape[2] == 'C' || escape[2] == 'E');
}

// What Rock Ridge adds to a directory record.
struct RockRidge
{
	std::string name, target;
	mode_t permissions = 0;
	bool hasPermissions = false, symlink = false, relocated = false, compressed = false;
	uint32_t childBlock = 0; // where a relocated directory really is
};

void addLinkComponents(RockRidge& entry, const uint8_t* p, size_t length, bool& separate)
{
	for (size_t at = 0; at < length;)
	{
		if (length - at < 2 || p[at + 1] > length - at - 2)
			throw io_error("Invalid Rock Ridge symbolic link");
		const uint8_t flags = p[at], size = p[at + 1];
		if (separate)
			entry.target += '/';
		if (flags & 2)
			entry.target += '.';
		else if (flags & 4)
			entry.target += "..";
		else if (flags & 8)
			entry.target += '/';
		else
			entry.target.append(reinterpret_cast<const char*>(p + at + 2), size);
		// A continued component goes on in the next one, and the root already ends in a slash.
		separate = !(flags & (1 | 8));
		at += 2 + size;
		if (entry.target.size() > MaxLinkTarget)
			throw io_error("Rock Ridge symbolic link too long");
	}
}

// The System Use Sharing Protocol entries of one record, following its continuation areas.
RockRidge readSystemUse(Reader& reader, std::vector<uint8_t> area)
{
	RockRidge entry;
	bool separate = false;
	for (unsigned continuations = 0;; ++continuations)
	{
		Extent next{};
		for (size_t at = 0; at + 4 <= area.size() && area[at] != 0; at += area[at + 2])
		{
			const uint8_t* p = area.data() + at;
			const size_t length = p[2];
			if (length < 4 || length > area.size() - at)
				throw io_error("Invalid ISO 9660 system use entry");
			const std::string signature(reinterpret_cast<const char*>(p), 2);
			if (signature == "ST")
				break;
			if (signature == "CE" && length >= 28)
				next = {uint64_t(le32(p + 4)) * SectorSize + le32(p + 12), le32(p + 20)};
			else if (signature == "NM" && length >= 5 && !(p[4] & (2 | 4)))
				entry.name.append(reinterpret_cast<const char*>(p + 5), length - 5);
			else if (signature == "PX" && length >= 12)
			{
				entry.permissions = le32(p + 4) & 0777;
				entry.hasPermissions = true;
			}
			else if (signature == "SL" && length >= 5)
			{
				entry.symlink = true;
				addLinkComponents(entry, p + 5, length - 5, separate);
			}
			else if (signature == "CL" && length >= 12)
				entry.childBlock = le32(p + 4);
			else if (signature == "ZF")
				entry.compressed = true;
			else if (signature == "RE")
				entry.relocated = true;
			if (entry.name.size() > MaxName)
				throw io_error("Rock Ridge name too long");
		}
		if (!next.size)
			return entry;
		if (continuations == MaxContinuations || next.size > SectorSize)
			throw io_error("Invalid ISO 9660 continuation area");
		area.resize(next.size);
		readExact(reader, area.data(), area.size(), next.offset);
	}
}

class Volume final : public ReadOnlyVolume
{
public:
	Volume(std::shared_ptr<Reader> reader, const uint8_t* primary, const uint8_t* joliet)
		: m_reader(std::move(reader)), m_name(volumeIdentifier(joliet ? joliet : primary, joliet != nullptr)),
		  m_totalBytes(uint64_t(le32(primary + 80)) * SectorSize)
	{
		setRoot(primary);
		// Rock Ridge is in the primary tree. It says more than Joliet, so Joliet is used only without it.
		findRockRidge();
		if (!m_rockRidge && joliet)
		{
			m_joliet = true;
			setRoot(joliet);
		}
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
		for (const auto& child : *directoryAt(node))
			output.emplace(child.first, nodeStat(child.second));
		return output;
	}

	std::shared_ptr<Reader> openFile(const std::string& path) override
	{
		const Node node = resolve(path);
		if (node.directory())
			throw is_a_directory_error(path);
		if (S_ISLNK(node.mode))
			return std::make_shared<MemoryReader>(reinterpret_cast<const uint8_t*>(node.target.data()), node.target.size());
		if (node.unsupported)
			throw function_not_implemented_error(node.unsupported);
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
	void setRoot(const uint8_t* descriptor)
	{
		if (le16(descriptor + 128) != SectorSize)
			throw function_not_implemented_error("Unsupported ISO 9660 logical block size");
		const uint8_t* root = descriptor + 156;
		if (root[0] < RecordHeaderSize + 1 || !(root[25] & Directory))
			throw io_error("Invalid ISO 9660 root directory record");
		m_root = readRecord(root, 0);
		checkDirectory(m_root);
	}

	// SUSP is announced by an "SP" entry in the root's "." record; Rock Ridge also records "PX" there.
	void findRockRidge()
	{
		uint8_t sector[SectorSize];
		const size_t available = std::min<uint64_t>(SectorSize, m_root.size());
		readExact(*m_reader, sector, available, m_root.extents.front().offset);
		if (available == 0 || sector[0] > available)
			return;
		// The entry is at the start of the system use field, or after the 14 bytes of CD-ROM XA.
		for (const size_t at : {RecordHeaderSize + 1, RecordHeaderSize + 15})
		{
			// "SP", length 7, version 1, BE EF, then how many bytes other records put before their entries.
			if (sector[0] < at + 7 || memcmp(sector + at, "SP\x07\x01\xbe\xef", 6) != 0)
				continue;
			const RockRidge root = readSystemUse(*m_reader, {sector + at, sector + sector[0]});
			if (!root.hasPermissions)
				return;
			m_rockRidge = true;
			m_skip = sector[at + 6];
			m_root.mode = S_IFDIR | root.permissions;
			return;
		}
	}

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
		if (node.unsupported)
			throw function_not_implemented_error(node.unsupported);
		if (node.size() > MaxDirectorySize)
			throw io_error("ISO 9660 directory too large");
		checkExtent(*m_reader, node.extents.front());
	}

	using Entries = std::map<std::string, Node>;

	// Every lookup walks the path, so parsed directories are kept.
	std::shared_ptr<const Entries> directoryAt(const Node& directory) const
	{
		checkDirectory(directory);
		const Extent extent = directory.extents.front();
		const std::lock_guard<std::mutex> lock(m_mutex);
		const auto found = m_cache.find({extent.offset, extent.size});
		if (found != m_cache.end())
			return found->second;
		size_t memory = DirectoryCost;
		const auto entries = std::make_shared<const Entries>(readDirectory(extent, memory));
		if (m_cached + memory > MaxDirectoryMemory)
		{
			m_cache.clear();
			m_cached = 0;
		}
		m_cache.emplace(std::make_pair(extent.offset, extent.size), entries);
		m_cached += memory;
		return entries;
	}

	Entries readDirectory(const Extent& extent, size_t& memory) const
	{
		Entries children;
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
					if (raw != section || node.directory() != file.directory())
						throw io_error("Incomplete multi-extent ISO 9660 file");
					file.extents.push_back(node.extents.front());
					if (node.unsupported)
						file.unsupported = node.unsupported;
				}
				else
					file = node;
				if (record[25] & MultiExtent)
				{
					if (file.directory())
						file.unsupported = "Multi-extent ISO 9660 directories are not supported";
					section = raw;
					continue;
				}
				section.clear();

				std::string name = m_joliet ? fromUCS2(identifier, identifierLength) :
						std::string(reinterpret_cast<const char*>(identifier), identifierLength);
				// Drop the version, and the dot of a primary name that has no extension.
				name.erase(std::min(name.find(';'), name.size()));
				if (!m_joliet && !name.empty() && name.back() == '.')
					name.pop_back();
				if (m_rockRidge && !applyRockRidge(record, name, file))
					continue;
				if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos ||
						name.find('\0') != std::string::npos)
					throw io_error("Invalid ISO 9660 file name");
				// Many records can share one continuation area, so the entries take more than the directory.
				memory += sizeof(Node) + name.size() + file.target.size() + file.extents.size() * sizeof(Extent);
				if (memory > MaxDirectoryMemory)
					throw io_error("ISO 9660 directory too large");
				// Versions of a file are recorded highest first, so the first one stays.
				children.emplace(name, std::move(file));
			}
		}
		if (!section.empty())
			throw io_error("Incomplete multi-extent ISO 9660 file");
		return children;
	}

	// False for a directory's old place, which is hidden.
	bool applyRockRidge(const uint8_t* record, std::string& name, Node& node) const
	{
		const size_t identifierEnd = RecordHeaderSize + record[32] + !(record[32] & 1);
		const size_t start = identifierEnd + m_skip;
		if (start >= record[0])
			return true;
		RockRidge entry = readSystemUse(*m_reader, {record + start, record + record[0]});
		if (entry.relocated)
			return false;
		if (!entry.name.empty())
			name = std::move(entry.name);
		if (entry.childBlock)
		{
			// The length of a relocated directory is in its own "." record.
			uint8_t self[RecordHeaderSize + 1];
			const uint64_t offset = uint64_t(entry.childBlock) * SectorSize;
			readExact(*m_reader, self, sizeof(self), offset);
			if (self[0] < sizeof(self))
				throw io_error("Invalid relocated ISO 9660 directory");
			node.mode = S_IFDIR | 0555;
			node.inode = offset;
			node.extents = {{offset, le32(self + 10)}};
		}
		if (entry.symlink)
		{
			node.mode = S_IFLNK | 0777;
			node.target = std::move(entry.target);
			node.extents.clear();
		}
		if (entry.compressed)
			node.unsupported = "zisofs compressed files are not supported";
		if (entry.hasPermissions)
			node.mode = (node.mode & S_IFMT) | entry.permissions;
		return true;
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
			const auto children = directoryAt(current);
			const auto found = children->find(path.substr(start, end - start));
			if (found == children->end())
				throw file_not_found_error(path);
			current = found->second;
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
	bool m_joliet = false, m_rockRidge = false;
	size_t m_skip = 0;
	mutable std::mutex m_mutex;
	mutable std::map<std::pair<uint64_t, uint64_t>, std::shared_ptr<const Entries>> m_cache;
	mutable size_t m_cached = 0;
};
}

std::shared_ptr<ReadOnlyVolume> openISO9660Volume(std::shared_ptr<Reader> reader)
{
	// The descriptors start at sector 16 and end with a terminator.
	uint8_t descriptor[SectorSize], primary[SectorSize], joliet[SectorSize];
	bool found = false, hasJoliet = false;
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
		else if (isJoliet(descriptor) && !hasJoliet)
		{
			memcpy(joliet, descriptor, SectorSize);
			hasJoliet = true;
		}
	}
	if (!found)
		throw io_error("ISO 9660 image without a primary volume descriptor");
	return std::make_shared<Volume>(std::move(reader), primary, hasJoliet ? joliet : nullptr);
}
