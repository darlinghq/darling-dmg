// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "HFSWriteVolume.h"
#include "DMGDisk.h"
#include "FileReader.h"
#include "HFSWriteTree.h"
#include "HFSFreeSpace.h"
#include "unichar.h"
#include "be.h"
#include <unicode/unorm2.h>
#include <unicode/unorm.h>
#include <unicode/ustring.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <ctime>
#include <limits>
#include <mutex>
#include <set>
#include <thread>

using namespace HFSWrite;

void getXattrFinderInfo(const HFSPlusCatalogFileOrFolder& entry, uint8_t bytes[32]);

namespace
{
constexpr uint32_t Unmounted = 0x100, Inconsistent = 0x800, Journaled = 0x2000, Locked = 0x8080;
constexpr uint16_t HasThread = 2, HasAttributes = 4, HasFolderCount = 0x10;
constexpr uint32_t MacEpoch = 2082844800;
constexpr uint32_t MinLength = 1024 * 1024;
constexpr uint32_t MaxBitmapBytes = 128 * 1024 * 1024;
constexpr unsigned InlineLimit = 3500;
constexpr size_t MaxForkExtents = 262144;
constexpr char FinderInfo[] = "com.apple.FinderInfo", ResourceFork[] = "com.apple.ResourceFork";
const std::string PrivateName("\0\0\0\0HFS+ Private Data", 21);

[[noreturn]] void error(int code, const char* message)
{
	throw StorageError(code, message);
}

uint32_t diskTime(time_t value)
{
	if (value < -int64_t(MacEpoch) || value > int64_t(UINT32_MAX) - MacEpoch)
		error(EOVERFLOW, "Date outside the HFS+ timestamp range");
	return be(uint32_t(int64_t(value) + MacEpoch));
}

uint32_t now() { return diskTime(std::time(nullptr)); }
time_t unixTime(uint32_t value) { return int64_t(be(value)) - MacEpoch; }

uint64_t divideUp(uint64_t n, uint64_t d)
{
	return n / d + (n % d != 0);
}

template<class T> Bytes encode(const T& value)
{
	Bytes data(sizeof(T));
	memcpy(data.data(), &value, sizeof(value));
	return data;
}

template<class T> T decode(const Bytes& data, size_t offset = 0)
{
	check(offset <= data.size() && sizeof(T) <= data.size() - offset, "Short HFS+ record");
	T value;
	memcpy(&value, data.data() + offset, sizeof(value));
	return value;
}

using Name = std::vector<uint16_t>;

Name utf16(const std::string& name, size_t limit, bool decompose)
{
	if (name.size() > 4 * limit)
		error(ENAMETOOLONG, "HFS+ name is too long");
	if (std::all_of(name.begin(), name.end(), [](unsigned char ch) { return ch < 0x80; }))
	{
		if (name.size() > limit)
			error(ENAMETOOLONG, "HFS+ name is too long");
		return Name(name.begin(), name.end());
	}
	std::vector<UChar> input(name.size() + 1);
	UErrorCode status = U_ZERO_ERROR;
	int32_t length;
	u_strFromUTF8(input.data(), input.size(), &length, name.data(), name.size(), &status);
	if (U_FAILURE(status))
		error(EILSEQ, "Invalid UTF-8 name");
	input.resize(length);
	Name result;
	if (!decompose)
		result.assign(input.begin(), input.end());
	else
	{
		// TN1150. Segments exempt from decomposition are also canonical ordering boundaries.
		auto exempt = [&](size_t i) {
			return (input[i] >= 0x2000 && input[i] <= 0x2fff) ||
				(input[i] >= 0xf900 && input[i] <= 0xfaff) ||
				(input[i] == 0xd87e && i + 1 < input.size() && input[i + 1] <= 0xddff);
		};
		for (size_t i = 0; i < input.size();)
		{
			if (exempt(i))
			{
				const bool pair = input[i] == 0xd87e;
				result.push_back(input[i++]);
				if (pair)
					result.push_back(input[i++]);
				continue;
			}
			size_t end = i + 1;
			while (end < input.size() && !exempt(end))
				++end;
			std::vector<UChar> segment(limit + 1);
			status = U_ZERO_ERROR;
			const int32_t n = unorm_normalize(input.data() + i, end - i, UNORM_NFD, UNORM_UNICODE_3_2,
				segment.data(), segment.size(), &status);
			if (status == U_BUFFER_OVERFLOW_ERROR)
				error(ENAMETOOLONG, "Decomposed HFS+ name is too long");
			if (U_FAILURE(status))
				error(EILSEQ, "Cannot decompose HFS+ name");
			result.insert(result.end(), segment.begin(), segment.begin() + n);
			i = end;
		}
	}
	if (result.size() > limit)
		error(ENAMETOOLONG, "HFS+ name is too long");
	return result;
}

Name leafName(std::string name)
{
	if (name.empty() || name.find('\0') != std::string::npos)
		error(EINVAL, "Invalid HFS+ name");
	std::replace(name.begin(), name.end(), ':', '/');
	return utf16(name, 255, true);
}

std::string utf8(const Bytes& key, size_t at, bool mapSlash)
{
	const uint16_t count = get16(key, at);
	check(key.size() == at + 2 + count * 2U, "Invalid HFS+ name length");
	std::vector<UChar> units(count);
	for (uint16_t i = 0; i < count; ++i)
	{
		units[i] = get16(key, at + 2 + 2 * i);
		if (mapSlash && units[i] == '/')
			units[i] = ':';
	}
	if (!count)
		return {};
	std::string text(count * 4, '\0');
	UErrorCode status = U_ZERO_ERROR;
	int32_t length;
	u_strToUTF8(&text[0], text.size(), &length, units.data(), count, &status);
	check(U_SUCCESS(status), "Invalid UTF-16 in HFS+ name");
	text.resize(length);
	return text;
}

Bytes catalogKey(uint32_t parent, const Name& name = {})
{
	Bytes key(8 + name.size() * 2);
	put16(key, 0, key.size() - 2);
	put32(key, 2, parent);
	put16(key, 6, name.size());
	for (size_t i = 0; i < name.size(); ++i)
		put16(key, 8 + 2 * i, name[i]);
	return key;
}

Bytes attrKey(uint32_t id, const Name& name = {}, uint32_t start = 0)
{
	Bytes key(14 + name.size() * 2);
	put16(key, 0, key.size() - 2);
	put32(key, 4, id);
	put32(key, 8, start);
	put16(key, 12, name.size());
	for (size_t i = 0; i < name.size(); ++i)
		put16(key, 14 + 2 * i, name[i]);
	return key;
}

Bytes extentKey(uint32_t id, bool resource, uint32_t start = 0)
{
	Bytes key(12);
	put16(key, 0, 10);
	key[2] = resource ? 0xff : 0;
	put32(key, 4, id);
	put32(key, 8, start);
	return key;
}

int compare(uint32_t a, uint32_t b) { return a > b ? 1 : a < b ? -1 : 0; }

int compareName(const Bytes& a, const Bytes& b, size_t offset, bool binary)
{
	check(a.size() == offset + 2 + 2U * get16(a, offset) &&
		b.size() == offset + 2 + 2U * get16(b, offset), "Invalid HFS+ B-tree name key");
	size_t i = offset + 2, j = i;
	if (binary)
	{
		const auto result = memcmp(a.data() + i, b.data() + j, std::min(a.size(), b.size()) - i);
		return result ? result : compare(a.size(), b.size());
	}
	auto next = [](const Bytes& bytes, size_t& pos) {
		int value = 0;
		while (!value && pos < bytes.size())
		{
			value = foldHFSPlus(get16(bytes, pos));
			pos += 2;
		}
		return value;
	};
	while (i < a.size() || j < b.size())
	{
		const int n = next(a, i), m = next(b, j);
		if (n != m)
			return n < m ? -1 : 1;
	}
	return 0;
}

int compareCatalog(const Bytes& a, const Bytes& b, bool binary)
{
	const int id = compare(get32(a, 2), get32(b, 2));
	return id ? id : compareName(a, b, 6, binary);
}

int compareExtent(const Bytes& a, const Bytes& b)
{
	check(a.size() == 12 && b.size() == 12 && !a[3] && !b[3] &&
		(!a[2] || a[2] == 0xff) && (!b[2] || b[2] == 0xff), "Invalid extent key");
	// TN1150 orders extents by file ID, fork type, then logical block.
	const int type = compare(a[2], b[2]);
	const int id = compare(get32(a, 4), get32(b, 4));
	return id ? id : type ? type : compare(get32(a, 8), get32(b, 8));
}

int compareAttr(const Bytes& a, const Bytes& b)
{
	check(!get16(a, 2) && !get16(b, 2), "Invalid attributes key padding");
	const int id = compare(get32(a, 4), get32(b, 4));
	if (id)
		return id;
	const int name = compareName(a, b, 12, true);
	return name ? name : compare(get32(a, 8), get32(b, 8));
}

bool isFolder(const HFSPlusCatalogFileOrFolder& entry)
{
	return be(entry.file.recordType) == RecordType::kHFSPlusFolderRecord;
}

uint32_t cnid(const HFSPlusCatalogFileOrFolder& entry) { return be(entry.file.fileID); }

bool indirect(const HFSPlusCatalogFileOrFolder& entry)
{
	return !isFolder(entry) && be(entry.file.userInfo.fileType) == kHardLinkFileType &&
		be(entry.file.userInfo.fileCreator) == kHFSPlusCreator;
}

Bytes entryBytes(const HFSPlusCatalogFileOrFolder& entry)
{
	return isFolder(entry) ? encode(entry.folder) : encode(entry.file);
}

struct Fork
{
	uint64_t length = 0;
	uint32_t blocks = 0;
	std::vector<HFSPlusExtentDescriptor> runs;
};

struct Special
{
	Fork allocation, catalog, extents, attrs;
};

struct Item
{
	Bytes key;
	HFSPlusCatalogFileOrFolder entry{};
};

struct Named
{
	uint32_t parent;
	Name name;
	bool requireDirectory;

	Named(uint32_t parent, Name name, bool directory)
		: parent(parent), name(std::move(name)), requireDirectory(directory) {}
	Bytes key() const { return catalogKey(parent, name); }
};

bool bit(const Bytes& bitmap, uint32_t index)
{
	return bitmap[index / 8] & (0x80 >> (index % 8));
}

void setBit(Bytes& bitmap, uint32_t index, bool value)
{
	const uint8_t mask = 0x80 >> (index % 8);
	if (value)
		bitmap[index / 8] |= mask;
	else
		bitmap[index / 8] &= ~mask;
}

void pushExtent(Fork& fork, uint32_t start, uint32_t count)
{
	if (!count)
		return;
	if (!fork.runs.empty() && uint64_t(fork.runs.back().startBlock) + fork.runs.back().blockCount == start)
		fork.runs.back().blockCount += count;
	else
		fork.runs.push_back({start, count});
	fork.blocks += count;
}

HFSPlusForkData diskFork(const Fork& fork, uint32_t clump = 0)
{
	HFSPlusForkData data{};
	data.logicalSize = be(fork.length);
	data.totalBlocks = be(fork.blocks);
	data.clumpSize = be(clump);
	for (size_t i = 0; i < std::min<size_t>(8, fork.runs.size()); ++i)
		data.extents[i] = {be(fork.runs[i].startBlock), be(fork.runs[i].blockCount)};
	return data;
}

HFSWriteVolume::Entry toEntry(const HFSPlusCatalogFileOrFolder& record, uint32_t blockSize)
{
	HFSWriteVolume::Entry result{};
	auto& stat = result.status;
	stat.st_ino = cnid(record);
	stat.st_atime = unixTime(record.file.accessDate);
	stat.st_mtime = unixTime(record.file.contentModDate);
	stat.st_ctime = unixTime(record.file.attributeModDate);
	result.creationTime = unixTime(record.file.createDate);
	stat.st_mode = be(record.file.permissions.fileMode);
	stat.st_uid = be(record.file.permissions.ownerID);
	stat.st_gid = be(record.file.permissions.groupID);
	stat.st_nlink = isFolder(record) ? 2 : std::max(1U, be(record.file.permissions.special.linkCount));
	stat.st_blksize = blockSize;
	stat.st_size = isFolder(record) ? 0 : be(record.file.dataFork.logicalSize);
	stat.st_blocks = isFolder(record) ? 0 :
		uint64_t(be(record.file.dataFork.totalBlocks) + uint64_t(be(record.file.resourceFork.totalBlocks))) * blockSize / 512;
	result.bsdFlags = record.file.permissions.ownerFlags | uint32_t(record.file.permissions.adminFlags) << 16;
	return result;
}
}

