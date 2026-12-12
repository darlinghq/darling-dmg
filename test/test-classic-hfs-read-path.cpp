// SPDX-License-Identifier: GPL-3.0-or-later

#include "DiskImage.h"
#include "apm.h"
#include "be.h"
#include "dmg.h"
#include "exceptions.h"
#include "hfs.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <stdexcept>
#include <vector>
#include <unistd.h>
#include <zlib.h>

namespace
{
constexpr size_t SectorSize = 512;
constexpr size_t MDBOffset = 2 * SectorSize;
const std::string FinderInfo = "com.apple.FinderInfo";
const std::string ResourceFork = "com.apple.ResourceFork";
const std::string ForkSuffix = "#..namedfork#rsrc";
using Bytes = std::vector<uint8_t>;

void check(bool condition, const char* message)
{
	if (!condition)
		throw std::runtime_error(message);
}

template <typename Error, typename Function>
void expectError(Function operation, const char* message)
{
	try
	{
		operation();
	}
	catch (const Error&)
	{
		return;
	}
	throw std::runtime_error(message);
}

Bytes bytes(const std::string& value)
{
	return Bytes(value.begin(), value.end());
}

Bytes loadFixture(const char* path)
{
	std::unique_ptr<gzFile_s, decltype(&gzclose)> input(gzopen(path, "rb"), gzclose);
	check(bool(input), "cannot open HFS fixture");
	Bytes data;
	std::array<uint8_t, 32768> chunk;
	int count;
	while ((count = gzread(input.get(), chunk.data(), chunk.size())) > 0)
		data.insert(data.end(), chunk.begin(), chunk.begin() + count);
	check(count == 0 && gzeof(input.get()), "cannot decompress HFS fixture");
	return data;
}

class TempImage
{
public:
	explicit TempImage(const Bytes& data)
	{
		const int fd = mkstemp(m_path);
		check(fd >= 0, "cannot create temporary image");
		size_t written = 0;
		while (written < data.size())
		{
			const ssize_t count = write(fd, data.data() + written, data.size() - written);
			if (count < 0 && errno == EINTR)
				continue;
			if (count <= 0)
				break;
			written += count;
		}
		const int closeResult = close(fd);
		if (written != data.size() || closeResult != 0)
		{
			unlink(m_path);
			throw std::runtime_error("cannot write temporary image");
		}
	}

