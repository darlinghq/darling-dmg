// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "MFSVolume.h"
#include "HFSReadOnlyVolume.h"
#include "MFSStorage.h"
#include "MacRoman.h"
#include "exceptions.h"
#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <utility>

namespace MFS
{
namespace
{
constexpr uint32_t RootID = 2;
constexpr size_t MaximumComponentLength = 255;
const char ResourceSuffix[] = "#..namedfork#rsrc";
const char FinderInfoAttribute[] = "com.apple.FinderInfo";
const char ResourceForkAttribute[] = "com.apple.ResourceFork";

time_t toUnixTime(uint32_t wallClock)
{
	// Like classic HFS, MFS stores a local wall clock without a time zone. Interpret it as UTC.
	return wallClock ? static_cast<time_t>(int64_t(wallClock) - 2082844800LL) : 0;
}

std::string decodedName(const std::string& bytes)
{
	std::string name = MacRoman::instance().decode(bytes);
	std::replace(name.begin(), name.end(), '/', ':');
	std::replace(name.begin(), name.end(), '\0', '?');
	return name;
}

void truncateUTF8(std::string& text, size_t maximum)
{
	if (text.size() <= maximum)
		return;
	size_t boundary = maximum;
	while (boundary > 0 && (uint8_t(text[boundary]) & 0xc0) == 0x80)
		--boundary;
	text.resize(boundary);
}

struct ResolvedEntry
{
	const Entry* entry = nullptr;
	bool resource = false;
	bool root = false;
};

struct stat fileStat(const Entry& entry, bool resource)
{
	struct stat result{};
	result.st_ino = entry.inode;
	result.st_mode = S_IFREG | 0444;
	result.st_nlink = 1;
	result.st_blksize = 512;
	result.st_atime = result.st_mtime = result.st_ctime = toUnixTime(entry.modified);
#ifdef __APPLE__
	result.st_birthtime = toUnixTime(entry.created);
#endif
	const ForkInfo& fork = entry.fork(resource);
	result.st_size = fork.logicalSize;
	result.st_blocks = (uint64_t(fork.physicalSize) + 511) / 512;
	return result;
}

class Volume final : public HFSReadOnlyVolume
{
public:
	explicit Volume(std::shared_ptr<Reader> reader)
		: m_storage(std::move(reader)), m_name(MacRoman::instance().decode(m_storage.volumeNameBytes()))
	{
		std::set<std::string> used;
		m_names.reserve(m_storage.entries().size());
		for (size_t index = 0; index < m_storage.entries().size(); ++index)
		{
			const Entry& entry = m_storage.entries()[index];
			std::string name = decodedName(entry.nameBytes);
			const size_t maximum = entry.resourceFork.logicalSize ?
				MaximumComponentLength - (sizeof(ResourceSuffix) - 1) : MaximumComponentLength;
			const bool plain = !name.empty() && name != "." && name != ".." && name.size() <= maximum &&
					!used.count(name);
			if (!plain)
			{
				const std::string suffix = "~" + std::to_string(entry.fileID);
				truncateUTF8(name, maximum - suffix.size());
				name += suffix;
				for (unsigned discriminator = 2; used.count(name); ++discriminator)
				{
					const std::string extra = "-" + std::to_string(discriminator);
					std::string base = name;
					truncateUTF8(base, maximum - extra.size());
					name = base + extra;
				}
			}
			used.insert(name);
			m_byName.emplace(name, index);
			m_names.push_back(std::move(name));
		}
	}

	const char* filesystemKind() const override { return "hfs"; }
	std::string volumeName() override { return m_name; }
	uint32_t blockSize() const override { return m_storage.blockSize(); }
	void usage(uint64_t& totalBytes, uint64_t& freeBytes) const override
	{
		totalBytes = uint64_t(m_storage.totalBlocks()) * blockSize();
		freeBytes = uint64_t(m_storage.freeBlocks()) * blockSize();
	}
	bool itemCounts(uint32_t& files, uint32_t& folders) const override
	{
		// MFS has no folders
		files = m_storage.fileCount();
		folders = 0;
		return true;
	}

	std::map<std::string, struct stat> listDirectory(const std::string& path) override
	{
		const ResolvedEntry found = resolve(path);
		if (!found.root)
			throw not_a_directory_error(path);

		std::map<std::string, struct stat> output;
		for (size_t index = 0; index < m_storage.entries().size(); ++index)
			output.emplace(m_names[index], fileStat(m_storage.entries()[index], false));
		for (size_t index = 0; index < m_storage.entries().size(); ++index)
		{
			const Entry& entry = m_storage.entries()[index];
			if (entry.resourceFork.logicalSize && !m_byName.count(m_names[index] + ResourceSuffix))
				output.emplace(m_names[index] + ResourceSuffix, fileStat(entry, true));
		}
		return output;
	}