class HFSWriteVolume::Impl
{
	friend class HFSWriteVolume;
public:
	Impl(std::shared_ptr<WritableStore> store, VolumeRange range, uint32_t size, bool binary);
	~Impl();
	void make(const Format& options);
	void load();
	void flush();
	void close();

	std::mutex mutex;
	std::shared_ptr<WritableStore> store;
	VolumeRange range;
	const uint32_t blockSize, blocks;
	const bool binary;
	Tree catalog, extents, attrs;
	HFSPlusVolumeHeader header{}, published{};

	void mutate(const std::function<void()>& operation, const std::function<void()>& write = {});
	void verifyOpen() const;
	void verifyWritable() const;
	Item find(uint32_t parent, const Name& name) const;
	Item byID(uint32_t id) const;
	Item at(const std::string& path, bool resolve = true) const;
	Item at(const Reference& reference, bool resolve = true) const;
	Named destination(const Reference& reference) const;
	Entry describe(const Item& item) const;
	bool privateEntry(const Item& item, const std::string& name) const;
	void retireFile(Item item);
	std::map<CNID, size_t> retained;
	Item resolve(Item item) const;
	Named destination(const std::string& path) const;
	Item insert(const Named& where, mode_t mode, uid_t uid, gid_t gid);
	void update(const Item& item);
	void move(Item& item, const Named& where);
	void remove(Item item, bool directory);
	void updateParent(uint32_t id, int valence, int folders);
	void putThread(const Item& item, bool replace);
	Item hiddenDirectory();
	Item indirectEntry(const Named& where, const Item& inode);
	void keepFlags(const Item& item, bool append = false, bool remove = false) const;
	uint32_t freeBlocks() const;
	uint32_t availableBlocks() const { return eligible; }

	Fork fileFork(const Item& item, bool resource, bool consume = false);
	void setFileFork(Item& item, Fork& fork, bool resource);
	void resize(Fork& fork, uint64_t length);
	void copyOut(const Fork& fork, uint64_t offset, void* data, int32_t count) const;
	void copyIn(const Fork& fork, uint64_t offset, const void* data, int32_t count);
	void zero(const Fork& fork, uint64_t from, uint64_t to);

	Name xname(const std::string& name) const;
	std::vector<Bytes> attributeKeys(uint32_t id) const;
	Fork attributeFork(const Bytes& key, const Bytes& value, bool consume = false);
	Bytes getAttr(const Item& item, const std::string& name);
	void removeAttr(Item& item, const std::string& name);
	void removeAttrKey(const Bytes& key);
	void refreshAttrFlag(Item& item);
	uint64_t extentRecords(const Bytes& first, const std::function<void(const Record&)>& visit) const;

private:
	void validate();
	void changeBits(uint32_t start, uint32_t count, bool used, bool record);
	void readAt(void* data, int32_t count, uint64_t offset) const;
	void writeAt(const void* data, int32_t count, uint64_t offset);
	void ensureDirty();
	void saveChanges();
	void saveBitmap(bool first);
	void growInitial(Tree& tree, Fork& fork, uint32_t blocks);
	uint32_t growTree(Tree& tree, Fork& fork, uint32_t id, uint32_t desired, uint32_t minimum);
	Fork loadSpecial(const HFSPlusForkData& disk, uint32_t id) const;
	void appendOverflow(Fork& fork, const Bytes& key) const;
	void writeOverflow(const Fork& fork, uint32_t id, bool resource);
	Fork loadExtents(const HFSPlusForkData& disk, const std::function<void(Fork&)>& overflow = {},
		bool preallocation = false) const;
	void appendExtents(Fork& fork, const Bytes& bytes, size_t offset, size_t count) const;
	void allocate(Fork& fork, uint32_t count);
	void release(Fork& fork, uint32_t keep = 0);
	void stampChange();
	void eraseEntry(const Item& item);
	void removeFile(Item item);
	void setSpecialHeader(HFSPlusVolumeHeader& value, const Special& special) const;

	struct BitChange { uint32_t start, count; bool used; };
	Bytes bitmap, heldBitmap;
	FreeSpace freeRuns;
	std::set<uint32_t> dirtyBitmap;

	bool minimumGrowth = false;
	std::vector<BitChange> undoBits;
	std::vector<HFSPlusExtentDescriptor> undoHeld;
	Special current;
	uint32_t eligible = 0;
	bool dirty = false, pending = false, poisoned = false;
};

HFSWriteVolume::Impl::Impl(std::shared_ptr<WritableStore> backing, VolumeRange location,
	uint32_t size, bool caseSensitive)
	: store(std::move(backing)), range(location), blockSize(size), blocks(range.length / size),
	  binary(caseSensitive),
	  catalog(4096, 516, size, true, binary ? KeyCompareType::kHFSBinaryCompare : KeyCompareType::kHFSCaseFolding,
		[caseSensitive](const Bytes& a, const Bytes& b) { return compareCatalog(a, b, caseSensitive); }),
	  extents(4096, 10, size, false, KeyCompareType{}, compareExtent),
	  attrs(8192, 266, size, true, KeyCompareType::kHFSBinaryCompare, compareAttr)
{
	catalog.setGrow([this](uint32_t want, uint32_t minimum) {
		return growTree(catalog, current.catalog, kHFSCatalogFileID, want, minimum);
	});
	attrs.setGrow([this](uint32_t want, uint32_t minimum) {
		return growTree(attrs, current.attrs, kHFSAttributesFileID, want, minimum);
	});
	extents.setGrow([this](uint32_t want, uint32_t minimum) {
		return growTree(extents, current.extents, kHFSExtentsFileID, want, minimum);
	});
}

HFSWriteVolume::Impl::~Impl()
{
	if (store)
		store->m_volumeOpen = false;
}

void HFSWriteVolume::Impl::readAt(void* data, int32_t count, uint64_t offset) const
{
	check(count >= 0 && offset <= range.length && uint64_t(count) <= range.length - offset,
		"HFS+ volume read outside range");
	if (store->read(data, count, range.offset + offset) != count)
		error(EIO, "Short HFS+ volume read");
}

void HFSWriteVolume::Impl::writeAt(const void* data, int32_t count, uint64_t offset)
{
	check(count >= 0 && offset <= range.length && uint64_t(count) <= range.length - offset,
		"HFS+ volume write outside range");
	store->write(data, count, range.offset + offset);
}

void HFSWriteVolume::Impl::verifyOpen() const
{
	if (!store)
		error(EBADF, "HFS+ volume is closed");
}

void HFSWriteVolume::Impl::verifyWritable() const
{
	verifyOpen();
	if (poisoned)
		error(EIO, "HFS+ write failed and the volume is still marked in use");
}

void HFSWriteVolume::Impl::changeBits(uint32_t start, uint32_t count, bool used, bool record)
{
	if (!count)
		return;
	check(start < blocks && count <= blocks - start, "HFS+ extent outside volume");
	if (record)
		undoBits.push_back({start, count, used});
	for (uint32_t i = start; i < start + count; ++i)
	{
		setBit(bitmap, i, used);
		if (bit(heldBitmap, i))
			continue;
		if (record && !used)
		{
			// A freed block stays unavailable until the new bitmap is durable.
			if (!undoHeld.empty() && undoHeld.back().startBlock + undoHeld.back().blockCount == i)
				++undoHeld.back().blockCount;
			else
				undoHeld.push_back({i, 1});
			setBit(heldBitmap, i, true);
		}
		else
			eligible += used ? -1 : 1;
	}
	freeRuns.refresh(start, count, bitmap, heldBitmap);
	const uint32_t free = be(header.freeBlocks);
	header.freeBlocks = be(used ? free - count : free + count);
}

void HFSWriteVolume::Impl::allocate(Fork& fork, uint32_t count)
{
	if (count > eligible)
		error(ENOSPC, "HFS+ volume has no space for this allocation");
	const auto available = [&](uint32_t i) { return !bit(bitmap, i) && !bit(heldBitmap, i); };
	uint32_t cursor = be(header.nextAllocation);
	if (!fork.runs.empty())
	{
		const auto last = fork.runs.back();
		const uint32_t end = last.startBlock + last.blockCount;
		uint32_t n = 0;
		while (n < count && n < blocks - end && available(end + n))
			++n;
		changeBits(end, n, true, true);
		pushExtent(fork, end, n);
		count -= n;
		if (n)
			cursor = (end + n) % blocks;
	}

	// The range index summarizes fixed groups of bitmap bits. Each search skips
	// occupied groups and prefers a run large enough for the remaining request.
	while (count)
	{
		// Loading refuses a fork with more extents.
		if (fork.runs.size() >= MaxForkExtents)
			error(ENOSPC, "HFS+ fork is too fragmented");
		const uint32_t n = std::min(count, freeRuns.longest());
		check(n, "HFS+ free-space index disagrees with the bitmap");
		const uint32_t start = freeRuns.find(n, bitmap, heldBitmap);
		changeBits(start, n, true, true);
		pushExtent(fork, start, n);
		count -= n;
		cursor = (start + n) % blocks;
	}
	header.nextAllocation = be(cursor);
}

void HFSWriteVolume::Impl::release(Fork& fork, uint32_t keep)
{
	while (fork.blocks > keep)
	{
		auto& run = fork.runs.back();
		const uint32_t count = std::min(run.blockCount, fork.blocks - keep);
		changeBits(run.startBlock + run.blockCount - count, count, false, true);
		run.blockCount -= count;
		fork.blocks -= count;
		if (!run.blockCount)
			fork.runs.pop_back();
	}
}

void HFSWriteVolume::Impl::resize(Fork& fork, uint64_t length)
{
	const uint64_t wanted = divideUp(length, blockSize);
	if (wanted > blocks)
		error(ENOSPC, "HFS+ fork exceeds volume capacity");
	if (wanted > fork.blocks)
		allocate(fork, wanted - fork.blocks);
	else
		release(fork, wanted);
	fork.length = length;
}

namespace
{
template<class Transfer> void forkTransfer(const Fork& fork, uint32_t blockSize,
	uint64_t offset, int32_t count, Transfer transfer)
{
	check(count >= 0 && offset <= fork.length && uint64_t(count) <= fork.length - offset,
		"HFS+ fork transfer outside logical length");
	int32_t done = 0;
	for (const auto& run : fork.runs)
	{
		if (done == count)
			return;
		const uint64_t bytes = uint64_t(run.blockCount) * blockSize;
		if (offset >= bytes)
		{
			offset -= bytes;
			continue;
		}
		const int32_t n = std::min<uint64_t>(count - done, bytes - offset);
		transfer(done, n, uint64_t(run.startBlock) * blockSize + offset);
		done += n;
		offset = 0;
	}
	check(done == count, "HFS+ fork has too few extents");
}
}

void HFSWriteVolume::Impl::copyOut(const Fork& fork, uint64_t offset, void* data, int32_t count) const
{
	forkTransfer(fork, blockSize, offset, count, [&](int32_t done, int32_t n, uint64_t at) {
		readAt(static_cast<char*>(data) + done, n, at);
	});
}

void HFSWriteVolume::Impl::copyIn(const Fork& fork, uint64_t offset, const void* data, int32_t count)
{
	forkTransfer(fork, blockSize, offset, count, [&](int32_t done, int32_t n, uint64_t at) {
		writeAt(static_cast<const char*>(data) + done, n, at);
	});
}

void HFSWriteVolume::Impl::zero(const Fork& fork, uint64_t from, uint64_t to)
{
	while (from < to)
	{
		const int32_t n = std::min<uint64_t>(INT32_MAX, to - from);
		forkTransfer(fork, blockSize, from, n, [&](int32_t, int32_t count, uint64_t at) {
			store->zero(range.offset + at, count);
		});
		from += n;
	}
}

void HFSWriteVolume::Impl::appendExtents(Fork& fork, const Bytes& bytes, size_t offset, size_t count) const
{
	bool ended = false;
	for (size_t i = 0; i < count; ++i)
	{
		const auto start = get32(bytes, offset + 8 * i), size = get32(bytes, offset + 8 * i + 4);
		if (!size)
		{
			check(!start, "Nonzero unused HFS+ extent");
			ended = true;
			continue;
		}
		check(!ended && start && start < blocks && size <= blocks - start &&
			size <= blocks - fork.blocks, "Invalid HFS+ extent range");
		check(fork.runs.size() < MaxForkExtents, "HFS+ fork has too many extents for writing");
		// Preserve record boundaries in a loaded fork, including adjacent extents.
		fork.runs.push_back({start, size});
		fork.blocks += size;
	}
}

