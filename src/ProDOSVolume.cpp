// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "ProDOSVolume.h"
#include "HFSReadOnlyVolume.h"
#include "ProDOSStorage.h"
#include "exceptions.h"
#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <set>
#include <utility>

namespace ProDOS
{
namespace
{
constexpr uint16_t RootBlock = 2;
const char ResourceSuffix[] = "#..namedfork#rsrc";
const char FinderInfoAttribute[] = "com.apple.FinderInfo";
const char ResourceForkAttribute[] = "com.apple.ResourceFork";

time_t prodosTime(uint16_t date, uint16_t time)
{
	if (!date && !time)
		return 0;
	const unsigned storedYear = date >> 9;
	if (storedYear > 99)
		return 0;
	const unsigned year = storedYear <= 39 ? 2000 + storedYear : 1900 + storedYear;
	const unsigned month = date >> 5 & 15;
	const unsigned day = date & 31;
	const unsigned hour = time >> 8 & 31;
	const unsigned minute = time & 63;
	static const unsigned monthDays[] = { 0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
	if (!month || month > 12 || !day || hour > 23 || minute > 59)
		return 0;
	unsigned maximum = monthDays[month];
	if (month == 2 && (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)))
		++maximum;
	if (day > maximum)
		return 0;
	struct tm value{};
	value.tm_year = year - 1900;
	value.tm_mon = month - 1;
	value.tm_mday = day;
	value.tm_hour = hour;
	value.tm_min = minute;
	return timegm(&value);
}

std::string folded(std::string text)
{
	for (char& c : text)
	{
		if (c >= 'a' && c <= 'z')
			c -= 'a' - 'A';
	}
	return text;
}

uint64_t inodeFor(const Entry& entry)
{
	if (entry.keyBlock)
		return entry.keyBlock;
	// Empty files have no key block; their directory location is the only stable on-disk identity.
	return (uint64_t(1) << 32) | uint64_t(entry.headerBlock) << 16 | entry.slot;
}

// The access byte of ProDOS (Apple IIGS ProDOS 16 Reference, call CREATE): bit 0 is read-enable and bit 1 write-enable, which a locked file
// doesn't have.
// The volume is mounted read-only all the same; the write permission is for copies.
mode_t permissions(uint8_t access, bool executable)
{
	mode_t mode = 0;
	if (access & 1)
		mode |= executable ? 0555 : 0444;
	if (access & 2)
		mode |= S_IWUSR;
	return mode;
}

struct stat entryStat(const Entry& entry, bool resource)
{
	struct stat result{};
	result.st_ino = inodeFor(entry);
	result.st_blksize = 512;
	result.st_nlink = entry.isDirectory() ? 2 : 1;
	result.st_mode = entry.isDirectory() ? S_IFDIR : S_IFREG;
	// S16, an application of GS/OS (GS/OS Reference, table F-1): a copy can be started by its path
	result.st_mode |= permissions(entry.access, entry.isDirectory() || (entry.fileType == 0xb3 && !resource));
	const ForkInfo& fork = resource ? entry.resourceFork : entry.dataFork;
	if (!entry.isDirectory())
	{
		result.st_size = fork.eof;
		result.st_blocks = fork.blocksUsed;
	}
	result.st_atime = result.st_mtime = prodosTime(entry.modifiedDate, entry.modifiedTime);
	result.st_ctime = result.st_mtime;
#if defined(__APPLE__) && !defined(DARLING)
	result.st_birthtime = prodosTime(entry.createdDate, entry.createdTime);
#endif
	return result;
}

std::array<uint8_t, 32> mappedFinderInfo(const Entry& entry)
{
	// Without a stored record it is all zero.
	std::array<uint8_t, 32> output = entry.finderInfo;
	// GS/OS Reference, tables 15-1 and 15-2: creator 'pdos'; TXT and SYS have named types, all others use p+type+aux.
	// The named types say nothing of the auxiliary type and are read back as 0. The tables leave it out for SYS, S16 and
	// SRC; the general form keeps it, and table 15-2 reads that form for every type.
	if (entry.fileType == 0x04 && !entry.auxiliaryType)
		std::copy_n(reinterpret_cast<const uint8_t*>("TEXT"), 4, output.begin());
	else if (entry.fileType == 0xff && !entry.auxiliaryType)
		std::copy_n(reinterpret_cast<const uint8_t*>("PSYS"), 4, output.begin());
	else
	{
		output[0] = 'p';
		output[1] = entry.fileType;
		output[2] = entry.auxiliaryType >> 8;
		output[3] = entry.auxiliaryType;
	}
	std::copy_n(reinterpret_cast<const uint8_t*>("pdos"), 4, output.begin() + 4);
	return output;
}

std::array<uint8_t, 32> finderInfo(const Entry& entry)
{
	// A stored type with the creator 'pdos' was made from the ProDOS type, which the directory has exactly. A file can
	// also have only the second record, without a type.
	static const uint8_t none[8] = {};
	const uint8_t* const type = entry.finderInfo.data();
	if (std::memcmp(type, none, sizeof(none)) == 0 || std::memcmp(type + 4, "pdos", 4) == 0)
		return mappedFinderInfo(entry);
	return entry.finderInfo;
}

struct Resolved
{
	Entry entry;
	bool root = false;
	bool resource = false;

