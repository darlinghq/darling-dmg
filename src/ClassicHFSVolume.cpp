// SPDX-License-Identifier: GPL-3.0-or-later

#include "ClassicHFSVolume.h"
#include "ClassicHFSStorage.h"
#include "HFSReadOnlyVolume.h"
#include "be.h"
#include "exceptions.h"
#include <algorithm>
#include <cstring>
#include <set>
#include <utility>
#include <unicode/uchar.h>
#include <unicode/ucnv.h>
#include <unicode/unistr.h>
#include <unicode/utf8.h>

namespace ClassicHFS
{
namespace
{
constexpr size_t MaxNameLength = 31;
constexpr uint32_t RootParentID = 1;
constexpr uint32_t RootID = 2;
const char ResourceSuffix[] = "#..namedfork#rsrc";
const char FinderInfoAttribute[] = "com.apple.FinderInfo";
const char ResourceForkAttribute[] = "com.apple.ResourceFork";

class RomanEncoding
{
public:
	RomanEncoding()
	{
		UErrorCode status = U_ZERO_ERROR;
		std::unique_ptr<UConverter, decltype(&ucnv_close)> converter(ucnv_open("macintosh", &status), ucnv_close);
		if (U_FAILURE(status))
			throw io_error("Cannot open the MacRoman converter");

		for (size_t byte = 0; byte < m_decode.size(); ++byte)
		{
			const char encoded = char(byte);
			const char* start = &encoded;
			const auto decoded = ucnv_getNextUChar(converter.get(), &start, start + 1, &status);
			if (U_FAILURE(status))
				throw io_error("Cannot decode the MacRoman character set");
			m_decode[byte] = decoded;
			m_encode.emplace(decoded, char(byte));
		}
		for (size_t byte = 0; byte < m_decode.size(); ++byte)
		{
			const auto lower = m_encode.find(u_tolower(m_decode[byte]));
			// QUIRK: Classic RelString keeps later Roman capitals distinct, as Apple documents in
			// https://preserve.mactech.com/articles/develop/issue_06/p72-79_Mac_Q_A.html.
			// Black-box hcopy lookups identified the byte ranges and the equivalence of both spaces.
			// ClassicHFSReadPathTest checks both rules against a generated classic volume.
			const bool separateCapital = byte == 0xd9 || (byte >= 0xe5 && byte <= 0xef) ||
					(byte >= 0xf1 && byte <= 0xf4);
			m_fold[byte] = !separateCapital && lower != m_encode.end() ? lower->second : char(byte);
		}
		m_fold[0xca] = ' ';
	}

	std::string decode(const std::string& bytes) const
	{
		icu::UnicodeString unicode;
		for (const unsigned char byte : bytes)
			unicode.append(m_decode[byte]);
		std::string utf8;
		unicode.toUTF8String(utf8);
		return utf8;
	}

	bool encodeComponent(const std::string& utf8, std::string& bytes) const
	{
		if (utf8.empty() || utf8.size() > 4 * MaxNameLength || utf8 == "." || utf8 == "..")
			return false;
		bytes.clear();
		const int32_t length = utf8.size();
		for (int32_t offset = 0; offset < length;)
		{
			UChar32 scalar;
			U8_NEXT(utf8.data(), offset, length, scalar);
			const auto encoded = m_encode.find(scalar == ':' ? '/' : scalar);
			if (scalar <= 0 || encoded == m_encode.end() || bytes.size() == MaxNameLength)
				return false;
			bytes.push_back(encoded->second);
		}
		return true;
	}

	std::string fold(std::string bytes) const
	{
		for (char& byte : bytes)
			byte = m_fold[uint8_t(byte)];
		return bytes;
	}

private:
	std::array<UChar32, 256> m_decode;
	std::array<char, 256> m_fold;
	std::map<UChar32, char> m_encode;
};

const RomanEncoding& roman()
{
	static const RomanEncoding encoding;
	return encoding;
}

template<typename T>
T fromBigEndian(const uint8_t* bytes)
{
	T encoded;
	std::memcpy(&encoded, bytes, sizeof(encoded));
	return be(encoded);
}

uint32_t catalogParentID(Bytes key)
{
	if (key.size < 6)
		throw io_error("Short classic HFS catalog key");
	return fromBigEndian<uint32_t>(key.data + 1);
}

ForkInfo readFork(const uint8_t* sizes, const uint8_t* extents)
{
	ForkInfo fork{};
	fork.logicalSize = fromBigEndian<uint32_t>(sizes);
	fork.physicalSize = fromBigEndian<uint32_t>(sizes + 4);
	for (size_t i = 0; i < fork.extents.size(); ++i)
	{
		fork.extents[i] = {fromBigEndian<uint16_t>(extents), fromBigEndian<uint16_t>(extents + 2)};
		extents += 4;
	}
	return fork;
}

struct Entry
{
	uint32_t cnid = 0;
	uint32_t created = 0;
	uint32_t modified = 0;
	bool directory = false;
	std::array<uint8_t, 32> finderInfo{};
	ForkInfo dataFork{};
	ForkInfo resourceFork{};