Fork HFSWriteVolume::Impl::loadExtents(const HFSPlusForkData& disk,
	const std::function<void(Fork&)>& overflow, bool preallocation) const
{
	Fork fork;
	fork.length = be(disk.logicalSize);
	const uint32_t count = be(disk.totalBlocks);
	check(count <= blocks && fork.length <= uint64_t(count) * blockSize &&
		(preallocation || divideUp(fork.length, blockSize) == count), "Invalid HFS+ fork size");
	appendExtents(fork, encode(disk), offsetof(HFSPlusForkData, extents), 8);
	check(fork.blocks <= count, "Too many HFS+ fork blocks");
	if (fork.blocks < count && overflow)
		overflow(fork);
	check(fork.blocks == count, "Missing HFS+ overflow extents");
	return fork;
}

uint64_t HFSWriteVolume::Impl::extentRecords(const Bytes& first, const std::function<void(const Record&)>& visit) const
{
	const auto id = get32(first, 4);
	uint64_t count = 0;
	extents.scan(first, [&](const Record& record) {
		if (record.key[2] != first[2] || get32(record.key, 4) != id)
			return false;
		visit(record);
		++count;
		return true;
	});
	return count;
}

Fork HFSWriteVolume::Impl::fileFork(const Item& item, bool resource, bool consume)
{
	const uint32_t id = cnid(item.entry);
	const auto key = extentKey(id, resource);
	std::vector<Bytes> keys;
	const auto& disk = resource ? item.entry.file.resourceFork : item.entry.file.dataFork;
	const auto fork = loadExtents(disk, [&](Fork& fork) {
		check(fork.runs.size() == 8, "Short first HFS+ extent record");
		extentRecords(key, [&](const Record& record) {
			check(get32(record.key, 8) == fork.blocks && record.value.size() == 64 &&
				fork.runs.size() % 8 == 0, "Invalid HFS+ overflow extent record");
			appendExtents(fork, record.value, 0, 8);
			if (consume)
				keys.push_back(record.key);
		});
	});
	if (consume)
		for (const auto& k : keys)
			extents.erase(k);
	return fork;
}

void HFSWriteVolume::Impl::appendOverflow(Fork& fork, const Bytes& key) const
{
	check(fork.runs.size() == 8, "Short first HFS+ extent record");
	extentRecords(key, [&](const Record& record) {
		check(get32(record.key, 8) == fork.blocks && record.value.size() == 64 &&
			fork.runs.size() % 8 == 0, "Invalid HFS+ overflow extent record");
		appendExtents(fork, record.value, 0, 8);
	});
}

Fork HFSWriteVolume::Impl::loadSpecial(const HFSPlusForkData& disk, uint32_t id) const
{
	return loadExtents(disk, [&](Fork& fork) { appendOverflow(fork, extentKey(id, false)); });
}

void HFSWriteVolume::Impl::writeOverflow(const Fork& fork, uint32_t id, bool resource)
{
	if (fork.runs.size() <= 8)
		return;
	uint32_t start = 0;
	for (size_t i = 0; i < fork.runs.size(); ++i)
	{
		if (i >= 8 && i % 8 == 0)
		{
			Bytes bytes(64);
			for (size_t j = 0; j < 8 && i + j < fork.runs.size(); ++j)
			{
				const auto& run = fork.runs[i + j];
				put32(bytes, j * 8, run.startBlock);
				put32(bytes, j * 8 + 4, run.blockCount);
			}
			Bytes key = extentKey(id, resource, start);
			const auto* old = extents.find(key);
			if (!old)
				extents.insert({std::move(key), std::move(bytes)});
			else if (old->value != bytes)
				extents.replace({std::move(key), std::move(bytes)});
		}
		start += fork.runs[i].blockCount;
	}
}

void HFSWriteVolume::Impl::setFileFork(Item& item, Fork& fork, bool resource)
{
	auto& disk = resource ? item.entry.file.resourceFork : item.entry.file.dataFork;
	disk = diskFork(fork);
	writeOverflow(fork, cnid(item.entry), resource);
	update(item);
}

void HFSWriteVolume::Impl::stampChange()
{
	header.modifyDate = now();
	header.writeCount = be(be(header.writeCount) + 1U);
}

void HFSWriteVolume::Impl::setSpecialHeader(HFSPlusVolumeHeader& value, const Special& special) const
{
	value.allocationFile = diskFork(special.allocation, blockSize);
	value.catalogFile = diskFork(special.catalog, std::max(blockSize, 4096U));
	value.extentsFile = diskFork(special.extents, std::max(blockSize, 4096U));
	value.attributesFile = diskFork(special.attrs, std::max(blockSize, 8192U));
}

void HFSWriteVolume::Impl::ensureDirty()
{
	if (dirty)
		return;
	published.attributes = be(be(published.attributes) & ~Unmounted);
	try
	{
		// TN1150. Persist the in-use flag before a later write can change file data.
		writeAt(&published, sizeof(published), 1024);
		store->flush();
		dirty = true;
	}
	catch (...)
	{
		poisoned = true;
		throw;
	}
}

void HFSWriteVolume::Impl::growInitial(Tree& tree, Fork& fork, uint32_t requested)
{
	const uint64_t bytes = std::max<uint64_t>(requested * uint64_t(blockSize), tree.length());
	const uint32_t quantum = std::max(blockSize, tree.nodeSize());
	const uint64_t clump = divideUp(bytes, quantum) * quantum;
	resize(fork, clump);
	tree.reserve(clump / tree.nodeSize());
}

uint32_t HFSWriteVolume::Impl::growTree(Tree& tree, Fork& fork, uint32_t id, uint32_t desired, uint32_t minimum)
{
	// TN1150. Extend a special file by a clump (a quarter of its size).
	// At the end of the disk, use the smaller aligned run still available.
	const uint32_t node = tree.nodeSize();
	const uint32_t alignment = std::max(1U, blockSize / node);
	const uint64_t space = uint64_t(fork.blocks + eligible) * blockSize;
	const uint32_t limit = std::min<uint64_t>(desired, space / node / alignment * alignment);
	if (limit < minimum)
		error(ENOSPC, "HFS+ volume has no space for a B-tree node");
	const uint32_t count = minimumGrowth ? minimum : limit;
	resize(fork, uint64_t(count) * node);
	if (id == kHFSExtentsFileID)
	{
		// TN1150. The overflow file must be locatable without its own records.
		if (fork.runs.size() > 8)
			error(ENOSPC, "The HFS+ extents tree cannot extend within eight extents");
	}
	else
		writeOverflow(fork, id, false);
	return count;
}

void HFSWriteVolume::Impl::saveBitmap(bool first)
{
	Fork allocated = current.allocation;
	allocated.length = uint64_t(allocated.blocks) * blockSize;
	if (first)
	{
		static const char zeros[262144]{};
		for (size_t at = 0; at < bitmap.size();)
		{
			const int32_t n = std::min(bitmap.size() - at, sizeof(zeros));
			if (!memcmp(bitmap.data() + at, zeros, n))
				zero(allocated, at, at + n);
			else
				copyIn(allocated, at, bitmap.data() + at, n);
			at += n;
		}
		zero(allocated, bitmap.size(), allocated.length);
		return;
	}

	for (auto it = dirtyBitmap.begin(); it != dirtyBitmap.end();)
	{
		const uint64_t at = uint64_t(*it) * blockSize;
		uint32_t end = *it + 1;
		while (++it != dirtyBitmap.end() && *it == end && uint64_t(end) * blockSize - at < 262144)
			++end;
		const uint64_t n = std::min<uint64_t>(uint64_t(end) * blockSize, bitmap.size()) - at;
		copyIn(allocated, at, bitmap.data() + at, n);
	}
}

void HFSWriteVolume::Impl::saveChanges()
{
	const bool first = !published.signature;
	setSpecialHeader(header, current);
	const bool layoutChanged = memcmp(&header.extentsFile, &published.extentsFile, sizeof(header.extentsFile)) ||
		memcmp(&header.catalogFile, &published.catalogFile, sizeof(header.catalogFile)) ||
		memcmp(&header.attributesFile, &published.attributesFile, sizeof(header.attributesFile));

	struct TreeFork { Tree& tree; const Fork& fork; uint64_t oldLength; };
	const TreeFork trees[] = {{extents, current.extents, be(published.extentsFile.logicalSize)},
		{catalog, current.catalog, be(published.catalogFile.logicalSize)},
		{attrs, current.attrs, be(published.attributesFile.logicalSize)}};
	for (const auto& pair : trees)
		zero(pair.fork, pair.oldLength, pair.fork.length);

	using Phase = Tree::WritePhase;
	auto save = [&](const TreeFork& pair, Phase phase) {
		pair.tree.saveChanges(phase, [&](const void* p, int32_t n, uint64_t at) {
			copyIn(pair.fork, at, p, n);
		});
	};
	for (const auto& pair : trees)
		save(pair, Phase::NewNodes);
	store->flush();

	// Publish a grown fork's address range before any existing node can point
	// beyond the old EOF. This dirty header retains the old allocation counts.
	HFSPlusVolumeHeader geometry = published;
	if (!first && memcmp(&geometry.extentsFile, &header.extentsFile, sizeof(header.extentsFile)))
	{
		geometry.extentsFile = header.extentsFile;
		writeAt(&geometry, sizeof(geometry), 1024);
		store->flush();
	}
	save(trees[0], Phase::ChangedNodes);
	save(trees[0], Phase::Header);
	if (!first && (memcmp(&geometry.catalogFile, &header.catalogFile, sizeof(header.catalogFile)) ||
		memcmp(&geometry.attributesFile, &header.attributesFile, sizeof(header.attributesFile))))
	{
		store->flush();
		geometry.catalogFile = header.catalogFile;
		geometry.attributesFile = header.attributesFile;
		writeAt(&geometry, sizeof(geometry), 1024);
		store->flush();
	}
	for (size_t i = 1; i < 3; ++i)
	{
		save(trees[i], Phase::ChangedNodes);
		save(trees[i], Phase::Header);
	}
	// A retired node may still be reached through the preceding tree header.
	if (catalog.hasRetiredNodes() || extents.hasRetiredNodes() || attrs.hasRetiredNodes())
	{
		store->flush();
		for (const auto& pair : trees)
			save(pair, Phase::EraseNodes);
	}
	saveBitmap(first);
	store->flush();

	// TN1150. Refresh the alternate header when the special-file layout changes.
	header.attributes = be(be(header.attributes) & ~Unmounted);
	writeAt(&header, sizeof(header), 1024);
	if (layoutChanged || first)
		writeAt(&header, sizeof(header), range.length - 1024);
	store->flush();
	published = header;

	if (first)
		heldBitmap = bitmap;
	else
		for (auto block : dirtyBitmap)
		{
			const size_t at = size_t(block) * blockSize;
			const size_t size = std::min<size_t>(blockSize, bitmap.size() - at);
			memcpy(heldBitmap.data() + at, bitmap.data() + at, size);
			freeRuns.refresh(at * 8, std::min<uint64_t>(size * 8, blocks - at * 8), bitmap, heldBitmap);
		}
	if (first)
		freeRuns.reset(blocks, bitmap, heldBitmap);
	dirtyBitmap.clear();
	eligible = be(header.freeBlocks);
	for (const auto& pair : trees)
		pair.tree.published();
	pending = false;
}

void HFSWriteVolume::Impl::mutate(const std::function<void()>& operation, const std::function<void()>& write)
{
	verifyWritable();
	for (unsigned attempt = 0;; ++attempt)
	{
		const HFSPlusVolumeHeader previous = header;
		Special old = current;
		const uint32_t available = eligible;
		minimumGrowth = attempt != 0;
		catalog.begin();
		extents.begin();
		attrs.begin();
		try
		{
			operation();
			stampChange();
			ensureDirty();
			if (write)
			{
				try
				{
					write();
				}
				catch (...)
				{
					poisoned = true;
					throw;
				}
			}
		}
		catch (...)
		{
			const auto failure = std::current_exception();
			for (auto it = undoBits.rbegin(); it != undoBits.rend(); ++it)
				changeBits(it->start, it->count, !it->used, false);
			undoBits.clear();
			for (const auto& extent : undoHeld)
			{
				for (uint32_t i = extent.startBlock; i < extent.startBlock + extent.blockCount; ++i)
					setBit(heldBitmap, i, false);
				freeRuns.refresh(extent.startBlock, extent.blockCount, bitmap, heldBitmap);
			}
			undoHeld.clear();
			const bool grew = current.catalog.length != old.catalog.length || current.attrs.length != old.attrs.length ||
				current.extents.length != old.extents.length;
			header = previous;
			current = std::move(old);
			eligible = available;
			catalog.rollback();
			extents.rollback();
			attrs.rollback();
			try { std::rethrow_exception(failure); }
			catch (const StorageError& error)
			{
				if (!poisoned && error.code().value() == ENOSPC)
				{
					if (pending && attempt < 2 && (eligible < be(header.freeBlocks) ||
						catalog.hasRetiredNodes() || extents.hasRetiredNodes() || attrs.hasRetiredNodes()))
					{
						flush();
						continue;
					}
					if (grew && attempt == 0)
						continue;
				}
				throw;
			}
		}

		for (const auto& change : undoBits)
		{
			const uint32_t first = (change.start / 8) / blockSize;
			const uint32_t last = ((change.start + change.count - 1) / 8) / blockSize;
			for (uint32_t block = first; block <= last; ++block)
				dirtyBitmap.insert(block);
		}
		undoBits.clear();
		undoHeld.clear();
		catalog.commit();
		extents.commit();
		attrs.commit();
		pending = true;
		return;
	}
}