	Resolved(const Entry& value, bool isRoot, bool isResource)
		: entry(value), root(isRoot), resource(isResource) {}
};

class Volume final : public HFSReadOnlyVolume
{
public:
	explicit Volume(std::shared_ptr<Reader> reader) : m_storage(std::move(reader))
	{
		// Parse the root now so a looping or malformed volume directory never opens successfully.
		m_storage.readDirectory(RootBlock);
	}

	const char* filesystemKind() const override { return "prodos"; }
	std::string volumeName() override { return m_storage.volumeName(); }
	uint32_t blockSize() const override { return 512; }
	void usage(uint64_t& totalBytes, uint64_t& freeBytes) const override
	{
		totalBytes = uint64_t(m_storage.totalBlocks()) * 512;
		freeBytes = uint64_t(m_storage.freeBlocks()) * 512;
	}

	std::map<std::string, struct stat> listDirectory(const std::string& path) override
	{
		const Directory directory = namedDirectory(resolveDirectory(path));
		std::map<std::string, struct stat> output;
		for (const Entry& entry : directory.entries)
			output.emplace(entry.name, entryStat(entry, false));
		for (const Entry& entry : directory.entries)
		{
			if (!entry.forkError.empty() || !entry.resourceFork.eof)
				continue;
			const std::string forkName = entry.name + ResourceSuffix;
			if (!output.count(forkName))
				output.emplace(forkName, entryStat(entry, true));
		}
		return output;
	}

	std::vector<std::string> listXattr(const std::string& path) override
	{
		const Resolved found = resolve(path);
		if (found.root || found.entry.isDirectory())
			return {};
		std::vector<std::string> output{FinderInfoAttribute};
		if (found.entry.forkError.empty() && found.entry.resourceFork.eof &&
			found.entry.resourceFork.eof <= MaxResourceXattr)
			output.emplace_back(ResourceForkAttribute);
		return output;
	}

	std::vector<uint8_t> getXattr(const std::string& path, const std::string& name) override
	{
		const Resolved found = resolve(path);
		if (found.root || found.entry.isDirectory())
			throw attribute_not_found_error();
		if (name == FinderInfoAttribute)
		{
			const auto finder = finderInfo(found.entry);
			return {finder.begin(), finder.end()};
		}
		if (name != ResourceForkAttribute)
			throw attribute_not_found_error();
		if (!found.entry.forkError.empty())
			throw io_error(found.entry.forkError);
		return readResourceForkXattr(path, m_storage.openFork(found.entry.resourceFork));
	}

private:
	Directory namedDirectory(uint16_t key) const
	{
		Directory directory = m_storage.readDirectory(key);
		std::set<std::string> used;
		for (Entry& entry : directory.entries)
		{
			entry.headerBlock = key;
			std::string base = entry.name;
			if (!used.insert(entry.name).second)
			{
				const std::string suffix = "~" + std::to_string(entry.slot);
				if (base.size() + suffix.size() > 255)
					base.resize(255 - suffix.size());
				entry.name = base + suffix;
				for (unsigned discriminator = 2; !used.insert(entry.name).second; ++discriminator)
					entry.name = base + suffix + "-" + std::to_string(discriminator);
			}
		}
		return directory;
	}