	bool hasFinderInfo() const
	{
		return std::any_of(finderInfo.begin(), finderInfo.end(), [](uint8_t byte) { return byte != 0; });
	}

	const ForkInfo& fork(bool resource) const { return resource ? resourceFork : dataFork; }
};

bool readEntry(Bytes key, Bytes data, std::string& name, Entry& entry)
{
	if (key.size < 6 || key.data[5] > MaxNameLength || 6 + size_t(key.data[5]) > key.size || data.size < 2)
		throw io_error("Invalid classic HFS catalog record");

	// These byte offsets describe the packed CatDataRec variants in Inside Macintosh: Files.
	const uint8_t* record = data.data;
	switch (record[0])
	{
		case 1:
			if (data.size < 70)
				throw io_error("Short classic HFS catalog directory record");
			entry.directory = true;
			entry.cnid = fromBigEndian<uint32_t>(record + 6);
			entry.created = fromBigEndian<uint32_t>(record + 10);
			entry.modified = fromBigEndian<uint32_t>(record + 14);
			std::copy_n(record + 22, entry.finderInfo.size(), entry.finderInfo.begin());
			break;
		case 2:
			if (data.size < 102)
				throw io_error("Short classic HFS catalog file record");
			entry.cnid = fromBigEndian<uint32_t>(record + 20);
			entry.created = fromBigEndian<uint32_t>(record + 44);
			entry.modified = fromBigEndian<uint32_t>(record + 48);
			std::copy_n(record + 4, 16, entry.finderInfo.begin());
			std::copy_n(record + 56, 16, entry.finderInfo.begin() + 16);
			entry.dataFork = readFork(record + 26, record + 74);
			entry.resourceFork = readFork(record + 36, record + 86);
			break;
		case 3:
		case 4:
			if (data.size < 15 || record[14] > MaxNameLength || 15 + size_t(record[14]) > data.size)
				throw io_error("Invalid classic HFS catalog thread record");
			return false;
		default:
			throw io_error("Unknown classic HFS catalog record type");
	}
	if (!entry.cnid || !key.data[5])
		throw io_error("Classic HFS catalog entry has no ID or name");
	name.assign(reinterpret_cast<const char*>(key.data + 6), key.data[5]);
	return true;
}

bool isPathName(const std::string& name)
{
	return name != "." && name != ".." && name.find('\0') == std::string::npos &&
			name.find(':') == std::string::npos;
}

std::string displayName(const std::string& name)
{
	std::string visible = roman().decode(name);
	std::replace(visible.begin(), visible.end(), '/', ':');
	return visible;
}

struct ResolvedEntry
{
	Entry entry;
	bool resource;
};

time_t toUnixTime(uint32_t wallClock)
{
	// HFS stores a local wall clock without a time zone. Interpret it as UTC.
	return wallClock ? static_cast<time_t>(int64_t(wallClock) - 2082844800LL) : 0;
}

struct stat entryStat(const Entry& entry, bool resource)
{
	struct stat result{};
	result.st_ino = entry.cnid;
	result.st_mode = entry.directory ? S_IFDIR | 0555 : S_IFREG | 0444;
	result.st_nlink = entry.directory ? 2 : 1;
	result.st_blksize = 512;
	result.st_atime = result.st_mtime = result.st_ctime = toUnixTime(entry.modified);
#if defined(__APPLE__) && !defined(DARLING)
	result.st_birthtime = toUnixTime(entry.created);
#endif
	if (!entry.directory)
	{
		const auto& fork = entry.fork(resource);
		result.st_size = fork.logicalSize;
		result.st_blocks = (uint64_t(fork.physicalSize) + 511) / 512;
	}
	return result;
}

class Volume final : public HFSReadOnlyVolume
{
public:
	explicit Volume(std::shared_ptr<Reader> reader)
		: m_storage(std::move(reader)), m_catalog(m_storage.catalogReader()),
		  m_name(roman().decode(m_storage.volumeNameBytes()))
	{
		visitEntries(RootParentID, [&](const std::string&, const Entry& entry) {
			if (entry.cnid == RootID)
			{
				if (m_root.cnid || !entry.directory)
					throw io_error("Invalid classic HFS root catalog entry");
				m_root = entry;
			}
		});
		if (!m_root.cnid)
			throw io_error("Missing classic HFS root directory");
	}

	const char* filesystemKind() const override { return "hfs"; }
	std::string volumeName() override { return m_name; }
	uint32_t blockSize() const override { return m_storage.blockSize(); }
	void usage(uint64_t& totalBytes, uint64_t& freeBytes) const override
	{
		totalBytes = uint64_t(m_storage.totalBlocks()) * blockSize();
		freeBytes = uint64_t(m_storage.freeBlocks()) * blockSize();
	}

	struct stat statPath(const std::string& path) override
	{
		const auto found = resolve(path);
		return entryStat(found.entry, found.resource);
	}