void HFSWriteVolume::Impl::flush()
{
	verifyWritable();
	try
	{
		if (pending)
			saveChanges();
		else
			store->flush();
	}
	catch (...)
	{
		poisoned = true;
		throw;
	}
}

void HFSWriteVolume::Impl::close()
{
	if (!store)
		return;
	if (!retained.empty())
		error(EBUSY, "HFS+ volume still has open files");
	verifyWritable();
	if (pending)
		flush();
	if (dirty)
	{
		header.attributes = be(be(header.attributes) | Unmounted);
		try
		{
			// A refused alternate-header write must leave the primary in use.
			writeAt(&header, sizeof(header), range.length - 1024);
			store->flush();
			writeAt(&header, sizeof(header), 1024);
			store->flush();
		}
		catch (...)
		{
			poisoned = true;
			throw;
		}
	}
	store->m_volumeOpen = false;
	store.reset();
}

void HFSWriteVolume::Impl::make(const Format& options)
{
	header.signature = be(uint16_t(binary ? HFSX_SIGNATURE : HFSP_SIGNATURE));
	header.version = be(uint16_t(binary ? 5 : 4));
	header.lastMountedVersion = be(WriterVersion);
	header.createDate = header.modifyDate = header.checkedDate = now();
	header.blockSize = be(blockSize);
	header.totalBlocks = header.freeBlocks = be(blocks);
	header.nextAllocation = be(uint32_t(1));
	header.rsrcClumpSize = header.dataClumpSize = be(blockSize);
	header.nextCatalogID = be(uint32_t(kHFSFirstUserCatalogNodeID));
	header.encodingsBitmap = be(uint64_t(1));
	bitmap.resize(divideUp(blocks, 8));
	heldBitmap.resize(bitmap.size());
	freeRuns.reset(blocks, bitmap, heldBitmap);
	eligible = blocks;

	// TN1150 reserves the first 1536 bytes and the last 1024 bytes.
	const uint32_t headBlocks = divideUp(1536, blockSize);
	const uint32_t tailBlocks = divideUp(1024, blockSize);
	changeBits(0, headBlocks, true, false);
	changeBits(blocks - tailBlocks, tailBlocks, true, false);
	Item root;
	root.key = catalogKey(kHFSRootParentID, leafName(options.name));
	auto& folder = root.entry.folder;
	folder.recordType = be(RecordType::kHFSPlusFolderRecord);
	folder.flags = be(uint16_t(binary ? HasFolderCount : 0));
	folder.folderID = be(uint32_t(kHFSRootFolderID));
	folder.createDate = folder.contentModDate = folder.attributeModDate = folder.accessDate = header.createDate;
	folder.permissions.fileMode = be(uint16_t(S_IFDIR | 0755));
	folder.permissions.ownerID = be(uint32_t(options.rootOwner));
	folder.permissions.groupID = be(uint32_t(options.rootGroup));
	// TN1150. Reserve contiguous initial clumps. Scale the catalog at 1/128
	// of the volume and the other trees at 1/512, with an 8 MiB initial cap.
	resize(current.allocation, bitmap.size());
	const uint32_t limit = (8U * 1024 * 1024) / blockSize;
	growInitial(extents, current.extents, std::min(limit, blocks / 512));
	growInitial(catalog, current.catalog, std::min(limit, blocks / 128));
	growInitial(attrs, current.attrs, std::min(limit, blocks / 512));
	catalog.insert({root.key, entryBytes(root.entry)});
	putThread(root, false);
	undoBits.clear();
	dirty = pending = true;
	static const char boot[1024]{};
	writeAt(boot, sizeof(boot), 0);
	writeAt(boot, sizeof(boot), range.length - sizeof(boot));
	close();
}

void HFSWriteVolume::Impl::load()
{
	readAt(&header, sizeof(header), 1024);
	readAt(&published, sizeof(published), range.length - 1024);
	const uint32_t flags = be(header.attributes);
	check(!(flags & Journaled), "Journaled HFS+ volume is read-only");
	check(!(flags & Locked), "Locked HFS+ volume is read-only");
	check(!(flags & Inconsistent) && (flags & Unmounted), "HFS+ volume was not cleanly unmounted");
	check(!memcmp(&header, &published, sizeof(header)), "HFS+ volume headers disagree");
	// Only volumes this code wrote last are changed. Another writer replaces the marker when it mounts one.
	check(be(header.lastMountedVersion) == WriterVersion, "HFS+ volume has a foreign writer");
	check(!header.journalInfoBlock && !header.startupFile.logicalSize && !header.startupFile.totalBlocks &&
		be(header.totalBlocks) == blocks && be(header.nextAllocation) < blocks &&
		be(header.nextCatalogID) >= kHFSFirstUserCatalogNodeID, "Unsupported HFS+ volume header geometry");

	current.extents = loadExtents(header.extentsFile);
	auto loadTree = [&](Tree& tree, const Fork& fork) {
		tree.load(fork.length, [&](void* p, int32_t n, uint64_t at) { copyOut(fork, at, p, n); });
	};
	loadTree(extents, current.extents);
	current.allocation = loadSpecial(header.allocationFile, kHFSAllocationFileID);
	check(current.allocation.length == divideUp(blocks, 8), "Invalid HFS+ allocation bitmap length");
	bitmap.resize(current.allocation.length);
	copyOut(current.allocation, 0, bitmap.data(), bitmap.size());
	current.catalog = loadSpecial(header.catalogFile, kHFSCatalogFileID);
	current.attrs = loadSpecial(header.attributesFile, kHFSAttributesFileID);
	loadTree(catalog, current.catalog);
	loadTree(attrs, current.attrs);
	validate();

	heldBitmap = bitmap;
	freeRuns.reset(blocks, bitmap, heldBitmap);
	eligible = be(header.freeBlocks);
}

Item HFSWriteVolume::Impl::find(uint32_t parent, const Name& name) const
{
	const auto* record = catalog.find(catalogKey(parent, name));
	if (!record)
		error(ENOENT, "HFS+ entry does not exist");
	Item item;
	item.key = record->key;
	const RecordType type = decode<RecordType>(record->value);
	if (be(type) == RecordType::kHFSPlusFolderRecord)
		item.entry.folder = decode<HFSPlusCatalogFolder>(record->value);
	else
	{
		check(be(type) == RecordType::kHFSPlusFileRecord, "HFS+ path refers to a thread");
		item.entry.file = decode<HFSPlusCatalogFile>(record->value);
	}
	return item;
}

Item HFSWriteVolume::Impl::byID(uint32_t id) const
{
	const auto* thread = catalog.find(catalogKey(id));
	check(thread && thread->value.size() >= 10, "Missing HFS+ catalog thread");
	const uint16_t n = get16(thread->value, 8);
	check(10 + n * 2U == thread->value.size(), "Invalid HFS+ thread name length");
	Name name(n);
	for (uint16_t i = 0; i < n; ++i)
		name[i] = get16(thread->value, 10 + i * 2);
	const auto item = find(get32(thread->value, 4), name);
	check(cnid(item.entry) == id, "HFS+ thread points to a different CNID");
	return item;
}

Item HFSWriteVolume::Impl::resolve(Item item) const
{
	if (!indirect(item.entry))
		return item;
	const auto privateDir = find(kHFSRootFolderID, utf16(PrivateName, 255, false));
	const std::string name = "iNode" + std::to_string(be(item.entry.file.permissions.special.iNodeNum));
	item = find(cnid(privateDir.entry), utf16(name, 255, false));
	check(!isFolder(item.entry) && !indirect(item.entry), "Invalid HFS+ indirect node file");
	return item;
}

Named HFSWriteVolume::Impl::destination(const std::string& path) const
{
	if (path.empty() || path.front() != '/')
		error(EINVAL, "HFS+ path must be absolute");
	if (path.size() > 1024 * 1024)
		error(ENAMETOOLONG, "HFS+ path exceeds the library limit");
	uint32_t parent = kHFSRootFolderID;
	size_t pos = path.find_first_not_of('/', 1);
	while (pos != std::string::npos)
	{
		const size_t end = path.find('/', pos);
		const size_t next = end == std::string::npos ? end : path.find_first_not_of('/', end);
		const std::string part = path.substr(pos, end == std::string::npos ? end : end - pos);
		if (part == "." || part == "..")
		{
			if (part == ".." && parent != kHFSRootFolderID)
				parent = get32(byID(parent).key, 2);
			if (next == std::string::npos)
				return {parent, {}, true};
		}
		else
		{
			auto name = leafName(part);
			if (next == std::string::npos)
				return {parent, std::move(name), end != std::string::npos};
			const Item item = find(parent, name);
			if (!isFolder(item.entry))
				error(ENOTDIR, "HFS+ path component is not a directory");
			parent = cnid(item.entry);
		}
		pos = next;
	}
	return {parent, {}, true};
}

Item HFSWriteVolume::Impl::at(const std::string& path, bool dereference) const
{
	const Named where = destination(path);
	Item item = where.name.empty() ? byID(where.parent) : find(where.parent, where.name);
	if (where.requireDirectory && !isFolder(item.entry))
		error(ENOTDIR, "HFS+ path requires a directory");
	return dereference ? resolve(std::move(item)) : item;
}

Named HFSWriteVolume::Impl::destination(const Reference& reference) const
{
	if (reference.kind() == Reference::Kind::Path)
		return destination(reference.name());
	if (reference.kind() != Reference::Kind::Child || reference.name() == "." ||
		reference.name() == ".." || reference.name().find('/') != std::string::npos)
		error(EINVAL, "Invalid HFS+ directory component");
	if (!isFolder(byID(reference.id()).entry))
		error(ENOTDIR, "HFS+ parent is not a directory");
	return {reference.id(), leafName(reference.name()), false};
}

Item HFSWriteVolume::Impl::at(const Reference& reference, bool dereference) const
{
	if (reference.kind() == Reference::Kind::Path)
		return at(reference.name(), dereference);
	if (reference.kind() == Reference::Kind::Inode)
	{
		if (!catalog.find(catalogKey(reference.id())))
			error(ENOENT, "HFS+ catalog ID no longer exists");
		Item item = byID(reference.id());
		return dereference ? resolve(std::move(item)) : item;
	}
	const Named where = destination(reference);
	Item item = find(where.parent, where.name);
	return dereference ? resolve(std::move(item)) : item;
}

bool HFSWriteVolume::Impl::privateEntry(const Item& item, const std::string& name) const
{
	const auto parent = get32(item.key, 2);
	// Check the key first so ordinary files need no metadata-directory lookup.
	if (item.key != catalogKey(parent, utf16(name, 255, false)))
		return false;
	return byID(parent).key == catalogKey(kHFSRootFolderID, utf16(PrivateName, 255, false));
}

HFSWriteVolume::Entry HFSWriteVolume::Impl::describe(const Item& item) const
{
	Entry entry = toEntry(item.entry, blockSize);
	const CNID id = cnid(item.entry);
	if (retained.count(id) && privateEntry(item, "open-" + std::to_string(id)))
		entry.status.st_nlink = 0;
	if (isFolder(item.entry))
		entry.status.st_nlink += binary ? be(item.entry.folder.reserved) : 0;
	return entry;
}

void HFSWriteVolume::Impl::putThread(const Item& item, bool replace)
{
	const uint32_t id = cnid(item.entry);
	Bytes value(item.key.size() + 2);
	put16(value, 0, uint16_t(isFolder(item.entry) ? RecordType::kHFSPlusFolderThreadRecord : RecordType::kHFSPlusFileThreadRecord));
	memcpy(value.data() + 4, item.key.data() + 2, item.key.size() - 2);
	Record record{catalogKey(id), std::move(value)};
	if (replace)
		catalog.replace(std::move(record));
	else
		catalog.insert(std::move(record));
}