	~TempImage() { unlink(m_path); }
	TempImage(const TempImage&) = delete;
	TempImage& operator=(const TempImage&) = delete;
	const char* path() const { return m_path; }

private:
	char m_path[32] = "/tmp/darling-hfs-test-XXXXXX";
};

Bytes makeAPM(const Bytes& volume, const Bytes& second = {})
{
	const uint32_t firstSector = 8;
	const uint32_t sectors = volume.size() / SectorSize;
	const uint32_t secondSectors = second.size() / SectorSize;
	Bytes image((firstSector + sectors + secondSectors) * SectorSize);

	Block0 driver{};
	driver.sbSig = htobe16(BLOCK0_SIGNATURE);
	driver.sbBlkSize = htobe16(SectorSize);
	driver.sbBlkCount = htobe32(firstSector + sectors + secondSectors);
	memcpy(image.data(), &driver, sizeof(driver));

	DPME entry{};
	entry.dpme_signature = htobe16(DPME_SIGNATURE);
	entry.dpme_map_entries = htobe32(second.empty() ? 2 : 3);
	entry.dpme_pblock_start = htobe32(1);
	entry.dpme_pblocks = htobe32(firstSector - 1);
	entry.dpme_lblocks = entry.dpme_pblocks;
	std::strcpy(entry.dpme_name, "Partition map");
	std::strcpy(entry.dpme_type, "Apple_partition_map");
	memcpy(image.data() + SectorSize, &entry, sizeof(entry));

	entry.dpme_pblock_start = htobe32(firstSector);
	entry.dpme_pblocks = htobe32(sectors);
	entry.dpme_lblocks = entry.dpme_pblocks;
	std::strcpy(entry.dpme_name, "Classic");
	std::strcpy(entry.dpme_type, "Apple_HFS");
	memcpy(image.data() + 2 * SectorSize, &entry, sizeof(entry));
	std::copy(volume.begin(), volume.end(), image.begin() + firstSector * SectorSize);
	if (!second.empty())
	{
		entry.dpme_pblock_start = htobe32(firstSector + sectors);
		entry.dpme_pblocks = htobe32(secondSectors);
		entry.dpme_lblocks = entry.dpme_pblocks;
		std::strcpy(entry.dpme_name, "Plus");
		memcpy(image.data() + 3 * SectorSize, &entry, sizeof(entry));
		std::copy(second.begin(), second.end(), image.begin() + (firstSector + sectors) * SectorSize);
	}
	return image;
}

std::string base64(const Bytes& data)
{
	const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string encoded;
	for (size_t offset = 0; offset < data.size(); offset += 3)
	{
		uint32_t value = uint32_t(data[offset]) << 16;
		if (offset + 1 < data.size())
			value |= uint32_t(data[offset + 1]) << 8;
		if (offset + 2 < data.size())
			value |= data[offset + 2];
		encoded.push_back(alphabet[value >> 18]);
		encoded.push_back(alphabet[(value >> 12) & 63]);
		encoded.push_back(offset + 1 < data.size() ? alphabet[(value >> 6) & 63] : '=');
		encoded.push_back(offset + 2 < data.size() ? alphabet[value & 63] : '=');
	}
	return encoded;
}

Bytes makeUDIF(const Bytes& volume, const std::string& name)
{
	uLongf compLength = compressBound(volume.size());
	Bytes image(compLength);
	check(compress2(image.data(), &compLength, volume.data(), volume.size(), 6) == Z_OK,
		"cannot compress HFS fixture");
	image.resize(compLength);

	const uint64_t sectors = volume.size() / SectorSize;
	BLKXTable table{};
	table.fUDIFBlocksSignature = htobe32(0x6d697368);
	table.infoVersion = htobe32(1);
	table.sectorCount = htobe64(sectors);
	table.blocksRunCount = htobe32(2);
	BLKXRun run{};
	run.type = htobe32(uint32_t(RunType::Zlib));
	run.sectorCount = htobe64(sectors);
	run.compLength = htobe64(compLength);
	BLKXRun terminator{};
	terminator.type = htobe32(uint32_t(RunType::Terminator));
	terminator.sectorStart = htobe64(sectors);

	Bytes blkx(sizeof(table) + sizeof(run) + sizeof(terminator));
	memcpy(blkx.data(), &table, sizeof(table));
	memcpy(blkx.data() + sizeof(table), &run, sizeof(run));
	memcpy(blkx.data() + sizeof(table) + sizeof(run), &terminator, sizeof(terminator));
	const std::string xml =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
		"<key>resource-fork</key><dict><key>blkx</key><array><dict>"
		"<key>ID</key><string>0</string><key>Name</key><string>" + name +
		"</string><key>Data</key><data>" + base64(blkx) + "</data>"
		"</dict></array></dict></dict></plist>\n";

	UDIFResourceFile trailer{};
	trailer.fUDIFSignature = htobe32(UDIF_SIGNATURE);
	trailer.fUDIFVersion = htobe32(4);
	trailer.fUDIFHeaderSize = htobe32(SectorSize);
	trailer.fUDIFDataForkLength = htobe64(image.size());
	trailer.fUDIFXMLOffset = trailer.fUDIFDataForkLength;
	trailer.fUDIFXMLLength = htobe64(xml.size());
	trailer.fUDIFSectorCount = htobe64(sectors);
	image.insert(image.end(), xml.begin(), xml.end());
	const size_t trailerOffset = image.size();
	image.resize(trailerOffset + SectorSize);
	memcpy(image.data() + trailerOffset, &trailer, sizeof(trailer));
	return image;
}

Bytes read(const std::shared_ptr<Reader>& fork, size_t count, uint64_t offset)
{
	Bytes data(count);
	const auto size = fork->read(data.data(), data.size(), offset);
	check(size >= 0 && size_t(size) <= count, "fork read failed");
	data.resize(size);
	return data;
}

// Original one-file image built from TN1150. All supported HFS dispatch paths
// must reach the inner catalog and its data fork.
constexpr size_t PlusBlockSize = 4096;
const std::string PlusContent = "Data in the HFS Plus volume\n";
const std::string PlusCompanion = "Real catalog file\n";

void put16(uint8_t* output, uint16_t value)
{
	const uint16_t encoded = htobe16(value);
	memcpy(output, &encoded, sizeof(encoded));
}

void plusTreeHeader(uint8_t* output, uint16_t maxKeyLength, unsigned records, bool binary)
{
	BTNodeDescriptor descriptor{};
	descriptor.kind = NodeKind::kBTHeaderNode;
	descriptor.numRecords = htobe16(3);
	memcpy(output, &descriptor, sizeof(descriptor));
	BTHeaderRec tree{};
	tree.treeDepth = htobe16(records ? 1 : 0);
	tree.rootNode = htobe32(records ? 1 : 0);
	tree.leafRecords = htobe32(records);
	tree.firstLeafNode = tree.rootNode;
	tree.lastLeafNode = tree.rootNode;
	tree.nodeSize = htobe16(PlusBlockSize);
	tree.maxKeyLength = htobe16(maxKeyLength);
	tree.totalNodes = htobe32(records ? 2 : 1);
	tree.clumpSize = htobe32(PlusBlockSize);
	tree.keyCompareType = binary ? KeyCompareType::kHFSBinaryCompare : KeyCompareType::kHFSCaseFolding;
	tree.attributes = htobe32(records ? 6 : 2);
	memcpy(output + sizeof(descriptor), &tree, sizeof(tree));
	const size_t userRecord = sizeof(descriptor) + sizeof(tree);
	const size_t mapRecord = userRecord + 128;
	output[mapRecord] = records ? 0xc0 : 0x80;
	put16(output + PlusBlockSize - 2, sizeof(descriptor));
	put16(output + PlusBlockSize - 4, userRecord);
	put16(output + PlusBlockSize - 6, mapRecord);
	put16(output + PlusBlockSize - 8, PlusBlockSize - 8);
}

Bytes makeHFSPlus(bool hfsx = false, uint32_t resourceSize = 0, bool hasCompanion = false, bool compressed = false)
{
	constexpr unsigned allocationBlock = 1;
	constexpr unsigned overflowBlock = 2;
	constexpr unsigned catalogBlock = 3;
	constexpr unsigned fileBlock = 5;
	constexpr unsigned resourceBlock = 6;
	const unsigned resourceBlocks = (resourceSize + PlusBlockSize - 1) / PlusBlockSize;
	const unsigned companionBlock = resourceBlock + resourceBlocks;
	const unsigned firstFreeBlock = companionBlock + hasCompanion;
	const unsigned blocks = firstFreeBlock + 10;
	const unsigned records = hasCompanion ? 6 : 4;
	Bytes data(blocks * PlusBlockSize);
	const auto fork = [](uint32_t size, uint32_t first, uint32_t count) {
		HFSPlusForkData layout{};
		layout.logicalSize = htobe64(size);
		layout.clumpSize = htobe32(PlusBlockSize);
		layout.totalBlocks = htobe32(count);
		layout.extents[0] = {htobe32(first), htobe32(count)};
		return layout;
	};
	HFSPlusVolumeHeader volume{};
	volume.signature = htobe16(hfsx ? HFSX_SIGNATURE : HFSP_SIGNATURE);
	volume.version = htobe16(hfsx ? 5 : 4);
	volume.attributes = htobe32(1 << 8);
	volume.lastMountedVersion = htobe32(0x31302e30);
	volume.fileCount = htobe32(1 + hasCompanion);
	volume.blockSize = htobe32(PlusBlockSize);
	volume.totalBlocks = htobe32(blocks);
	volume.freeBlocks = htobe32(blocks - firstFreeBlock - 1);
	volume.nextAllocation = htobe32(firstFreeBlock);
	volume.nextCatalogID = htobe32(kHFSFirstUserCatalogNodeID + 1 + hasCompanion);
	volume.encodingsBitmap = htobe64(1);
	volume.allocationFile = fork(PlusBlockSize, allocationBlock, 1);
	volume.extentsFile = fork(PlusBlockSize, overflowBlock, 1);
	volume.catalogFile = fork(PlusBlockSize * 2, catalogBlock, 2);
	memcpy(data.data() + MDBOffset, &volume, sizeof(volume));
	memcpy(data.data() + data.size() - MDBOffset, &volume, sizeof(volume));
	for (unsigned block = 0; block < blocks; ++block)
	{
		if (block < firstFreeBlock || block == blocks - 1)
			data[allocationBlock * PlusBlockSize + block / 8] |= 0x80 >> (block % 8);
	}
	plusTreeHeader(data.data() + overflowBlock * PlusBlockSize, 10, 0, false);
	plusTreeHeader(data.data() + catalogBlock * PlusBlockSize, 516, records, hfsx);

	uint8_t* leaf = data.data() + (catalogBlock + 1) * PlusBlockSize;
	BTNodeDescriptor leafDescriptor{};
	leafDescriptor.kind = NodeKind::kBTLeafNode;
	leafDescriptor.height = 1;
	leafDescriptor.numRecords = htobe16(records);
	memcpy(leaf, &leafDescriptor, sizeof(leafDescriptor));
	size_t offset = sizeof(leafDescriptor);
	size_t index = 0;
	const auto record = [&](uint32_t parent, const std::string& name, const void* value, size_t valueSize) {
		HFSPlusCatalogKey key{};
		const uint16_t length = 6 + name.size() * 2;
		key.keyLength = htobe16(length);
		key.parentID = htobe32(parent);
		key.nodeName.length = htobe16(name.size());
		for (size_t letter = 0; letter < name.size(); ++letter)
			key.nodeName.string[letter] = htobe16(name[letter]);
		put16(leaf + PlusBlockSize - 2 * ++index, offset);
		memcpy(leaf + offset, &key, sizeof(key.keyLength) + length);
		offset += sizeof(key.keyLength) + length;
		memcpy(leaf + offset, value, valueSize);
		offset += valueSize;
	};
	const auto thread = [&](uint32_t id, uint32_t parent, const std::string& name, RecordType type) {
		HFSPlusCatalogThread value{};
		value.recordType = RecordType(htobe16(uint16_t(type)));
		value.parentID = htobe32(parent);
		value.nodeName.length = htobe16(name.size());
		for (size_t letter = 0; letter < name.size(); ++letter)
			value.nodeName.string[letter] = htobe16(name[letter]);
		record(id, "", &value, 10 + name.size() * 2);
	};
	HFSPlusCatalogFolder root{};
	root.recordType = RecordType(htobe16(uint16_t(RecordType::kHFSPlusFolderRecord)));
	root.valence = htobe32(1 + hasCompanion);
	root.folderID = htobe32(kHFSRootFolderID);
	root.permissions.fileMode = htobe16(HFSPLUS_S_IFDIR | 0555);
	record(kHFSRootParentID, "PlusFixture", &root, sizeof(root));
	thread(kHFSRootFolderID, kHFSRootParentID, "PlusFixture", RecordType::kHFSPlusFolderThreadRecord);
	HFSPlusCatalogFile file{};
	file.recordType = RecordType(htobe16(uint16_t(RecordType::kHFSPlusFileRecord)));
	file.flags = htobe16(2);
	file.fileID = htobe32(kHFSFirstUserCatalogNodeID);
	file.permissions.fileMode = htobe16(HFSPLUS_S_IFREG | 0444);
	if (hasCompanion)
	{
		auto companion = file;
		companion.fileID = htobe32(kHFSFirstUserCatalogNodeID + 1);
		companion.dataFork = fork(PlusCompanion.size(), companionBlock, 1);
		record(kHFSRootFolderID, "._Inner.txt", &companion, sizeof(companion));
		std::copy(PlusCompanion.begin(), PlusCompanion.end(), data.begin() + companionBlock * PlusBlockSize);
	}
	file.dataFork = fork(PlusContent.size(), fileBlock, 1);
	if (resourceSize)
	{
		file.resourceFork = fork(resourceSize, resourceBlock, resourceBlocks);
		std::fill_n(data.begin() + resourceBlock * PlusBlockSize, resourceSize, 'P');
	}
	if (compressed)
		file.permissions.ownerFlags |= HFS_PERM_OFLAG_COMPRESSED;
	record(kHFSRootFolderID, "Inner.txt", &file, sizeof(file));
	thread(kHFSFirstUserCatalogNodeID, kHFSRootFolderID, "Inner.txt", RecordType::kHFSPlusFileThreadRecord);
	if (hasCompanion)
		thread(kHFSFirstUserCatalogNodeID + 1, kHFSRootFolderID, "._Inner.txt", RecordType::kHFSPlusFileThreadRecord);
	put16(leaf + PlusBlockSize - 2 * (index + 1), offset);
	std::copy(PlusContent.begin(), PlusContent.end(), data.begin() + fileBlock * PlusBlockSize);
	return data;
}

std::shared_ptr<ReadOnlyVolume> verifyVolume(DiskImage& image, const char* scheme)
{
	const auto volume = image.openVolume();
	check(partitionScheme(image) == scheme, "reported partition scheme");
	check(std::string(volume->filesystemKind()) == "hfs", "reported filesystem kind");
	check(image.volumeName() == "ClassicFixture", "reported volume name");
	check(volume->blockSize() == SectorSize, "reported allocation block size");
	uint64_t total = 0, free = 0;
	volume->usage(total, free);
	check(total == 816128 && free == 729600, "reported volume usage");
	const auto root = volume->stat("/");
	check(S_ISDIR(root.st_mode) && (root.st_mode & 0777) == 0555 && root.st_ino == 2,
		"root type, mode and CNID");
	const auto rootListing = volume->listDirectory("/");
	check(rootListing.size() == 1 && rootListing.count("Nested"), "root listing");
	return volume;
}

void verifyCatalog(ReadOnlyVolume& volume)
{
	const auto listing = volume.listDirectory("/nested");
	check(listing.count(u8"Café") && listing.count("Cafe") && listing.count(u8"grève")
		&& listing.count("With:Slash") && listing.count("Cafe" + ForkSuffix) == 0,
		"catalog filename presentation");
	const auto item = volume.stat(u8"/NESTED/CAFÉ");
	check(S_ISREG(item.st_mode) && item.st_size == 13 && item.st_blocks == 1 &&
		(item.st_mode & 0777) == 0444 && item.st_mtime == -86400, "file metadata");
	check(volume.stat("/Nested/Zero").st_mtime == 0, "unset date");
	check(read(volume.openFile(u8"/NESTED/CAFÉ"), 16, 0) == bytes("Classic data\n"),
		"case-insensitive data fork");
	check(read(volume.openFile("/Nested/Cafe"), 16, 0) == bytes("Plain spelling\n"),
		"diacritic-sensitive lookup");
	check(read(volume.openFile("/Nested/With:Slash"), 16, 0) == bytes("Slash\n"),
		"slash-to-colon round-trip");
	expectError<file_not_found_error>([&] { volume.stat(u8"/Nested/GRÈVE"); },
		"lookup must preserve the classic grave accent distinction");
	expectError<file_not_found_error>([&] { volume.stat(u8"/Nested/âName"); },
		"lookup must preserve the classic circumflex accent distinction");
	check(volume.stat(u8"/Nested/White\u00a0Space").st_ino == volume.stat("/Nested/White Space").st_ino,
		"ordinary and no-break spaces are equivalent for classic lookup");
	expectError<not_a_directory_error>([&] { volume.listDirectory("/Nested/Cafe"); },
		"listing a file must fail");
	expectError<not_a_directory_error>([&] { volume.stat("/Nested/Cafe/Child"); },
		"file must not be used as an intermediate directory");
	expectError<is_a_directory_error>([&] { volume.openFile("/Nested"); },
		"opening a directory as a file must fail");
}

void verifyLargeResourceFork(ReadOnlyVolume& volume, const std::string& path, const std::string& companion, uint8_t byte)
{
	const size_t forkSize = 65537;
	const uint8_t prefix[] = {0, 5, 0x16, 7, 0, 2, 0, 0};
	const uint8_t entry[] = {0, 1, 0, 0, 0, 2, 0, 0, 0, 38, 0, 1, 0, 1};
	const auto attributes = volume.listXattr(path);
	check(std::find(attributes.begin(), attributes.end(), ResourceFork) == attributes.end(), "large fork delegated to AppleDouble");
	expectError<no_data_error>([&] { volume.getXattr(path, ResourceFork); }, "large fork triggers getxattr fallback");
	const auto st = volume.stat(companion);
	check(S_ISREG(st.st_mode) && st.st_size == 38 + forkSize, "AppleDouble companion stat");
	const auto file = volume.openFile(companion);
	check(file->length() == 38 + forkSize, "AppleDouble companion length");
	check(read(file, sizeof(prefix), 0) == Bytes(prefix, prefix + sizeof(prefix)), "AppleDouble magic and version");
	check(read(file, sizeof(entry), 24) == Bytes(entry, entry + sizeof(entry)), "AppleDouble resource entry");
	check(read(file, 4, 36) == Bytes({0, 1, byte, byte}), "read across AppleDouble header and fork");
	check(read(file, forkSize, 38) == Bytes(forkSize, byte), "AppleDouble full fork");
	check(read(file, 7, 38 + forkSize - 1) == Bytes({byte}), "AppleDouble EOF");
}

void verifyMetadata(ReadOnlyVolume& volume)
{
	const std::string dualFork = u8"/Nested/Café";
	const auto names = volume.listXattr(dualFork);
	check(std::set<std::string>(names.begin(), names.end()) == std::set<std::string>{FinderInfo, ResourceFork},
		"xattr names");
	auto finder = bytes("TESTdHFS");
	finder.resize(32);
	check(volume.getXattr(dualFork, FinderInfo) == finder, "full Finder info");
	Bytes folderFinder(32);
	folderFinder[0] = 0x12;
	folderFinder[16] = 0x34;
	check(volume.getXattr("/Nested", FinderInfo) == folderFinder, "both directory Finder info fields");
	check(volume.getXattr(dualFork, ResourceFork) == bytes("Classic resource\n"),
		"resource fork xattr");
	check(volume.stat(dualFork + ForkSuffix).st_size == 17, "named resource fork size");
	check(read(volume.openFile(dualFork + ForkSuffix), 20, 0) == bytes("Classic resource\n"),
		"named resource fork read");
	expectError<not_a_directory_error>([&] { volume.stat(dualFork + ForkSuffix + "/child"); },
		"named resource fork must not be used as an intermediate directory");
	expectError<not_a_directory_error>([&] { volume.stat(dualFork + ForkSuffix + "/"); },
		"trailing slash on a named resource fork must fail");
	check(volume.listXattr("/Nested/Cafe").empty(), "zero Finder info and absent resource fork");
	expectError<attribute_not_found_error>([&] { volume.getXattr("/Nested/Cafe", FinderInfo); },
		"all-zero Finder info must be absent");
	expectError<attribute_not_found_error>([&] { volume.getXattr("/Nested/Cafe", ResourceFork); },
		"empty resource fork must be absent");
	check(volume.openFile("/Nested/ResourceOnly")->length() == 0, "empty data fork size");
	check(read(volume.openFile("/Nested/ResourceOnly"), 1, 0).empty(), "empty data fork read");
	check(volume.getXattr("/Nested/ResourceOnly", ResourceFork) == bytes("Only a resource\n"),
		"resource-only file");
	check(read(volume.openFile("/Nested/Collision" + ForkSuffix), 32, 0) == bytes("Real filename\n"),
		"real filename must win over the synthetic resource path");
	check(volume.getXattr("/Nested/Collision", ResourceFork) == bytes("Hidden by the real name\n"),
		"colliding resource xattr still available");
	verifyLargeResourceFork(volume, "/Nested/Large", "/Nested/._Large", 'L');
	expectError<file_not_found_error>([&] { volume.stat(u8"/Nested/._Café"); }, "small fork needs no companion");
	expectError<file_not_found_error>([&] { volume.openFile("/Nested/._Missing"); }, "missing file has no companion");
	const auto largeFork = volume.openFile("/Nested/Large" + ForkSuffix);
	check(largeFork->length() == 65537 && read(largeFork, 16, 65534) == bytes("LLL"),
		"large synthetic fork still readable");
}

void verifyFragments(ReadOnlyVolume& volume)
{
	for (bool resourceFork : {false, true})
	{
		const auto fork = volume.openFile(std::string("/Nested/Fragmented") +
			(resourceFork ? ForkSuffix : ""));
		const uint8_t first = resourceFork ? 0x51 : 0x31;
		const size_t length = resourceFork ? 2003 : 1901;
		Bytes expected(length);
		for (size_t index = 0; index < length; ++index)
			expected[index] = first + index / SectorSize;
		check(fork->length() == length && read(fork, length + 8, 0) == expected, "complete fragmented fork");
		check(read(fork, 11, 1532) == Bytes(expected.begin() + 1532, expected.begin() + 1543),
			"read from an inline extent into an overflow extent");
		check(read(fork, 11, length - 3) == Bytes(expected.end() - 3, expected.end()), "fragmented EOF");
		check(read(fork, 1, length).empty(), "read at EOF");
		check(read(fork, 1, UINT64_MAX).empty(), "read far beyond EOF");
	}
}

void verifyContainer(const Bytes& data, const char* scheme)
{
	const TempImage temporary(data);
	std::shared_ptr<Reader> survivingFork;
	{
		DiskImage image;
		openDiskImage(temporary.path(), image);
		const auto volume = verifyVolume(image, scheme);
		survivingFork = volume->openFile(u8"/Nested/Café" + ForkSuffix);
	}
	check(read(survivingFork, 20, 0) == bytes("Classic resource\n"),
		"partition fork lifetime after image and volume destruction");
}

Bytes wrapHFSPlus(Bytes wrapper, const Bytes& plus)
{
	HFSMasterDirectoryBlock mdb;
	memcpy(&mdb, wrapper.data() + MDBOffset, sizeof(mdb));
	const uint16_t startBlock = 1004;
	const uint16_t blockCount = plus.size() / SectorSize;
	mdb.drEmbedSigWord = htobe16(HFSP_SIGNATURE);
	mdb.drEmbedExtent = {htobe16(startBlock), htobe16(blockCount)};
	memcpy(wrapper.data() + MDBOffset, &mdb, sizeof(mdb));
	memcpy(wrapper.data() + wrapper.size() - MDBOffset, &mdb, sizeof(mdb));
	const auto offset = (be(mdb.drAlBlSt) + startBlock) * SectorSize;
	check(offset + plus.size() <= wrapper.size(), "wrapper fixture reserved space");
	std::copy(plus.begin(), plus.end(), wrapper.begin() + offset);
	return wrapper;
}

void verifyHFSPlus(const Bytes& data, bool caseSensitive)
{
	const TempImage temporary(data);
	DiskImage image;
	openDiskImage(temporary.path(), image);
	const auto volume = image.openVolume();
	check(image.volumeName() == "PlusFixture" && volume->blockSize() == PlusBlockSize,
		"HFS+ or HFSX volume must be selected by its header");
	check(volume->listDirectory("/").count("Inner.txt") == 1, "HFS+ catalog listing");
	check(read(volume->openFile("/Inner.txt"), 64, 0) == bytes(PlusContent), "HFS+ data fork");
	if (caseSensitive)
		expectError<file_not_found_error>([&] { volume->openFile("/inner.txt"); }, "HFSX is case-sensitive");
	else
		check(read(volume->openFile("/inner.txt"), 64, 0) == bytes(PlusContent), "HFS+ is case-insensitive");
}

void verifyHFSPlusResourceForks()
{
	const TempImage small(makeHFSPlus(false, 65536));
	const TempImage large(makeHFSPlus(false, 65537));
	const TempImage collision(makeHFSPlus(false, 65537, true));
	const TempImage compressed(makeHFSPlus(false, 65537, false, true));
	DiskImage image;
	openDiskImage(small.path(), image);
	check(image.openVolume()->getXattr("/Inner.txt", ResourceFork) == Bytes(65536, 'P'), "64 KiB HFS+ resource xattr");
	openDiskImage(large.path(), image);
	verifyLargeResourceFork(*image.openVolume(), "/Inner.txt", "/._Inner.txt", 'P');
	const auto handle = image.openVolume()->openFile("/._Inner.txt");
	openDiskImage(collision.path(), image);
	check(read(handle, 4, 65574) == Bytes({'P'}), "AppleDouble handle survives HFS+ volume replacement");
	const auto collided = image.openVolume();
	check(read(collided->openFile("/._Inner.txt"), 32, 0) == bytes(PlusCompanion), "real companion keeps its contents");
	expectError<attribute_too_large_error>([&] { collided->getXattr("/Inner.txt", ResourceFork); },
		"real companion does not override the native fork");
	check(collided->openFile("/Inner.txt" + ForkSuffix)->length() == 65537,
		"named HFS+ resource fork remains readable");
	openDiskImage(compressed.path(), image);
	const auto compressedVolume = image.openVolume();
	expectError<attribute_not_found_error>([&] { compressedVolume->getXattr("/Inner.txt", ResourceFork); },
		"decmpfs backing fork does not become an xattr");
	expectError<file_not_found_error>([&] { compressedVolume->openFile("/._Inner.txt"); },
		"decmpfs backing fork does not get a companion");
}

void verifyInvalidImages(const Bytes& source, const Bytes& fragmented)
{
	const auto open = [](const Bytes& data) {
		const TempImage temporary(data);
		DiskImage image;
		openDiskImage(temporary.path(), image);
	};
	expectError<function_not_implemented_error>([&] { open(Bytes(3 * SectorSize)); },
		"unknown format must be rejected");
	expectError<io_error>([&] { open(Bytes(source.begin(), source.begin() + MDBOffset + 2)); },
		"truncated classic header must give an I/O error");
	auto badWrapper = source;
	badWrapper[MDBOffset + 124] = 'H';
	badWrapper[MDBOffset + 125] = '+';
	badWrapper[MDBOffset + 126] = 0xff;
	badWrapper[MDBOffset + 129] = 1;
	expectError<io_error>([&] { open(badWrapper); }, "malformed HFS wrapper must give an I/O error");
	auto badExtent = source;
	badExtent[MDBOffset + 150] = 0xff;
	expectError<io_error>([&] { open(badExtent); }, "out-of-range catalog extent must give an I/O error");
	auto missingContinuation = fragmented;
	const size_t allocationBase = 4 * SectorSize;
	const size_t overflowLeaf = allocationBase + SectorSize;
	// Change the catalog's overflow key from logical block 3 to logical block 4.
	missingContinuation[overflowLeaf + 14 + 7] = 4;
	expectError<io_error>([&] { open(missingContinuation); }, "catalog extent gap must give an I/O error");
}
}