	const Entry* findEntry(const Directory& directory, const std::string& component) const
	{
		for (const Entry& entry : directory.entries)
		{
			if (entry.name == component)
				return &entry;
		}
		const std::string wanted = folded(component);
		const Entry* found = nullptr;
		for (const Entry& entry : directory.entries)
		{
			if (folded(entry.name) != wanted && folded(entry.storedName) != wanted)
				continue;
			if (found)
				throw io_error("Ambiguous ProDOS file name");
			found = &entry;
		}
		return found;
	}

	Resolved resolve(const std::string& path) const
	{
		if (path.empty() || path.front() != '/')
			throw file_not_found_error(path);
		size_t start = path.find_first_not_of('/');
		if (start == std::string::npos)
			return {Entry(), true, false};

		uint16_t directoryKey = RootBlock;
		std::set<uint16_t> ancestors{RootBlock};
		for (;;)
		{
			const size_t end = path.find('/', start);
			std::string component = path.substr(start, end - start);
			bool resource = false;
			if (end == std::string::npos && component.size() > sizeof(ResourceSuffix) - 1 &&
				component.compare(component.size() - (sizeof(ResourceSuffix) - 1),
					sizeof(ResourceSuffix) - 1, ResourceSuffix) == 0)
			{
				component.resize(component.size() - (sizeof(ResourceSuffix) - 1));
				resource = true;
			}
			const Directory directory = namedDirectory(directoryKey);
			const Entry* entry = findEntry(directory, component);
			if (!entry)
				throw file_not_found_error(path);
			if (end == std::string::npos)
			{
				if (resource && (!entry->forkError.empty() || !entry->resourceFork.eof))
					throw file_not_found_error(path);
				return {*entry, false, resource};
			}
			if (!entry->isDirectory())
				throw not_a_directory_error(path);
			if (!entry->keyBlock || ancestors.count(entry->keyBlock))
				throw io_error("Loop between ProDOS directories");
			ancestors.insert(entry->keyBlock);
			directoryKey = entry->keyBlock;
			start = path.find_first_not_of('/', end);
			if (start == std::string::npos)
				return {*entry, false, false};
		}
	}

	uint16_t resolveDirectory(const std::string& path) const
	{
		const Resolved found = resolve(path);
		if (found.root)
			return RootBlock;
		if (!found.entry.isDirectory() || found.resource)
			throw not_a_directory_error(path);
		if (found.entry.keyBlock == found.entry.headerBlock)
			throw io_error("Loop between ProDOS directories");
		return found.entry.keyBlock;
	}

	struct stat statPath(const std::string& path) override
	{
		const Resolved found = resolve(path);
		if (!found.root)
			return entryStat(found.entry, found.resource);
		struct stat result{};
		result.st_ino = RootBlock;
		result.st_mode = S_IFDIR | permissions(m_storage.access(), true);
		result.st_nlink = 2;
		result.st_blksize = 512;
		result.st_atime = result.st_mtime = result.st_ctime =
			prodosTime(m_storage.createdDate(), m_storage.createdTime());
#if defined(__APPLE__) && !defined(DARLING)
		result.st_birthtime = result.st_mtime;
#endif
		return result;
	}

	std::shared_ptr<Reader> openPath(const std::string& path) override
	{
		const Resolved found = resolve(path);
		if (found.root || found.entry.isDirectory())
			throw is_a_directory_error(path);
		if (!found.entry.forkError.empty())
			throw io_error(found.entry.forkError);
		return m_storage.openFork(found.resource ? found.entry.resourceFork : found.entry.dataFork);
	}

	std::shared_ptr<Reader> resourceFork(const std::string& path) override
	{
		const Resolved found = resolve(path);
		if (found.root || found.resource || found.entry.isDirectory() ||
			!found.entry.forkError.empty() || !found.entry.resourceFork.eof)
			return nullptr;
		return m_storage.openFork(found.entry.resourceFork);
	}

	Storage m_storage;
};
}
}

std::shared_ptr<ReadOnlyVolume> openProDOSVolume(std::shared_ptr<Reader> reader)
{
	return std::make_shared<ProDOS::Volume>(std::move(reader));
}