void HFSWriteVolume::Impl::update(const Item& item)
{
	catalog.replace({item.key, entryBytes(item.entry)});
}

void HFSWriteVolume::Impl::keepFlags(const Item& item, bool append, bool remove) const
{
	const auto& p = item.entry.file.permissions;
	const unsigned flags = p.ownerFlags | p.adminFlags;
	if ((flags & 0x02) || (!append && (flags & 0x04)) || (remove && (p.adminFlags & 0x10)))
		error(EPERM, "HFS+ BSD flags prohibit this change");
}

uint32_t HFSWriteVolume::Impl::freeBlocks() const
{
	return be(header.freeBlocks);
}

void HFSWriteVolume::Impl::updateParent(uint32_t id, int valence, int folders)
{
	Item parent = byID(id);
	check(isFolder(parent.entry), "HFS+ catalog parent is not a folder");
	keepFlags(parent, valence > 0);
	auto& item = parent.entry.folder;
	check((valence >= 0 || be(item.valence)) && (!binary || folders >= 0 || be(item.reserved)),
		"Invalid HFS+ folder valence");
	item.valence = be(be(item.valence) + valence);
	if (binary)
		item.reserved = be(be(item.reserved) + folders);
	item.contentModDate = item.attributeModDate = now();
	update(parent);
}

Item HFSWriteVolume::Impl::insert(const Named& where, mode_t mode, uid_t uid, gid_t gid)
{
	const bool folder = S_ISDIR(mode);
	if (where.name.empty())
		error(EEXIST, "HFS+ directory already exists");
	if (where.requireDirectory && !folder)
		error(ENOTDIR, "HFS+ path requires a directory");

	const uint32_t id = be(header.nextCatalogID);
	if (id == UINT32_MAX)
		error(ENOSPC, "HFS+ catalog IDs exhausted");
	Item item;
	item.key = where.key();
	auto& entry = item.entry.file;
	entry.recordType = be(folder ? RecordType::kHFSPlusFolderRecord : RecordType::kHFSPlusFileRecord);
	entry.flags = be(uint16_t(folder ? (binary ? HasFolderCount : 0) : HasThread));
	entry.fileID = be(id);
	entry.createDate = entry.contentModDate = entry.attributeModDate = entry.accessDate = now();
	entry.permissions.fileMode = be(uint16_t(mode));
	entry.permissions.ownerID = be(uint32_t(uid));
	entry.permissions.groupID = be(uint32_t(gid));
	if (S_ISLNK(mode))
	{
		entry.userInfo.fileType = be(uint32_t(kSymLinkFileType));
		entry.userInfo.fileCreator = be(uint32_t(kSymLinkCreator));
	}
	catalog.insert({item.key, entryBytes(item.entry)});
	putThread(item, false);
	updateParent(where.parent, 1, folder ? 1 : 0);
	header.nextCatalogID = be(id + 1);
	if (folder)
		header.folderCount = be(be(header.folderCount) + 1);
	else
		header.fileCount = be(be(header.fileCount) + 1);
	return item;
}

void HFSWriteVolume::Impl::move(Item& item, const Named& where)
{
	const auto old = item.key;
	item.key = where.key();
	if (old == item.key)
		return;
	if (!compareCatalog(old, item.key, binary))
		update(item);
	else
	{
		catalog.insert({item.key, entryBytes(item.entry)});
		catalog.erase(old);
	}
	putThread(item, true);
	const uint32_t parent = get32(old, 2);
	const int folders = isFolder(item.entry) ? 1 : 0;
	if (parent != where.parent)
	{
		updateParent(parent, -1, -folders);
		updateParent(where.parent, 1, folders);
	}
	else
		updateParent(parent, 0, 0);
}

void HFSWriteVolume::Impl::eraseEntry(const Item& item)
{
	const bool folder = isFolder(item.entry);
	catalog.erase(item.key);
	catalog.erase(catalogKey(cnid(item.entry)));
	updateParent(get32(item.key, 2), -1, folder ? -1 : 0);
	if (folder)
		header.folderCount = be(be(header.folderCount) - 1);
	else
		header.fileCount = be(be(header.fileCount) - 1);
}

void HFSWriteVolume::Impl::removeFile(Item item)
{
	for (bool resource : {false, true})
	{
		auto fork = fileFork(item, resource, true);
		release(fork);
	}
	for (const auto& key : attributeKeys(cnid(item.entry)))
		removeAttrKey(key);
	eraseEntry(item);
}

void HFSWriteVolume::Impl::retireFile(Item item)
{
	const CNID id = cnid(item.entry);
	if (!retained.count(id))
	{
		removeFile(std::move(item));
		return;
	}
	// Keep an ordinary catalog record in the TN1150 metadata directory
	// until the last file handle drops its reference.
	const auto directory = hiddenDirectory();
	move(item, {cnid(directory.entry), utf16("open-" + std::to_string(id), 255, false), false});
	item.entry.file.permissions.special.linkCount = 0;
	item.entry.file.attributeModDate = now();
	update(item);
}

void HFSWriteVolume::Impl::remove(Item item, bool directory)
{
	if (cnid(item.entry) == kHFSRootFolderID)
		error(EBUSY, "Cannot remove HFS+ root directory");
	if (directory != isFolder(item.entry))
		error(directory ? ENOTDIR : EISDIR, "HFS+ entry has the wrong type for removal");
	if (directory && item.entry.folder.valence)
		error(ENOTEMPTY, "HFS+ directory is not empty");
	keepFlags(item, false, true);
	if (directory)
	{
		for (const auto& key : attributeKeys(cnid(item.entry)))
			removeAttrKey(key);
		eraseEntry(item);
	}
	else if (indirect(item.entry))
	{
		auto inode = resolve(item);
		keepFlags(inode, false, true);
		const uint32_t links = be(inode.entry.file.permissions.special.linkCount);
		check(links > 0, "HFS+ indirect node has no links");
		eraseEntry(item);
		if (links == 1)
			retireFile(std::move(inode));
		else
		{
			inode.entry.file.permissions.special.linkCount = be(links - 1);
			inode.entry.file.attributeModDate = now();
			update(inode);
		}
	}
	else
		retireFile(std::move(item));
}

Item HFSWriteVolume::Impl::hiddenDirectory()
{
	const auto name = utf16(PrivateName, 255, false);
	if (catalog.find(catalogKey(kHFSRootFolderID, name)))
		return find(kHFSRootFolderID, name);
	Item dir = insert({kHFSRootFolderID, name, true}, S_IFDIR | 0700, 0, 0);
	// TN1150 identifies indirect files with the creation date of this metadata directory.
	dir.entry.folder.createDate = byID(kHFSRootFolderID).entry.folder.createDate;
	dir.entry.folder.userInfo.finderFlags = be(uint16_t(0x4000));
	update(dir);
	return dir;
}

Item HFSWriteVolume::Impl::indirectEntry(const Named& where, const Item& inode)
{
	Item item = insert(where, S_IFREG | 0644, 0, 0);
	item.entry.file.userInfo.fileType = be(uint32_t(kHardLinkFileType));
	item.entry.file.userInfo.fileCreator = be(uint32_t(kHFSPlusCreator));
	item.entry.file.permissions.special.iNodeNum = be(cnid(inode.entry));
	item.entry.file.createDate = hiddenDirectory().entry.folder.createDate;
	update(item);
	return item;
}

Name HFSWriteVolume::Impl::xname(const std::string& name) const
{
	if (name.empty() || name.find('\0') != std::string::npos)
		error(EINVAL, "Invalid HFS+ attribute name");
	return utf16(name, 127, false);
}

std::vector<Bytes> HFSWriteVolume::Impl::attributeKeys(uint32_t id) const
{
	std::vector<Bytes> keys;
	attrs.scan(attrKey(id), [&](const Record& item) {
		if (get32(item.key, 4) != id)
			return false;
		if (!get32(item.key, 8))
			keys.push_back(item.key);
		return true;
	});
	return keys;
}

Fork HFSWriteVolume::Impl::attributeFork(const Bytes& key, const Bytes& value, bool consume)
{
	std::vector<Bytes> keys;
	const auto fork = loadExtents(decode<HFSPlusForkData>(value, 8), [&](Fork& fork) {
		check(fork.runs.size() == 8, "Short first HFS+ attribute extent record");
		attrs.scan(key, [&](const Record& record) {
			if (record.key == key)
				return true;
			if (get32(key, 4) != get32(record.key, 4) || compareName(key, record.key, 12, true))
				return false;
			check(get32(record.key, 8) == fork.blocks && fork.runs.size() % 8 == 0 &&
				record.value.size() == 72 && get32(record.value, 0) == kHFSPlusAttrExtents,
				"Invalid HFS+ attribute extent record");
			appendExtents(fork, record.value, 8, 8);
			keys.push_back(record.key);
			return true;
		});
	});
	if (consume)
		for (const auto& k : keys)
			attrs.erase(k);
	return fork;
}

namespace
{
bool hasFinderInfo(const Item& item)
{
	const Bytes data = entryBytes(item.entry);
	constexpr size_t offset = offsetof(HFSPlusCatalogFile, userInfo);
	static const char zeros[32]{};
	return memcmp(data.data() + offset, zeros, sizeof(zeros)) != 0;
}

void assignFinderInfo(Item& item, const Bytes& data)
{
	constexpr size_t offset = offsetof(HFSPlusCatalogFile, userInfo);
	memcpy(reinterpret_cast<uint8_t*>(&item.entry) + offset, data.data(), data.size());
	if (S_ISLNK(be(item.entry.file.permissions.fileMode)))
	{
		item.entry.file.userInfo.fileType = be(uint32_t(kSymLinkFileType));
		item.entry.file.userInfo.fileCreator = be(uint32_t(kSymLinkCreator));
	}
}
}

Bytes HFSWriteVolume::Impl::getAttr(const Item& item, const std::string& name)
{
	if (name == FinderInfo)
	{
		if (!hasFinderInfo(item))
			error(ENODATA, "No HFS+ Finder information");
		const Bytes data = entryBytes(item.entry);
		const auto begin = data.begin() + offsetof(HFSPlusCatalogFile, userInfo);
		return Bytes(begin, begin + 32);
	}
	if (name == ResourceFork)
	{
		if (isFolder(item.entry) || !item.entry.file.resourceFork.logicalSize)
			error(ENODATA, "No HFS+ resource fork");
		const Fork fork = fileFork(item, true);
		if (fork.length > MaximumXattrSize)
			error(E2BIG, "HFS+ resource fork exceeds xattr limit");
		Bytes bytes(fork.length);
		copyOut(fork, 0, bytes.data(), bytes.size());
		return bytes;
	}
	const Bytes key = attrKey(cnid(item.entry), xname(name));
	const auto* record = attrs.find(key);
	if (!record)
		error(ENODATA, "No such HFS+ extended attribute");
	if (get32(record->value, 0) == kHFSPlusAttrInlineData)
	{
		const uint32_t length = get32(record->value, 12);
		check(length <= record->value.size() - 16, "Invalid inline HFS+ attribute size");
		return Bytes(record->value.begin() + 16, record->value.begin() + 16 + length);
	}
	const Fork fork = attributeFork(key, record->value);
	if (fork.length > MaximumXattrSize)
		error(E2BIG, "HFS+ extended attribute exceeds limit");
	Bytes bytes(fork.length);
	copyOut(fork, 0, bytes.data(), bytes.size());
	return bytes;
}

void HFSWriteVolume::Impl::removeAttrKey(const Bytes& key)
{
	const auto* record = attrs.find(key);
	if (!record)
		error(ENODATA, "No such HFS+ extended attribute");
	if (get32(record->value, 0) == kHFSPlusAttrForkData)
	{
		auto fork = attributeFork(key, record->value, true);
		release(fork);
	}
	attrs.erase(key);
}

void HFSWriteVolume::Impl::refreshAttrFlag(Item& item)
{
	uint16_t flags = be(item.entry.file.flags) & ~HasAttributes;
	if (!attributeKeys(cnid(item.entry)).empty())
		flags |= HasAttributes;
	item.entry.file.flags = be(flags);
	item.entry.file.attributeModDate = now();
	update(item);
}

void HFSWriteVolume::Impl::removeAttr(Item& item, const std::string& name)
{
	if (name == FinderInfo)
	{
		if (!hasFinderInfo(item))
			error(ENODATA, "No HFS+ Finder information");
		assignFinderInfo(item, Bytes(32));
	}
	else if (name == ResourceFork)
	{
		if (isFolder(item.entry) || !item.entry.file.resourceFork.logicalSize)
			error(ENODATA, "No HFS+ resource fork");
		auto fork = fileFork(item, true, true);
		resize(fork, 0);
		setFileFork(item, fork, true);
	}
	else
		removeAttrKey(attrKey(cnid(item.entry), xname(name)));
	refreshAttrFlag(item);
}