	std::vector<std::string> listXattr(const std::string& path) override
	{
		const ResolvedEntry found = resolve(path);
		std::vector<std::string> names;
		if (found.root)
			return names;
		if (found.entry->hasFinderInfo())
			names.emplace_back(FinderInfoAttribute);
		if (found.entry->resourceFork.logicalSize && found.entry->resourceFork.logicalSize <= MaxResourceXattr)
			names.emplace_back(ResourceForkAttribute);
		return names;
	}

	std::vector<uint8_t> getXattr(const std::string& path, const std::string& name) override
	{
		const ResolvedEntry found = resolve(path);
		if (found.root)
			throw attribute_not_found_error();
		if (name == FinderInfoAttribute && found.entry->hasFinderInfo())
			return {found.entry->finderInfo.begin(), found.entry->finderInfo.end()};
		if (name != ResourceForkAttribute || !found.entry->resourceFork.logicalSize)
			throw attribute_not_found_error();
		return readResourceForkXattr(path, m_storage.openFork(found.entry->resourceFork));
	}

private:
	struct stat statPath(const std::string& path) override
	{
		const ResolvedEntry found = resolve(path);
		if (!found.root)
			return fileStat(*found.entry, found.resource);
		struct stat result{};
		result.st_ino = RootID;
		result.st_mode = S_IFDIR | 0555;
		result.st_nlink = 2;
		result.st_blksize = 512;
		const uint32_t modified = m_storage.backedUp() ? m_storage.backedUp() : m_storage.created();
		result.st_atime = result.st_mtime = result.st_ctime = toUnixTime(modified);
#ifdef __APPLE__
		result.st_birthtime = toUnixTime(m_storage.created());
#endif
		return result;
	}

	std::shared_ptr<Reader> openPath(const std::string& path) override
	{
		const ResolvedEntry found = resolve(path);
		if (found.root)
			throw is_a_directory_error(path);
		return m_storage.openFork(found.entry->fork(found.resource));
	}

	std::shared_ptr<Reader> resourceFork(const std::string& path) override
	{
		const ResolvedEntry found = resolve(path);
		if (found.root || found.resource || !found.entry->resourceFork.logicalSize)
			return nullptr;
		return m_storage.openFork(found.entry->resourceFork);
	}

	const Entry* findEntry(const std::string& component) const
	{
		const auto exact = m_byName.find(component);
		if (exact != m_byName.end())
			return &m_storage.entries()[exact->second];

		std::string encoded;
		if (!MacRoman::instance().encodeComponent(component, 255, encoded))
			return nullptr;
		const std::string wanted = MacRoman::instance().fold(encoded);
		const Entry* result = nullptr;
		for (size_t index = 0; index < m_storage.entries().size(); ++index)
		{
			const Entry& entry = m_storage.entries()[index];
			if (m_names[index] != decodedName(entry.nameBytes) ||
					MacRoman::instance().fold(entry.nameBytes) != wanted)
				continue;
			if (result)
				throw io_error("Ambiguous MFS file name");
			result = &entry;
		}
		return result;
	}

	ResolvedEntry resolve(const std::string& path) const
	{
		if (path.empty() || path.front() != '/')
			throw file_not_found_error(path);
		const size_t start = path.find_first_not_of('/');
		if (start == std::string::npos)
			return {nullptr, false, true};
		const size_t end = path.find('/', start);
		const std::string component = path.substr(start, end - start);
		const Entry* entry = findEntry(component);
		bool resource = false;
		if (!entry)
		{
			const size_t suffixLength = sizeof(ResourceSuffix) - 1;
			if (component.size() > suffixLength &&
					component.compare(component.size() - suffixLength, suffixLength, ResourceSuffix) == 0)
			{
				entry = findEntry(component.substr(0, component.size() - suffixLength));
				resource = entry && entry->resourceFork.logicalSize;
			}
		}
		if (!entry || (!resource && !m_byName.count(component) && component.size() > MaximumComponentLength))
			throw file_not_found_error(path);
		if (end != std::string::npos)
			throw not_a_directory_error(path);
		return {entry, resource, false};
	}

	Storage m_storage;
	std::string m_name;
	std::vector<std::string> m_names;
	std::map<std::string, size_t> m_byName;
};
}
}

std::shared_ptr<ReadOnlyVolume> openMFSVolume(std::shared_ptr<Reader> reader)
{
	return std::make_shared<MFS::Volume>(std::move(reader));
}