int main(int argc, char** argv)
{
	try
	{
		check(argc == 3, "expected raw and fragmented classic HFS fixture paths");
		const Bytes raw = loadFixture(argv[1]);
		const Bytes fragmented = loadFixture(argv[2]);
		{
			const TempImage temporary(raw);
			DiskImage image;
			openDiskImage(temporary.path(), image);
			const auto volume = verifyVolume(image, "");
			verifyCatalog(*volume);
			verifyMetadata(*volume);
		}
		{
			const TempImage temporary(fragmented);
			DiskImage image;
			openDiskImage(temporary.path(), image);
			const auto volume = verifyVolume(image, "");
			verifyFragments(*volume);
		}
		verifyContainer(makeAPM(raw), "Apple_partition_scheme");
		verifyContainer(makeUDIF(raw, "Classic (Apple_HFS : 0)"), "");
		verifyContainer(makeUDIF(raw, "Whole_Disk"), "");
		const Bytes plus = makeHFSPlus();
		verifyHFSPlus(plus, false);
		verifyHFSPlus(makeHFSPlus(true), true);
		verifyHFSPlus(wrapHFSPlus(raw, plus), false);
		verifyHFSPlusResourceForks();
		verifyContainer(makeAPM(raw, plus), "Apple_partition_scheme");
		verifyInvalidImages(raw, fragmented);
	}
	catch (const std::exception& error)
	{
		std::fprintf(stderr, "Classic HFS fixture: %s\n", error.what());
		return 1;
	}
	return 0;
}