void HFSWriteVolume::Impl::validate()
{
	// TN1150. Account for each allocated block once, independently of the allocation bitmap.
	Bytes used(bitmap.size());
	uint32_t nused = 0;
	const auto mark = [&](uint32_t start, uint32_t count) {
		check(start < blocks && count <= blocks - start, "HFS+ used extent outside volume");
		for (uint32_t i = start; i < start + count; ++i)
		{
			check(!bit(used, i), "Overlapping HFS+ extents");
			setBit(used, i, true);
		}
		nused += count;
	};
	const auto own = [&](const Fork& fork) {
		for (const auto& run : fork.runs)
			mark(run.startBlock, run.blockCount);
	};
	const uint32_t tailBlocks = divideUp(1024, blockSize);
	mark(0, divideUp(1536, blockSize));
	mark(blocks - tailBlocks, tailBlocks);
	for (const Fork* fork : {&current.allocation, &current.catalog, &current.extents, &current.attrs})
		own(*fork);

	struct Counts { uint32_t valence = 0, folders = 0, links = 0; };
	std::map<uint32_t, Counts> children;
	std::map<uint32_t, Item> entries;
	std::set<uint32_t> threads;
	uint32_t files = 0, folders = 0;
	uint64_t foundOverflow = 0, accountedOverflow = 0;
	for (const Fork* fork : {&current.allocation, &current.catalog, &current.attrs})
		if (fork->runs.size() > 8)
			accountedOverflow += (fork->runs.size() - 1) / 8;
	extents.scan(extentKey(0, false), [&](const Record&) { ++foundOverflow; return true; });
	catalog.scan(catalogKey(0), [&](const Record& record) {
		const auto type = be(decode<RecordType>(record.value));
		const uint32_t parent = get32(record.key, 2);
		const std::string name = utf8(record.key, 6, false);
		if (type == RecordType::kHFSPlusFileThreadRecord || type == RecordType::kHFSPlusFolderThreadRecord)
		{
			check(name.empty() && threads.insert(parent).second, "Invalid HFS+ catalog thread key");
			return true;
		}
		check(!name.empty() && name.size() <= 1020 && name.find(':') == std::string::npos &&
			(name.find('\0') == std::string::npos || (parent == kHFSRootFolderID && name == PrivateName)),
			"Invalid HFS+ catalog name");
		Item item;
		item.key = record.key;
		const bool folder = type == RecordType::kHFSPlusFolderRecord;
		if (folder)
		{
			check(record.value.size() == sizeof(item.entry.folder), "Invalid HFS+ folder record size");
			item.entry.folder = decode<HFSPlusCatalogFolder>(record.value);
			check(S_ISDIR(be(item.entry.folder.permissions.fileMode)), "Invalid HFS+ folder mode");
		}
		else
		{
			check(type == RecordType::kHFSPlusFileRecord && record.value.size() == sizeof(item.entry.file),
				"Invalid HFS+ file record size");
			item.entry.file = decode<HFSPlusCatalogFile>(record.value);
			check(!S_ISDIR(be(item.entry.file.permissions.fileMode)), "Invalid HFS+ file mode");
			// The read-only volume handles decmpfs. Writable forks expose raw data.
			check(!(item.entry.file.permissions.ownerFlags & HFS_PERM_OFLAG_COMPRESSED),
				"Compressed HFS+ files require a read-only mount");
		}
		const uint32_t id = cnid(item.entry);
		check(id == kHFSRootFolderID || (id >= kHFSFirstUserCatalogNodeID && id < be(header.nextCatalogID)),
			"Invalid HFS+ catalog ID");
		check(entries.emplace(id, item).second, "Duplicate HFS+ catalog ID");
		if (id == kHFSRootFolderID)
			check(folder && parent == kHFSRootParentID, "Invalid HFS+ root folder");
		else
		{
			auto& n = children[parent];
			++n.valence;
			if (folder)
			{
				++n.folders;
				++folders;
			}
			else
				++files;
		}
		if (!folder)
			for (bool resource : {false, true})
			{
				const Fork fork = fileFork(item, resource);
				own(fork);
				if (fork.runs.size() > 8)
					accountedOverflow += (fork.runs.size() - 1) / 8;
			}
		if (indirect(item.entry))
		{
			const auto inode = resolve(item);
			check(!item.entry.file.dataFork.logicalSize && !item.entry.file.resourceFork.logicalSize,
				"HFS+ indirect link holds file data");
			++children[cnid(inode.entry)].links;
		}
		return true;
	});
	check(entries.count(kHFSRootFolderID) && entries.size() == threads.size() &&
		accountedOverflow == foundOverflow && files == be(header.fileCount) && folders == be(header.folderCount),
		"Invalid HFS+ catalog or extent counts");

	std::set<uint32_t> connected{kHFSRootFolderID};
	for (const auto& pair : entries)
	{
		const uint32_t id = pair.first;
		const Item& item = pair.second;
		const auto* thread = catalog.find(catalogKey(id));
		const auto type = uint16_t(isFolder(item.entry) ? RecordType::kHFSPlusFolderThreadRecord : RecordType::kHFSPlusFileThreadRecord);
		check(thread && thread->value.size() == item.key.size() + 2 && get16(thread->value, 0) == type &&
			!get16(thread->value, 2) &&
			memcmp(thread->value.data() + 4, item.key.data() + 2, item.key.size() - 2) == 0,
			"Invalid HFS+ catalog thread");
		const auto counts = children.find(id);
		const Counts n = counts == children.end() ? Counts{} : counts->second;
		if (isFolder(item.entry))
		{
			check(be(item.entry.folder.valence) == n.valence &&
				(!binary || be(item.entry.folder.reserved) == n.folders), "Invalid HFS+ directory valence");
		}
		else
			check(!n.valence && (!n.links || n.links == be(item.entry.file.permissions.special.linkCount)),
				"Invalid HFS+ hard link count");

		std::set<uint32_t> path;
		uint32_t cursor = id;
		while (!connected.count(cursor))
		{
			const auto found = entries.find(cursor);
			check(found != entries.end() && path.insert(cursor).second, "Invalid HFS+ catalog ancestry");
			cursor = get32(found->second.key, 2);
			const auto parent = entries.find(cursor);
			check(parent != entries.end() && isFolder(parent->second.entry), "Missing HFS+ catalog parent");
		}
		connected.insert(path.begin(), path.end());
	}
	uint64_t attrExtents = 0, accountedAttrExtents = 0;
	std::set<uint32_t> hasAttrs;
	attrs.scan(attrKey(0), [&](const Record& record) {
		const uint32_t id = get32(record.key, 4);
		const uint32_t start = get32(record.key, 8);
		const uint32_t type = get32(record.value, 0);
		const auto name = utf8(record.key, 12, false);
		check(entries.count(id) && !name.empty() && name.find('\0') == std::string::npos,
			"Invalid HFS+ extended attribute owner or name");
		if (start)
		{
			check(type == kHFSPlusAttrExtents, "Invalid HFS+ attribute continuation");
			++attrExtents;
		}
		else
		{
			hasAttrs.insert(id);
			if (type == kHFSPlusAttrInlineData)
			{
				const uint32_t length = get32(record.value, 12);
				check(length <= InlineLimit && record.value.size() == ((16U + length + 1U) & ~1U),
					"Invalid HFS+ inline attribute size");
			}
			else
			{
				check(type == kHFSPlusAttrForkData && record.value.size() == 88, "Unknown HFS+ attribute record type");
				const Fork fork = attributeFork(record.key, record.value);
				check(fork.length <= MaximumXattrSize, "Unsupported HFS+ attribute length");
				own(fork);
				if (fork.runs.size() > 8)
					accountedAttrExtents += (fork.runs.size() - 1) / 8;
			}
		}
		return true;
	});
	for (const auto& entry : entries)
		check(bool(be(entry.second.entry.file.flags) & HasAttributes) == bool(hasAttrs.count(entry.first)),
			"Invalid HFS+ catalog attribute flag");
	check(accountedAttrExtents == attrExtents, "Unreferenced HFS+ attribute extents");
	check(bitmap == used && be(header.freeBlocks) == blocks - nused, "HFS+ allocation bitmap disagrees with extents");
}

namespace
{
void checkGeometry(const std::shared_ptr<WritableStore>& store, VolumeRange range, uint32_t size, int code)
{
	if (!store || range.offset > store->length() || range.length > store->length() - range.offset ||
		range.offset % 512 || size < 512 || size > 65536 || (size & (size - 1)) ||
		range.length < MinLength || range.length % size || range.length / size > UINT32_MAX ||
		divideUp(range.length / size, 8) > MaxBitmapBytes)
		error(code, "Unsupported HFS+ volume geometry");
}
}

HFSWriteVolume::HFSWriteVolume(std::unique_ptr<Impl> impl) : m_impl(std::move(impl)) {}

HFSWriteVolume::~HFSWriteVolume()
{
	try { close(); }
	catch (const std::exception&) {}
}

void HFSWriteVolume::format(std::shared_ptr<WritableStore> store, VolumeRange range, const Format& options)
{
	checkGeometry(store, range, options.blockSize, EINVAL);
	if (store->m_volumeOpen.exchange(true))
		error(EBUSY, "HFS+ block store already has an open volume");
	std::unique_ptr<Impl> impl;
	try { impl.reset(new Impl(store, range, options.blockSize, options.caseSensitive)); }
	catch (...)
	{
		store->m_volumeOpen = false;
		throw;
	}
	impl->make(options);
}

std::unique_ptr<HFSWriteVolume> HFSWriteVolume::open(std::shared_ptr<WritableStore> store,
	VolumeRange range)
{
	HFSPlusVolumeHeader header;
	if (!store || range.offset > store->length() || range.length > store->length() - range.offset ||
		range.length < 1536 || store->read(&header, sizeof(header), range.offset + 1024) != sizeof(header))
		error(EROFS, "Cannot read HFS+ volume header");
	const bool binary = be(header.signature) == HFSX_SIGNATURE;
	check((binary || be(header.signature) == HFSP_SIGNATURE) && be(header.version) == (binary ? 5 : 4),
		"Not a standalone HFS+ or HFSX volume");
	const uint32_t size = be(header.blockSize);
	checkGeometry(store, range, size, EROFS);
	if (store->m_volumeOpen.exchange(true))
		error(EBUSY, "HFS+ block store already has an open volume");
	std::unique_ptr<Impl> impl;
	try { impl.reset(new Impl(store, range, size, binary)); }
	catch (...)
	{
		store->m_volumeOpen = false;
		throw;
	}
	try
	{
		impl->load();
	}
	catch (const StorageError& failure)
	{
		if (failure.code().value() != EROFS)
			throw StorageError(EROFS, failure.what());
		throw;
	}
	return std::unique_ptr<HFSWriteVolume>(new HFSWriteVolume(std::move(impl)));
}

std::unique_ptr<HFSWriteVolume> HFSWriteVolume::open(const std::string& path)
{
	auto backing = WritableStore::open(path);
	const auto range = findHFSPartition(backing);
	return open(std::move(backing), range);
}

namespace
{
class MountStore : public WritableStore
{
public:
	explicit MountStore(std::shared_ptr<Reader> reader) : m_reader(std::move(reader)) {}
	void enableWrites(std::shared_ptr<WritableStore> writer)
	{
		m_writer = std::move(writer);
		m_reader = m_writer;
	}
	int32_t read(void* data, int32_t count, uint64_t offset) override { return m_reader->read(data, count, offset); }
	uint64_t length() override { return m_reader->length(); }
	void write(const void* data, int32_t count, uint64_t offset) override { store().write(data, count, offset); }
	void grow(uint64_t size) override { store().grow(size); }
	void zero(uint64_t offset, uint64_t count) override { store().zero(offset, count); }
	void flush() override { store().flush(); }
private:
	WritableStore& store()
	{
		if (!m_writer)
			error(EROFS, "Image admission is read-only");
		return *m_writer;
	}
	std::shared_ptr<Reader> m_reader;
	std::shared_ptr<WritableStore> m_writer;
};
}

std::unique_ptr<HFSWriteVolume> HFSWriteVolume::openForMount(const std::string& path,
	std::shared_ptr<WritableStore>* mountLifetime, int expectedDescriptor)
{
	std::unique_ptr<HFSWriteVolume> volume;
	std::shared_ptr<MountStore> store;
	auto backing = WritableStore::openChecked(path, [&](const std::shared_ptr<Reader>& reader, StoreFormat type) {
		// An image with a UDIF trailer holds encoded or checksummed runs. UDRW images are plain disks.
		if (type == StoreFormat::Raw && DMGDisk::isDMG(reader))
			error(EROFS, "UDIF image is read-only");
		const auto range = findHFSPartition(reader);
		store = std::make_shared<MountStore>(reader);
		volume = open(store, range);
	}, expectedDescriptor);
	store->enableWrites(backing);
	if (mountLifetime)
		*mountLifetime = std::move(backing);
	return volume;
}