	std::map<std::string, struct stat> listDirectory(const std::string& path) override
	{
		const auto dir = resolve(path).entry;
		if (!dir.directory)
			throw not_a_directory_error(path);

		std::map<std::string, struct stat> output;
		std::set<std::string> realNames;
		std::map<std::string, struct stat> resources;
		visitEntries(dir.cnid, [&](const std::string& name, const Entry& entry) {
			if (!isPathName(name))
				return;
			if (!output.emplace(displayName(name), entryStat(entry, false)).second)
				throw io_error("Duplicate classic HFS catalog name");
			realNames.insert(roman().fold(name));
			if (entry.resourceFork.logicalSize)
				resources.emplace(name, entryStat(entry, true));
		});
		for (const auto& entry : resources)
		{
			if (!realNames.count(roman().fold(entry.first + ResourceSuffix)))
				output.emplace(displayName(entry.first) + ResourceSuffix, entry.second);
		}
		return output;
	}

	std::shared_ptr<Reader> openPath(const std::string& path) override
	{
		const auto found = resolve(path);
		if (found.entry.directory)
			throw is_a_directory_error(path);
		return m_storage.openFork(found.entry.cnid, found.resource, found.entry.fork(found.resource));
	}

	std::vector<std::string> listXattr(const std::string& path) override
	{
		const auto entry = resolve(path).entry;
		std::vector<std::string> names;
		if (entry.hasFinderInfo())
			names.emplace_back(FinderInfoAttribute);
		if (entry.resourceFork.logicalSize && entry.resourceFork.logicalSize <= MaxResourceXattr)
			names.emplace_back(ResourceForkAttribute);
		return names;
	}

	std::vector<uint8_t> getXattr(const std::string& path, const std::string& name) override
	{
		const auto entry = resolve(path).entry;
		if (name == FinderInfoAttribute && entry.hasFinderInfo())
			return {entry.finderInfo.begin(), entry.finderInfo.end()};
		if (name != ResourceForkAttribute || !entry.resourceFork.logicalSize)
			throw attribute_not_found_error();
		const auto reader = m_storage.openFork(entry.cnid, true, entry.resourceFork);
		return readResourceForkXattr(path, reader);
	}

private:
	std::shared_ptr<Reader> resourceFork(const std::string& path) override
	{
		const auto found = resolve(path);
		if (found.resource || found.entry.directory || !found.entry.resourceFork.logicalSize)
			return nullptr;
		return m_storage.openFork(found.entry.cnid, true, found.entry.resourceFork);
	}

	template<typename Visitor>
	void visitEntries(uint32_t parent, const Visitor& visit) const
	{
		m_catalog.visitPrefix(parent, catalogParentID, [&](Bytes key, Bytes data) {
			Entry entry;
			std::string name;
			if (readEntry(key, data, name, entry))
				visit(name, entry);
			return true;
		});
	}

	bool findChild(uint32_t parent, const std::string& component, Entry& found) const
	{
		std::string diskName;
		if (!roman().encodeComponent(component, diskName))
			return false;
		const std::string wanted = roman().fold(diskName);
		Entry exact;
		Entry folded;
		bool ambiguous = false;
		visitEntries(parent, [&](const std::string& name, const Entry& entry) {
			if (!isPathName(name))
				return;
			if (name == diskName)
			{
				if (exact.cnid)
					throw io_error("Duplicate classic HFS catalog name");
				exact = entry;
			}
			else if (roman().fold(name) == wanted)
			{
				ambiguous = folded.cnid != 0;
				folded = entry;
			}
		});
		if (!exact.cnid && ambiguous)
			throw io_error("Ambiguous classic HFS catalog name");
		found = exact.cnid ? exact : folded;
		return found.cnid != 0;
	}

	ResolvedEntry resolve(const std::string& path) const
	{
		if (path.empty() || path.front() != '/')
			throw file_not_found_error(path);
		Entry current = m_root;
		for (size_t start = path.find_first_not_of('/'); start != std::string::npos;)
		{
			if (!current.directory)
				throw not_a_directory_error(path);
			const size_t end = path.find('/', start);
			const std::string component = path.substr(start, end - start);
			Entry next;
			if (!findChild(current.cnid, component, next))
			{
				const size_t suffixLength = sizeof(ResourceSuffix) - 1;
				if (component.size() > suffixLength &&
						component.compare(component.size() - suffixLength, suffixLength, ResourceSuffix) == 0 &&
						findChild(current.cnid, component.substr(0, component.size() - suffixLength), next) &&
						next.resourceFork.logicalSize)
				{
					if (end != std::string::npos)
						throw not_a_directory_error(path);
					return {next, true};
				}
				throw file_not_found_error(path);
			}
			current = next;
			start = end == std::string::npos ? end : path.find_first_not_of('/', end);
		}
		if (path.back() == '/' && !current.directory)
			throw not_a_directory_error(path);
		return {current, false};
	}

	Storage m_storage;
	BTree m_catalog;
	std::string m_name;
	Entry m_root;
};
}
}

std::shared_ptr<ReadOnlyVolume> openClassicHFSVolume(std::shared_ptr<Reader> reader)
{
	return std::make_shared<ClassicHFS::Volume>(std::move(reader));
}