HFSWriteVolume::Entry HFSWriteVolume::stat(const Reference& path)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	return v.describe(v.at(path));
}

std::map<std::string, HFSWriteVolume::Entry> HFSWriteVolume::listDirectory(const Reference& path)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	const auto item = v.at(path);
	if (!isFolder(item.entry))
		error(ENOTDIR, "HFS+ entry is not a directory");
	std::map<std::string, Entry> entries;
	const uint32_t id = cnid(item.entry);
	v.catalog.scan(catalogKey(id), [&](const Record& record) {
		if (get32(record.key, 2) != id)
			return false;
		const auto name = utf8(record.key, 6, true);
		if (!name.empty() && name != PrivateName)
		{
			const Name search = leafName(name);
			entries.emplace(name, v.describe(v.resolve(v.find(id, search))));
		}
		return true;
	});
	return entries;
}

int32_t HFSWriteVolume::read(const Reference& path, void* data, int32_t count, uint64_t offset, bool resource)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	if (count < 0 || (count && !data))
		error(EINVAL, "Invalid HFS+ read buffer");
	const auto item = v.at(path);
	if (isFolder(item.entry))
		error(EISDIR, "Cannot read HFS+ directory data");
	const auto fork = v.fileFork(item, resource);
	if (offset >= fork.length)
		return 0;
	count = std::min<uint64_t>(count, fork.length - offset);
	v.copyOut(fork, offset, data, count);
	return count;
}

std::string HFSWriteVolume::readlink(const Reference& path)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	const auto item = v.at(path);
	if (!S_ISLNK(be(item.entry.file.permissions.fileMode)))
		error(EINVAL, "HFS+ entry is not a symbolic link");
	const auto fork = v.fileFork(item, false);
	check(fork.length <= 1024 * 1024, "HFS+ symbolic link target is too long");
	std::string target(fork.length, '\0');
	if (!target.empty())
		v.copyOut(fork, 0, &target[0], target.size());
	return target;
}

struct statvfs HFSWriteVolume::statfs()
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	struct statvfs result{};
	result.f_bsize = result.f_frsize = v.blockSize;
	result.f_blocks = v.blocks;
	result.f_bfree = v.freeBlocks();
	result.f_bavail = v.availableBlocks();
	result.f_files = uint64_t(be(v.header.fileCount)) + be(v.header.folderCount) + 1;
	result.f_ffree = result.f_favail = UINT32_MAX - be(v.header.nextCatalogID);
	result.f_namemax = 255;
	return result;
}

HFSWriteVolume::Entry HFSWriteVolume::create(const Reference& path, mode_t mode, uid_t uid, gid_t gid)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	Item item;
	v.mutate([&] { item = v.insert(v.destination(path), S_IFREG | (mode & 07777), uid, gid); });
	return v.describe(item);
}

HFSWriteVolume::Entry HFSWriteVolume::mkdir(const Reference& path, mode_t mode, uid_t uid, gid_t gid)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	Item item;
	v.mutate([&] { item = v.insert(v.destination(path), S_IFDIR | (mode & 07777), uid, gid); });
	return v.describe(item);
}

namespace
{
void checkRemovePath(const HFSWriteVolume::Reference& reference)
{
	if (reference.kind() == HFSWriteVolume::Reference::Kind::Inode)
		error(EINVAL, "Namespace changes require a parent and name");
	const auto& path = reference.name();
	const auto end = path.find_last_not_of('/');
	if (end == std::string::npos)
		return;
	const auto slash = path.find_last_of('/', end);
	const auto component = path.substr(slash == std::string::npos ? 0 : slash + 1,
		slash == std::string::npos ? end + 1 : end - slash);
	if (component == "." || component == "..")
		error(EINVAL, "Cannot remove or rename an HFS+ dot entry");
}
}

void HFSWriteVolume::unlink(const Reference& path)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	checkRemovePath(path);
	v.mutate([&] { v.remove(v.at(path, false), false); });
}

void HFSWriteVolume::rmdir(const Reference& path)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	checkRemovePath(path);
	v.mutate([&] { v.remove(v.at(path, false), true); });
}

void HFSWriteVolume::rename(const Reference& from, const Reference& to)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	checkRemovePath(from);
	checkRemovePath(to);
	v.mutate([&] {
		Item item = v.at(from, false);
		const Named where = v.destination(to);
		if (cnid(item.entry) == kHFSRootFolderID || where.name.empty())
			error(EBUSY, "Cannot rename HFS+ root or a dot entry");
		const bool folder = isFolder(item.entry);
		if (where.requireDirectory && !folder)
			error(ENOTDIR, "HFS+ destination requires a directory");
		v.keepFlags(v.resolve(item), false, true);
		if (folder)
		{
			uint32_t parent = where.parent;
			while (parent != kHFSRootFolderID)
			{
				if (parent == cnid(item.entry))
					error(EINVAL, "Cannot move an HFS+ directory into itself");
				parent = get32(v.byID(parent).key, 2);
			}
		}
		const Bytes dest = where.key();
		if (v.catalog.find(dest))
		{
			const auto target = v.find(where.parent, where.name);
			if (cnid(target.entry) != cnid(item.entry))
			{
				if (cnid(v.resolve(target).entry) == cnid(v.resolve(item).entry))
					return;
				if (folder != isFolder(target.entry))
					error(folder ? ENOTDIR : EISDIR, "HFS+ rename destination has a different type");
				v.remove(target, folder);
			}
		}
		if (item.key == dest)
			return;
		v.move(item, where);
		item.entry.file.attributeModDate = now();
		v.update(item);
	});
}

HFSWriteVolume::Entry HFSWriteVolume::symlink(const std::string& target, const Reference& path, uid_t uid, gid_t gid)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	if (target.empty() || target.find('\0') != std::string::npos)
		error(EINVAL, "Invalid HFS+ symbolic link target");
	if (target.size() > 1024 * 1024)
		error(ENAMETOOLONG, "HFS+ symbolic link target is too long");
	Fork fork;
	Item item;
	v.mutate([&] {
		fork = {};
		item = v.insert(v.destination(path), S_IFLNK | 0777, uid, gid);
		v.resize(fork, target.size());
		v.setFileFork(item, fork, false);
	}, [&] { v.copyIn(fork, 0, target.data(), target.size()); });
	return v.describe(item);
}

void HFSWriteVolume::link(const Reference& from, const Reference& to)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.mutate([&] {
		auto item = v.at(from, false);
		const auto where = v.destination(to);
		if (isFolder(item.entry))
			error(EPERM, "Cannot hard link an HFS+ directory");
		v.keepFlags(v.resolve(item));
		const auto id = cnid(item.entry);
		if (v.privateEntry(item, "open-" + std::to_string(id)))
			error(ENOENT, "Cannot link an unlinked HFS+ file");
		if (indirect(item.entry))
			item = v.resolve(item);
		else if (!v.privateEntry(item, "iNode" + std::to_string(id)))
		{
			const auto dir = v.hiddenDirectory();
			const uint32_t id = cnid(item.entry);
			const Bytes old = item.key;
			const auto nodeName = utf16("iNode" + std::to_string(id), 255, false);
			Named oldPath{get32(old, 2), {}, false};
			for (size_t i = 8; i < old.size(); i += 2)
				oldPath.name.push_back(get16(old, i));
			v.move(item, {cnid(dir.entry), nodeName, false});
			item.entry.file.permissions.special.linkCount = be(uint32_t(1));
			v.indirectEntry(oldPath, item);
		}
		v.indirectEntry(where, item);
		const uint32_t links = be(item.entry.file.permissions.special.linkCount);
		if (links == UINT32_MAX)
			error(EMLINK, "HFS+ hard link count exhausted");
		item.entry.file.permissions.special.linkCount = be(links + 1);
		item.entry.file.attributeModDate = now();
		v.update(item);
	});
}

int32_t HFSWriteVolume::write(const Reference& path, const void* data, int32_t count, uint64_t offset, bool resource, bool append)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	if (count < 0 || (count && !data))
		error(EINVAL, "Invalid HFS+ write buffer");
	if (offset > UINT64_MAX - uint32_t(count))
		error(EFBIG, "HFS+ write offset overflow");
	const auto item = v.at(path);
	if (isFolder(item.entry))
		error(EISDIR, "Cannot write HFS+ directory data");
	if (!S_ISREG(be(item.entry.file.permissions.fileMode)))
		error(EINVAL, "HFS+ entry is not a regular file");
	if (!count)
		return 0;
	Fork fork;
	uint64_t oldLength = 0;
	v.mutate([&] {
		fork = v.fileFork(item, resource, true);
		oldLength = fork.length;
		if (append)
			offset = oldLength;
		if (offset > uint64_t(INT64_MAX) - uint32_t(count))
			error(EFBIG, "HFS+ file offset exceeds the supported range");
		v.keepFlags(item, offset == oldLength);
		v.resize(fork, std::max(oldLength, offset + count));
		auto updated = item;
		updated.entry.file.contentModDate = updated.entry.file.attributeModDate = now();
		updated.entry.file.permissions.fileMode = be(uint16_t(be(updated.entry.file.permissions.fileMode) & ~(S_ISUID | S_ISGID)));
		v.setFileFork(updated, fork, resource);
	}, [&] {
		v.zero(fork, oldLength, offset);
		v.copyIn(fork, offset, data, count);
	});
	return count;
}

HFSWriteVolume::Entry HFSWriteVolume::setattr(const Reference& path, const Attributes& attributes, bool resource)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	Item item = v.at(path);
	if (!attributes.fields)
		return v.describe(item);
	if ((attributes.fields & Attributes::Size) && attributes.size > uint64_t(INT64_MAX))
		error(EFBIG, "HFS+ file size exceeds the supported range");
	Fork fork;
	uint64_t oldLength = 0;
	v.mutate([&] {
		item = v.at(path);
		v.keepFlags(item);
		auto& p = item.entry.file.permissions;
		if (attributes.fields & Attributes::Size)
		{
			if (isFolder(item.entry))
				error(EISDIR, "Cannot truncate HFS+ directory");
			if (!S_ISREG(be(p.fileMode)))
				error(EINVAL, "HFS+ entry is not a regular file");
			fork = v.fileFork(item, resource, true);
			oldLength = fork.length;
			v.resize(fork, attributes.size);
			item.entry.file.contentModDate = now();
		}
		if (attributes.fields & Attributes::Mode)
			p.fileMode = be(uint16_t((be(p.fileMode) & S_IFMT) | (attributes.mode & 07777)));
		if (attributes.fields & Attributes::Owner)
			p.ownerID = be(uint32_t(attributes.uid));
		if (attributes.fields & Attributes::Group)
			p.groupID = be(uint32_t(attributes.gid));
		if (!isFolder(item.entry) && (attributes.fields & (Attributes::Owner | Attributes::Group | Attributes::Size)))
			p.fileMode = be(uint16_t(be(p.fileMode) & ~(S_ISUID | S_ISGID)));
		if (attributes.fields & Attributes::Access)
			item.entry.file.accessDate = diskTime(attributes.times.access);
		if (attributes.fields & Attributes::Modification)
			item.entry.file.contentModDate = diskTime(attributes.times.modification);
		if (attributes.fields & Attributes::Creation)
			item.entry.file.createDate = diskTime(attributes.times.creation);
		item.entry.file.attributeModDate = now();
		if (attributes.fields & Attributes::Size)
			v.setFileFork(item, fork, resource);
		else
			v.update(item);
	}, [&] {
		if (attributes.fields & Attributes::Size)
			v.zero(fork, oldLength, attributes.size);
	});
	return v.describe(item);
}

void HFSWriteVolume::truncate(const std::string& path, uint64_t length, bool resource)
{
	Attributes changes;
	changes.fields = Attributes::Size;
	changes.size = length;
	setattr(Reference::path(path), changes, resource);
}

void HFSWriteVolume::chmod(const std::string& path, mode_t mode)
{
	Attributes changes;
	changes.fields = Attributes::Mode;
	changes.mode = mode;
	setattr(Reference::path(path), changes);
}

void HFSWriteVolume::chown(const std::string& path, uid_t uid, gid_t gid)
{
	Attributes changes;
	changes.fields = (uid != uid_t(-1) ? Attributes::Owner : 0) | (gid != gid_t(-1) ? Attributes::Group : 0);
	changes.uid = uid;
	changes.gid = gid;
	setattr(Reference::path(path), changes);
}

void HFSWriteVolume::utimes(const std::string& path, const Times& times)
{
	Attributes changes;
	changes.fields = Attributes::Access | Attributes::Modification | Attributes::Creation;
	changes.times = times;
	setattr(Reference::path(path), changes);
}

void HFSWriteVolume::chflags(const Reference& path, uint32_t flags)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	if (flags & ~SettableFlags)
		error(EINVAL, "Unsupported HFS+ BSD flags");
	v.mutate([&] {
		auto item = v.at(path);
		auto& p = item.entry.file.permissions;
		p.ownerFlags = flags;
		p.adminFlags = flags >> 16;
		item.entry.file.attributeModDate = now();
		v.update(item);
	});
}

std::vector<std::string> HFSWriteVolume::listXattr(const Reference& path)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	const auto item = v.at(path);
	std::vector<std::string> names;
	for (const auto& key : v.attributeKeys(cnid(item.entry)))
		names.push_back(utf8(key, 12, false));
	if (hasFinderInfo(item))
		names.emplace_back(FinderInfo);
	if (!isFolder(item.entry) && item.entry.file.resourceFork.logicalSize)
		names.emplace_back(ResourceFork);
	return names;
}

Bytes HFSWriteVolume::getXattr(const Reference& path, const std::string& name)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	return v.getAttr(v.at(path), name);
}

void HFSWriteVolume::setXattr(const Reference& path, const std::string& name, const Bytes& data, XattrMode mode)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	if (data.size() > MaximumXattrSize)
		error(E2BIG, "HFS+ extended attribute exceeds 1 MiB");
	Fork fork;
	v.mutate([&] {
		fork = {};
		auto item = v.at(path);
		v.keepFlags(item);
		if (name == ResourceFork && isFolder(item.entry))
			error(EISDIR, "HFS+ folders do not have resource forks");
		const auto id = cnid(item.entry);
		const Bytes key = name == FinderInfo || name == ResourceFork ? Bytes{} : attrKey(id, v.xname(name));
		const bool exists = name == FinderInfo ? hasFinderInfo(item) :
			name == ResourceFork ? item.entry.file.resourceFork.logicalSize != 0 : v.attrs.find(key) != nullptr;
		if (mode == XattrMode::Create && exists)
			error(EEXIST, "HFS+ extended attribute already exists");
		if (mode == XattrMode::Replace && !exists)
			error(ENODATA, "No such HFS+ extended attribute");
		if (name == FinderInfo)
		{
			if (data.size() != 32)
				error(EINVAL, "HFS+ Finder information must be 32 bytes");
			assignFinderInfo(item, data);
			if (indirect(item.entry))
				error(EINVAL, "HFS+ Finder information uses the reserved indirect link type");
		}
		else if (name == ResourceFork)
		{
			auto old = v.fileFork(item, true, true);
			v.resize(old, 0);
			v.resize(fork, data.size());
			v.setFileFork(item, fork, true);
		}
		else
		{
			if (exists)
				v.removeAttrKey(key);
			if (data.size() <= InlineLimit)
			{
				Bytes bytes((16 + data.size() + 1) & ~size_t(1));
				put32(bytes, 0, kHFSPlusAttrInlineData);
				put32(bytes, 12, data.size());
				std::copy(data.begin(), data.end(), bytes.begin() + 16);
				v.attrs.insert({key, std::move(bytes)});
			}
			else
			{
				v.resize(fork, data.size());
				Bytes bytes(88);
				put32(bytes, 0, kHFSPlusAttrForkData);
				const auto first = diskFork(fork);
				memcpy(bytes.data() + 8, &first, sizeof(first));
				v.attrs.insert({key, std::move(bytes)});
				uint32_t start = 0;
				for (size_t i = 0; i < fork.runs.size(); i += 8)
				{
					Bytes overflow(72);
					put32(overflow, 0, kHFSPlusAttrExtents);
					for (size_t j = 0; j < 8 && i + j < fork.runs.size(); ++j)
					{
						const auto run = fork.runs[i + j];
						put32(overflow, 8 + j * 8, run.startBlock);
						put32(overflow, 12 + j * 8, run.blockCount);
					}
					if (i)
						v.attrs.insert({attrKey(id, v.xname(name), start), std::move(overflow)});
					for (size_t j = 0; j < 8 && i + j < fork.runs.size(); ++j)
						start += fork.runs[i + j].blockCount;
				}
			}
		}
		v.refreshAttrFlag(item);
	}, [&] {
		if (fork.length)
			v.copyIn(fork, 0, data.data(), data.size());
	});
}

void HFSWriteVolume::removeXattr(const Reference& path, const std::string& name)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.mutate([&] {
		auto item = v.at(path);
		v.keepFlags(item);
		v.removeAttr(item, name);
	});
}

HFSWriteVolume::Entry HFSWriteVolume::stat(const std::string& path)
{
	return stat(Reference::path(path));
}

std::map<std::string, HFSWriteVolume::Entry> HFSWriteVolume::listDirectory(const std::string& path)
{
	return listDirectory(Reference::path(path));
}

int32_t HFSWriteVolume::read(const std::string& path, void* data, int32_t count, uint64_t offset, bool resource)
{
	return read(Reference::path(path), data, count, offset, resource);
}

std::string HFSWriteVolume::readlink(const std::string& path)
{
	return readlink(Reference::path(path));
}

void HFSWriteVolume::create(const std::string& path, mode_t mode, uid_t uid, gid_t gid)
{
	create(Reference::path(path), mode, uid, gid);
}

void HFSWriteVolume::mkdir(const std::string& path, mode_t mode, uid_t uid, gid_t gid)
{
	mkdir(Reference::path(path), mode, uid, gid);
}

void HFSWriteVolume::unlink(const std::string& path)
{
	unlink(Reference::path(path));
}

void HFSWriteVolume::rmdir(const std::string& path)
{
	rmdir(Reference::path(path));
}

void HFSWriteVolume::rename(const std::string& from, const std::string& to)
{
	rename(Reference::path(from), Reference::path(to));
}

void HFSWriteVolume::symlink(const std::string& target, const std::string& path, uid_t uid, gid_t gid)
{
	symlink(target, Reference::path(path), uid, gid);
}

void HFSWriteVolume::link(const std::string& from, const std::string& to)
{
	link(Reference::path(from), Reference::path(to));
}

int32_t HFSWriteVolume::write(const std::string& path, const void* data, int32_t count, uint64_t offset, bool resource)
{
	return write(Reference::path(path), data, count, offset, resource);
}

void HFSWriteVolume::chflags(const std::string& path, uint32_t flags)
{
	chflags(Reference::path(path), flags);
}

std::vector<std::string> HFSWriteVolume::listXattr(const std::string& path)
{
	return listXattr(Reference::path(path));
}

Bytes HFSWriteVolume::getXattr(const std::string& path, const std::string& name)
{
	return getXattr(Reference::path(path), name);
}

void HFSWriteVolume::setXattr(const std::string& path, const std::string& name, const Bytes& data, XattrMode mode)
{
	setXattr(Reference::path(path), name, data, mode);
}

void HFSWriteVolume::removeXattr(const std::string& path, const std::string& name)
{
	removeXattr(Reference::path(path), name);
}


HFSWriteVolume::CNID HFSWriteVolume::parent(CNID directory)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	const auto item = v.at(Reference::inode(directory));
	if (!isFolder(item.entry))
		error(ENOTDIR, "HFS+ entry is not a directory");
	return directory == Root ? Root : get32(item.key, 2);
}

std::string HFSWriteVolume::displayName(const std::string& name)
{
	if (std::all_of(name.begin(), name.end(), [](unsigned char ch) { return ch < 128; }))
		return name;
	const Name units = utf16(name, 255, false);
	const std::vector<UChar> input(units.begin(), units.end());
	UErrorCode status = U_ZERO_ERROR;
	const auto* normalizer = unorm2_getNFCInstance(&status);
	if (U_FAILURE(status))
		error(EIO, "Cannot open the Unicode normalizer");
	std::array<UChar, 255> normalized;
	const int32_t count = unorm2_normalize(normalizer, input.data(), input.size(),
		normalized.data(), normalized.size(), &status);
	if (status == U_BUFFER_OVERFLOW_ERROR)
		return name;
	if (U_FAILURE(status))
		error(EIO, "Cannot compose an HFS+ name");
	std::array<char, 4 * 255> buffer;
	int32_t length = 0;
	u_strToUTF8(buffer.data(), buffer.size(), &length, normalized.data(), count, &status);
	if (U_FAILURE(status))
		error(EIO, "Cannot encode a composed HFS+ name");
	const std::string result(buffer.data(), length);
	// TN1150 exempts some code points from decomposition. Preserve their keys.
	try
	{
		return result == name || leafName(result) == leafName(name) ? result : name;
	}
	catch (const StorageError& failure)
	{
		if (failure.code().value() != ENAMETOOLONG)
			throw;
		return name;
	}
}

void HFSWriteVolume::checkWrite(CNID id, bool append)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyWritable();
	v.keepFlags(v.at(Reference::inode(id)), append);
}

uint64_t HFSWriteVolume::resourceSize(CNID id)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	const auto item = v.at(Reference::inode(id));
	return isFolder(item.entry) || (item.entry.file.permissions.ownerFlags & HFS_PERM_OFLAG_COMPRESSED)
		? 0 : be(item.entry.file.resourceFork.logicalSize);
}

std::vector<uint8_t> HFSWriteVolume::visibleFinderInfo(CNID id)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	Bytes data(32);
	getXattrFinderInfo(v.at(Reference::inode(id)).entry, data.data());
	if (std::all_of(data.begin(), data.end(), [](uint8_t byte) { return byte == 0; }))
		error(ENODATA, "No visible HFS+ Finder information");
	return data;
}

void HFSWriteVolume::retain(CNID id)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	if (isFolder(v.at(Reference::inode(id)).entry))
		error(EISDIR, "Cannot retain an HFS+ directory as a file");
	++v.retained[id];
}

void HFSWriteVolume::release(CNID id)
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	const auto handle = v.retained.find(id);
	if (handle == v.retained.end())
		error(EBADF, "HFS+ file has no retained handle");
	if (handle->second > 1)
	{
		--handle->second;
		return;
	}
	const auto item = v.byID(id);
	if (v.privateEntry(item, "open-" + std::to_string(id)))
		v.mutate([&] { v.removeFile(item); });
	v.retained.erase(handle);
}

void HFSWriteVolume::flush()
{
	std::lock_guard<std::mutex> lock(m_impl->mutex);
	m_impl->flush();
}

void HFSWriteVolume::close()
{
	std::lock_guard<std::mutex> lock(m_impl->mutex);
	m_impl->close();
}

bool HFSWriteVolume::writeFailed()
{
	std::lock_guard<std::mutex> lock(m_impl->mutex);
	return m_impl->poisoned;
}

void HFSWriteVolume::abandon()
{
	std::lock_guard<std::mutex> lock(m_impl->mutex);
	if (m_impl->store)
	{
		m_impl->store->m_volumeOpen = false;
		m_impl->store.reset();
	}
}

std::string HFSWriteVolume::volumeName()
{
	auto& v = *m_impl;
	std::lock_guard<std::mutex> lock(v.mutex);
	v.verifyOpen();
	return utf8(v.byID(Root).key, 6, true);
}

bool HFSWriteVolume::waitForMountClose(int fd, bool bundle, unsigned seconds)
{
	std::shared_ptr<void> lock;
	const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
	while (!lock)
	{
		try { lock = lockImageForMount(fd, bundle); }
		catch (const StorageError& failure)
		{
			if (failure.code().value() != EBUSY)
				throw;
			if (std::chrono::steady_clock::now() >= end)
				return false;
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
	}
	std::shared_ptr<Reader> reader;
	if (bundle)
		reader = openSparseBundle(fd);
	else
	{
		auto file = std::make_shared<FileReader>(fd);
		reader = openSparseImage(file);
		if (!reader)
			reader = file;
	}
	const auto range = findHFSPartition(reader);
	HFSPlusVolumeHeader primary{}, alternate{};
	if (range.length < 2048 || reader->read(&primary, sizeof(primary), range.offset + 1024) != sizeof(primary) ||
		reader->read(&alternate, sizeof(alternate), range.offset + range.length - 1024) != sizeof(alternate) ||
		!(be(primary.attributes) & Unmounted) || (be(primary.attributes) & Inconsistent) ||
		memcmp(&primary, &alternate, sizeof(primary)))
		error(EIO, "The writable mount did not close cleanly");
	return true;
}
