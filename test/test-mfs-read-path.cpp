// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "TempPath.h"
#include "DiskImage.h"
#include "MFSVolume.h"
#include "MacBinary.h"
#include "MemoryReader.h"
#include "apm.h"
#include "be.h"
#include "dmg.h"
#include "exceptions.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <set>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>
#include <zlib.h>

namespace
{
using Bytes = std::vector<uint8_t>;
constexpr size_t SectorSize = 512;
constexpr size_t HeaderOffset = 2 * SectorSize;
constexpr size_t MapOffset = HeaderOffset + 64;
constexpr size_t DirectoryStart = 4;
constexpr size_t DirectoryBlocks = 4;
constexpr size_t AllocationStart = 8;
constexpr size_t AllocationBlocks = 40;
const std::string FinderInfo = "com.apple.FinderInfo";
const std::string ResourceFork = "com.apple.ResourceFork";
const std::string ForkSuffix = "#..namedfork#rsrc";

void check(bool condition, const std::string& message)
{
	if (!condition)
		throw std::runtime_error(message);
}

template<typename Error, typename Function>
void expectError(Function operation, const std::string& message)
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

void put16(Bytes& bytes, size_t offset, uint16_t value)
{
	bytes.at(offset) = value >> 8;
	bytes.at(offset + 1) = value;
}

void put32(Bytes& bytes, size_t offset, uint32_t value)
{
	put16(bytes, offset, value >> 16);
	put16(bytes, offset + 2, value);
}

uint16_t get16(const uint8_t* bytes)
{
	return uint16_t(bytes[0]) << 8 | bytes[1];
}

void setAllocation(Bytes& image, uint16_t block, uint16_t next)
{
	const size_t index = block - 2;
	const size_t offset = MapOffset + index / 2 * 3;
	if ((index & 1) == 0)
	{
		image[offset] = next >> 4;
		image[offset + 1] = (image[offset + 1] & 0x0f) | (next & 0x0f) << 4;
	}
	else
	{
		image[offset + 1] = (image[offset + 1] & 0xf0) | next >> 8;
		image[offset + 2] = next;
	}
}

size_t addEntry(Bytes& image, size_t directoryBlock, size_t offset, uint8_t flags, uint32_t fileID,
		const Bytes& name, uint16_t dataStart, uint32_t dataLength, uint32_t dataPhysical,
		uint16_t resourceStart = 0, uint32_t resourceLength = 0, uint32_t resourcePhysical = 0,
		bool finderInfo = false)
{
	const size_t base = (DirectoryStart + directoryBlock) * SectorSize + offset;
	const size_t size = (51 + name.size() + 1) & ~size_t(1);
	check(name.size() <= 255 && offset + size <= SectorSize, "test directory entry does not fit");
	image[base] = flags;
	if (finderInfo)
	{
		const char identity[] = "TESTMFS!";
		std::copy(identity, identity + 8, image.begin() + base + 2);
		image[base + 10] = 0x40; // Finder invisible flag in fdFlags
	}
	put32(image, base + 18, fileID);
	put16(image, base + 22, dataStart);
	put32(image, base + 24, dataLength);
	put32(image, base + 28, dataPhysical);
	put16(image, base + 32, resourceStart);
	put32(image, base + 34, resourceLength);
	put32(image, base + 38, resourcePhysical);
	put32(image, base + 42, 2082844810 + fileID);
	put32(image, base + 46, 2082844910 + fileID);
	image[base + 50] = name.size();
	std::copy(name.begin(), name.end(), image.begin() + base + 51);
	return offset + size;
}

Bytes text(const std::string& string)
{
	return Bytes(string.begin(), string.end());
}

Bytes makeMFS()
{
	Bytes image((AllocationStart + AllocationBlocks) * SectorSize);
	put16(image, HeaderOffset, 0xd2d7);
	put32(image, HeaderOffset + 2, 2082844801);
	put32(image, HeaderOffset + 6, 2082844802);
	put16(image, HeaderOffset + 10, 0x0040);
	put16(image, HeaderOffset + 12, 5);
	put16(image, HeaderOffset + 14, DirectoryStart);
	put16(image, HeaderOffset + 16, DirectoryBlocks);
	put16(image, HeaderOffset + 18, AllocationBlocks);
	put32(image, HeaderOffset + 20, SectorSize);
	put32(image, HeaderOffset + 24, SectorSize);
	put16(image, HeaderOffset + 28, AllocationStart);
	put32(image, HeaderOffset + 30, 20);
	put16(image, HeaderOffset + 34, AllocationBlocks - 9);
	const std::string volume = "MFSFixture";
	image[HeaderOffset + 36] = volume.size();
	std::copy(volume.begin(), volume.end(), image.begin() + HeaderOffset + 37);

	setAllocation(image, 2, 5); // even packed entry
	setAllocation(image, 5, 3); // odd packed entry
	setAllocation(image, 3, 1); // odd packed entry
	setAllocation(image, 4, 7);
	setAllocation(image, 7, 1);
	setAllocation(image, 6, 1);
	setAllocation(image, 8, 1);
	setAllocation(image, 9, 1);
	setAllocation(image, 10, 1);

	size_t offset = 0;
	offset = addEntry(image, 0, offset, 0x81, 10, text("Alpha"), 2, 1100, 1536, 4, 600, 1024, true);
	offset = addEntry(image, 0, offset, 0x00, 99, text("Gone"), 0, 0, 0); // deleted, followed by a live entry
	addEntry(image, 0, offset, 0x80, 11, text("Empty"), 0, 0, 0, 6, 13, 512);
	addEntry(image, 1, 0, 0x80, 12, text("/"), 8, 5, 512);
	addEntry(image, 1, 52, 0x80, 13, text(":"), 9, 5, 512);
	addEntry(image, 2, 0, 0x80, 14, Bytes(255, 0x80), 10, 4, 512);

	std::fill_n(image.begin() + AllocationStart * SectorSize + 0 * SectorSize, SectorSize, 'A');
	std::fill_n(image.begin() + AllocationStart * SectorSize + 3 * SectorSize, SectorSize, 'B');
	std::fill_n(image.begin() + AllocationStart * SectorSize + 1 * SectorSize, SectorSize, 'C');
	std::fill_n(image.begin() + AllocationStart * SectorSize + 2 * SectorSize, SectorSize, 'R');
	std::fill_n(image.begin() + AllocationStart * SectorSize + 5 * SectorSize, SectorSize, 'S');
	std::copy_n("resource only", 13, image.begin() + AllocationStart * SectorSize + 4 * SectorSize);
	std::copy_n("slash", 5, image.begin() + AllocationStart * SectorSize + 6 * SectorSize);
	std::copy_n("colon", 5, image.begin() + AllocationStart * SectorSize + 7 * SectorSize);
	std::copy_n("long", 4, image.begin() + AllocationStart * SectorSize + 8 * SectorSize);
	return image;
}

class TempImage
{
public:
	explicit TempImage(const Bytes& data)
	{
		const int descriptor = mkstemp(&m_path[0]);
		check(descriptor >= 0, "cannot create temporary MFS image");
		size_t done = 0;
		while (done < data.size())
		{
			const ssize_t count = write(descriptor, data.data() + done, data.size() - done);
			if (count < 0 && errno == EINTR)
				continue;
			if (count <= 0)
				break;
			done += count;
		}
		const int closeResult = close(descriptor);
		if (done != data.size() || closeResult != 0)
		{
			unlink(m_path.c_str());
			throw std::runtime_error("cannot write temporary MFS image");
		}
	}

	~TempImage() { unlink(m_path.c_str()); }
	const char* path() const { return m_path.c_str(); }

private:
	std::string m_path = testTempPath("darling-mfs-test-XXXXXX");
};

Bytes readAll(const std::shared_ptr<Reader>& reader)
{
	check(reader->length() <= 1024 * 1024, "unexpectedly large test fork");
	Bytes output(reader->length());
	if (!output.empty())
		check(reader->read(output.data(), output.size(), 0) == int32_t(output.size()), "short test fork read");
	return output;
}

std::string nameForInode(const std::map<std::string, struct stat>& listing, ino_t inode)
{
	for (const auto& item : listing)
	{
		if (item.second.st_ino == inode && item.first.find(ForkSuffix) == std::string::npos)
			return item.first;
	}
	throw std::runtime_error("missing generated MFS file");
}

void verifyVolume(const Bytes& imageBytes, const std::string& expectedScheme = "")
{
	TempImage temporary(imageBytes);
	DiskImage image;
	openDiskImage(temporary.path(), image);
	const auto volume = image.openVolume();
	check(partitionScheme(image) == expectedScheme, "MFS partition scheme");
	check(std::string(volume->filesystemKind()) == "hfs" && volume->volumeName() == "MFSFixture",
		"MFS kind and volume name");
	check(volume->blockSize() == SectorSize, "MFS allocation block size");
	uint64_t total = 0, free = 0;
	volume->usage(total, free);
	check(total == AllocationBlocks * SectorSize && free == (AllocationBlocks - 9) * SectorSize,
		"MFS volume usage");
	const struct stat root = volume->stat("/");
	check(S_ISDIR(root.st_mode) && root.st_ino == 2 && root.st_mtime == 2, "MFS root metadata and dates");

	const auto listing = volume->listDirectory("/");
	const std::string alpha = nameForInode(listing, 3);
	const std::string empty = nameForInode(listing, 4);
	const std::string slash = nameForInode(listing, 5);
	const std::string colon = nameForInode(listing, 6);
	const std::string longName = nameForInode(listing, 7);
	check(alpha == "Alpha" && empty == "Empty", "ordinary MFS names");
	check(listing.at("Alpha" + ForkSuffix).st_ino == listing.at("Alpha").st_ino &&
			listing.at("Empty" + ForkSuffix).st_ino == listing.at("Empty").st_ino,
		"MFS forks use their file's stable inode");
	check(slash != colon && slash.size() <= 255 && colon.size() <= 255, "slash and colon names stay distinct");
	check(longName.size() <= 255, "expanded Mac Roman name stays within NAME_MAX");
	check(readAll(volume->openFile("/" + slash)) == text("slash") &&
			readAll(volume->openFile("/" + colon)) == text("colon") &&
			readAll(volume->openFile("/" + longName)) == text("long"), "disambiguated MFS names are reachable");

	Bytes alphaData(1100);
	std::fill_n(alphaData.begin(), 512, 'A');
	std::fill_n(alphaData.begin() + 512, 512, 'B');
	std::fill(alphaData.begin() + 1024, alphaData.end(), 'C');
	check(readAll(volume->openFile("/Alpha")) == alphaData, "fragmented MFS data fork");
	const struct stat alphaStat = volume->stat("/Alpha");
	check(alphaStat.st_size == 1100 && alphaStat.st_blocks == 3 && alphaStat.st_mtime == 120,
		"MFS logical, physical and modified metadata");
	Bytes resource(600);
	std::fill_n(resource.begin(), 512, 'R');
	std::fill(resource.begin() + 512, resource.end(), 'S');
	check(volume->getXattr("/Alpha", ResourceFork) == resource &&
			readAll(volume->openFile("/Alpha" + ForkSuffix)) == resource, "fragmented MFS resource fork");
	const auto attrs = volume->listXattr("/Alpha");
	check(std::set<std::string>(attrs.begin(), attrs.end()) == std::set<std::string>{FinderInfo, ResourceFork},
		"MFS xattr names");
	const Bytes finder = volume->getXattr("/Alpha", FinderInfo);
	check(finder.size() == 32 && std::equal(finder.begin(), finder.begin() + 8, text("TESTMFS!").begin()) &&
			finder[8] == 0x40, "MFS Finder information and invisible flag");
	check(readAll(volume->openFile("/Empty")).empty() &&
			volume->getXattr("/Empty", ResourceFork) == text("resource only"), "empty MFS data fork");
	expectError<not_a_directory_error>([&] { volume->stat("/Alpha/child"); }, "MFS must remain flat");
	expectError<not_a_directory_error>([&] { volume->listDirectory("/Alpha"); }, "MFS files are not directories");
}

uint32_t diskCopyChecksum(const Bytes& bytes)
{
	uint32_t checksum = 0;
	for (size_t i = 0; i < bytes.size(); i += 2)
	{
		checksum += uint32_t(bytes[i]) << 8 | bytes[i + 1];
		checksum = checksum >> 1 | checksum << 31;
	}
	return checksum;
}

Bytes makeDiskCopy42(const Bytes& disk)
{
	Bytes output(84 + disk.size() + disk.size() / SectorSize * 12);
	const std::string name = "MFSFixture";
	output[0] = name.size();
	std::copy(name.begin(), name.end(), output.begin() + 1);
	put32(output, 64, disk.size());
	put32(output, 68, output.size() - 84 - disk.size());
	put32(output, 72, diskCopyChecksum(disk));
	put16(output, 82, 0x0100);
	std::copy(disk.begin(), disk.end(), output.begin() + 84);
	return output;
}

Bytes makeMacBinary(const Bytes& data)
{
	Bytes output(128 + ((data.size() + 127) / 128) * 128);
	MacBinaryHeader header{};
	header.filename_len = 11;
	std::memcpy(header.filename, "Fixture.bin", 11);
	header.data_len = htobe32(data.size());
	header.signature = htobe32(0x6d42494e);
	header.version_write = 130;
	header.version_read = 129;
	std::memcpy(output.data(), &header, sizeof(header));
	std::copy(data.begin(), data.end(), output.begin() + 128);
	return output;
}

Bytes makeAPM(const Bytes& volume)
{
	const uint32_t firstSector = 8;
	const uint32_t sectors = volume.size() / SectorSize;
	Bytes image((firstSector + sectors) * SectorSize);
	Block0 block0{};
	block0.sbSig = htobe16(BLOCK0_SIGNATURE);
	block0.sbBlkSize = htobe16(SectorSize);
	block0.sbBlkCount = htobe32(firstSector + sectors);
	std::memcpy(image.data(), &block0, sizeof(block0));
	DPME entry{};
	entry.dpme_signature = htobe16(DPME_SIGNATURE);
	entry.dpme_map_entries = htobe32(2);
	entry.dpme_pblock_start = htobe32(1);
	entry.dpme_pblocks = htobe32(firstSector - 1);
	entry.dpme_lblocks = entry.dpme_pblocks;
	std::strcpy(entry.dpme_name, "Partition map");
	std::strcpy(entry.dpme_type, "Apple_partition_map");
	std::memcpy(image.data() + SectorSize, &entry, sizeof(entry));
	entry.dpme_pblock_start = htobe32(firstSector);
	entry.dpme_pblocks = htobe32(sectors);
	entry.dpme_lblocks = entry.dpme_pblocks;
	std::strcpy(entry.dpme_name, "MFS");
	std::strcpy(entry.dpme_type, "Apple_MFS");
	std::memcpy(image.data() + 2 * SectorSize, &entry, sizeof(entry));
	std::copy(volume.begin(), volume.end(), image.begin() + firstSector * SectorSize);
	return image;
}

std::string base64(const Bytes& data)
{
	const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string output;
	for (size_t offset = 0; offset < data.size(); offset += 3)
	{
		uint32_t value = uint32_t(data[offset]) << 16;
		if (offset + 1 < data.size()) value |= uint32_t(data[offset + 1]) << 8;
		if (offset + 2 < data.size()) value |= data[offset + 2];
		output += alphabet[value >> 18];
		output += alphabet[(value >> 12) & 63];
		output += offset + 1 < data.size() ? alphabet[(value >> 6) & 63] : '=';
		output += offset + 2 < data.size() ? alphabet[value & 63] : '=';
	}
	return output;
}

Bytes makeUDIF(const Bytes& volume)
{
	uLongf compressedLength = compressBound(volume.size());
	Bytes image(compressedLength);
	check(compress2(image.data(), &compressedLength, volume.data(), volume.size(), 6) == Z_OK,
		"cannot compress MFS fixture");
	image.resize(compressedLength);
	BLKXTable table{};
	table.fUDIFBlocksSignature = htobe32(0x6d697368);
	table.infoVersion = htobe32(1);
	table.sectorCount = htobe64(volume.size() / SectorSize);
	table.blocksRunCount = htobe32(2);
	BLKXRun run{};
	run.type = htobe32(uint32_t(RunType::Zlib));
	run.sectorCount = table.sectorCount;
	run.compLength = htobe64(compressedLength);
	BLKXRun end{};
	end.type = htobe32(uint32_t(RunType::Terminator));
	end.sectorStart = table.sectorCount;
	Bytes blkx(sizeof(table) + sizeof(run) + sizeof(end));
	std::memcpy(blkx.data(), &table, sizeof(table));
	std::memcpy(blkx.data() + sizeof(table), &run, sizeof(run));
	std::memcpy(blkx.data() + sizeof(table) + sizeof(run), &end, sizeof(end));
	const std::string xml = "<?xml version=\"1.0\"?><plist><dict><key>resource-fork</key><dict>"
		"<key>blkx</key><array><dict><key>ID</key><string>0</string><key>Name</key>"
		"<string>MFS (Apple_HFS : 0)</string><key>Data</key><data>" + base64(blkx) +
		"</data></dict></array></dict></dict></plist>";
	UDIFResourceFile trailer{};
	trailer.fUDIFSignature = htobe32(UDIF_SIGNATURE);
	trailer.fUDIFVersion = htobe32(4);
	trailer.fUDIFHeaderSize = htobe32(SectorSize);
	trailer.fUDIFDataForkLength = htobe64(image.size());
	trailer.fUDIFXMLOffset = trailer.fUDIFDataForkLength;
	trailer.fUDIFXMLLength = htobe64(xml.size());
	trailer.fUDIFSectorCount = htobe64(volume.size() / SectorSize);
	image.insert(image.end(), xml.begin(), xml.end());
	const size_t trailerOffset = image.size();
	image.resize(trailerOffset + SectorSize);
	std::memcpy(image.data() + trailerOffset, &trailer, sizeof(trailer));
	return image;
}

void verifyDamage(const Bytes& source)
{
	const auto rejects = [](const Bytes& bytes, const std::string& description) {
		expectError<io_error>([&] {
			openMFSVolume(std::make_shared<MemoryReader>(bytes));
		}, description);
	};
	const auto damagedDataFork = [](const Bytes& bytes, const std::string& description) {
		const auto volume = openMFSVolume(std::make_shared<MemoryReader>(bytes));
		const auto listing = volume->listDirectory("/");
		check(listing.count("Alpha") == 1, description + " is still listed");
		expectError<io_error>([&] { volume->openFile("/Alpha"); }, description);
		check(readAll(volume->openFile("/Empty")).empty(), description + " does not hide other files");
	};
	rejects(Bytes(source.begin(), source.begin() + HeaderOffset + 20), "truncated MFS image");
	auto bad = source;
	put32(bad, HeaderOffset + 20, 0);
	rejects(bad, "zero MFS allocation block size");
	bad = source;
	setAllocation(bad, 5, 2);
	damagedDataFork(bad, "looping MFS allocation chain");
	bad = source;
	setAllocation(bad, 2, 1000);
	damagedDataFork(bad, "out-of-volume MFS allocation chain");
	bad = source;
	setAllocation(bad, 2, 0);
	damagedDataFork(bad, "MFS allocation chain through a free block");
	bad = source;
	setAllocation(bad, 2, 1);
	damagedDataFork(bad, "premature end of MFS allocation chain");
	bad = source;
	put32(bad, DirectoryStart * SectorSize + 24, source.size() + 1);
	damagedDataFork(bad, "MFS logical fork larger than its physical size");
	bad = source;
	put32(bad, DirectoryStart * SectorSize + 28, source.size() + SectorSize);
	damagedDataFork(bad, "MFS physical fork larger than the volume");
	bad = source;
	put16(bad, DirectoryStart * SectorSize + 22, 0);
	damagedDataFork(bad, "nonempty MFS fork starting at block zero");

	bad = source;
	setAllocation(bad, 4, 4);
	const auto volume = openMFSVolume(std::make_shared<MemoryReader>(bad));
	const auto listing = volume->listDirectory("/");
	check(listing.count("Alpha" + ForkSuffix) == 1, "damaged MFS resource fork is listed");
	expectError<io_error>([&] { volume->openFile("/Alpha" + ForkSuffix); },
		"damaged MFS resource fork path");
	expectError<io_error>([&] { volume->getXattr("/Alpha", ResourceFork); },
		"damaged MFS resource fork xattr");
	check(readAll(volume->openFile("/Alpha")).size() == 1100,
		"damaged MFS resource fork does not damage the data fork");

	bad = source;
	for (size_t block = 0; block < DirectoryBlocks; ++block)
	{
		bad[(DirectoryStart + block) * SectorSize] = 0x80;
		bad[(DirectoryStart + block) * SectorSize + 50] = 0;
	}
	rejects(bad, "entire unreadable MFS directory");
}

std::set<ino_t> fileInodes(const std::map<std::string, struct stat>& listing)
{
	std::set<ino_t> inodes;
	for (const auto& item : listing)
		if (item.first.find(ForkSuffix) == std::string::npos)
			inodes.insert(item.second.st_ino);
	return inodes;
}

void verifyDirectoryRecovery(const Bytes& source)
{
	auto changed = source;
	put16(changed, HeaderOffset + 12, 0xffff);
	auto volume = openMFSVolume(std::make_shared<MemoryReader>(changed));
	check(fileInodes(volume->listDirectory("/")).size() == 5,
		"recorded MFS file count does not limit the directory");
	put16(changed, HeaderOffset + 12, 0);
	volume = openMFSVolume(std::make_shared<MemoryReader>(changed));
	check(fileInodes(volume->listDirectory("/")).size() == 5,
		"zero recorded MFS file count does not hide directory entries");

	changed = source;
	changed[DirectoryStart * SectorSize + 50] = 0;
	volume = openMFSVolume(std::make_shared<MemoryReader>(changed));
	const auto later = volume->listDirectory("/");
	check(fileInodes(later).size() == 3 && !later.count("Alpha") && !later.count("Empty"),
		"unparseable MFS record ends only its directory block");
	std::set<Bytes> contents;
	for (const auto& item : later)
	{
		if (item.first.find(ForkSuffix) == std::string::npos)
			contents.insert(readAll(volume->openFile("/" + item.first)));
	}
	check(contents == std::set<Bytes>{text("slash"), text("colon"), text("long")},
		"MFS directory blocks after an unparseable record remain readable");

	changed = source;
	const size_t leftover = (DirectoryStart + 2) * SectorSize + 306;
	changed[leftover] = 0;
	changed[leftover + 50] = 255;
	volume = openMFSVolume(std::make_shared<MemoryReader>(changed));
	check(fileInodes(volume->listDirectory("/")).size() == 5,
		"oversized unused MFS directory record ends its block");

	changed = source;
	for (size_t block = 0; block < DirectoryBlocks; ++block)
	{
		changed[(DirectoryStart + block) * SectorSize] = 0;
		changed[(DirectoryStart + block) * SectorSize + 50] = 255;
	}
	volume = openMFSVolume(std::make_shared<MemoryReader>(changed));
	check(volume->listDirectory("/").empty(), "an MFS directory of unused records is empty, not damaged");
}

void verifyInodes(const Bytes& source)
{
	auto changed = source;
	put32(changed, DirectoryStart * SectorSize + 18, 2);
	put32(changed, DirectoryStart * SectorSize + 112 + 18, 0);
	put32(changed, (DirectoryStart + 1) * SectorSize + 18, 0);
	put32(changed, (DirectoryStart + 1) * SectorSize + 52 + 18, 2);
	put32(changed, (DirectoryStart + 2) * SectorSize + 18, 2);
	const auto first = openMFSVolume(std::make_shared<MemoryReader>(changed))->listDirectory("/");
	const auto second = openMFSVolume(std::make_shared<MemoryReader>(changed))->listDirectory("/");
	const auto inodes = fileInodes(first);
	check(inodes == std::set<ino_t>{3, 4, 5, 6, 7} && !inodes.count(2),
		"zero, duplicate, and root-colliding MFS file numbers get unique inodes");
	check(first.size() == second.size(), "stable MFS inode listing size");
	for (const auto& item : first)
		check(second.at(item.first).st_ino == item.second.st_ino, "MFS inodes are stable for the same image");
	check(first.at("Alpha" + ForkSuffix).st_ino == first.at("Alpha").st_ino &&
			first.at("Empty" + ForkSuffix).st_ino == first.at("Empty").st_ino,
		"both MFS forks have the same inode as in classic HFS");
}

void verifyLongChain(const Bytes& source)
{
	auto changed = source;
	Bytes expected(1100);
	std::fill_n(expected.begin(), 512, 'A');
	std::fill_n(expected.begin() + 512, 512, 'B');
	std::fill(expected.begin() + 1024, expected.end(), 'C');
	// What follows the last block of the contents: more blocks, a free block, the block itself, one outside.
	for (const uint16_t next : {uint16_t(11), uint16_t(0), uint16_t(3), uint16_t(1000)})
	{
		setAllocation(changed, 3, next);
		const auto volume = openMFSVolume(std::make_shared<MemoryReader>(changed));
		check(readAll(volume->openFile("/Alpha")) == expected,
			"the MFS allocation chain after the contents does not matter");
	}
}

void fuzz(const Bytes& source, uint64_t rounds)
{
	std::mt19937_64 random(0x4d465346555a5aULL);
	for (uint64_t round = 0; round < rounds; ++round)
	{
		Bytes changed = source;
		const unsigned mutations = 1 + random() % 4;
		for (unsigned mutation = 0; mutation < mutations; ++mutation)
			changed[random() % changed.size()] ^= uint8_t(1 + random() % 255);
		try
		{
			const auto volume = openMFSVolume(std::make_shared<MemoryReader>(std::move(changed)));
			const auto listing = volume->listDirectory("/");
			for (const auto& item : listing)
			{
				try
				{
					readAll(volume->openFile("/" + item.first));
				}
				catch (const std::exception&)
				{
				}
			}
		}
		catch (const std::exception&)
		{
		}
	}
	std::printf("MFS fuzz: %llu rounds completed\n", static_cast<unsigned long long>(rounds));
}

void verifySample(const char* path)
{
	std::ifstream input(path, std::ios::binary);
	check(bool(input), "cannot open sample MFS image");
	std::array<uint8_t, 2> countBytes{};
	input.seekg(HeaderOffset + 12);
	input.read(reinterpret_cast<char*>(countBytes.data()), countBytes.size());
	check(bool(input), "cannot read sample MFS file count");
	const uint16_t expected = get16(countBytes.data());

	DiskImage image;
	openDiskImage(path, image);
	const auto volume = image.openVolume();
	const auto listing = volume->listDirectory("/");
	std::set<ino_t> files;
	for (const auto& item : listing)
	{
		if (!files.insert(item.second.st_ino).second)
			continue;
		const std::string pathName = "/" + item.first;
		const uint64_t dataSize = volume->stat(pathName).st_size;
		check(readAll(volume->openFile(pathName)).size() == dataSize, "short sample data fork");
		uint64_t resourceSize = 0;
		const auto resource = listing.find(item.first + ForkSuffix);
		if (resource != listing.end())
		{
			resourceSize = resource->second.st_size;
			check(readAll(volume->openFile(pathName + ForkSuffix)).size() == resourceSize,
				"short sample resource fork");
		}
		std::printf("%s\tdata=%llu\tresource=%llu\n", item.first.c_str(),
			static_cast<unsigned long long>(dataSize), static_cast<unsigned long long>(resourceSize));
	}
	check(files.size() == expected, "sample listing does not match the MFS header file count");
	std::printf("MFS sample: %zu files, header count %u\n", files.size(), expected);
}
}

int main(int argc, char** argv)
{
	try
	{
		const Bytes raw = makeMFS();
		verifyVolume(raw);
		verifyVolume(makeDiskCopy42(raw));
		verifyVolume(makeMacBinary(makeDiskCopy42(raw)));
		verifyVolume(makeUDIF(raw));
		verifyVolume(makeAPM(raw), "Apple_partition_scheme");
		verifyDamage(raw);
		verifyDirectoryRecovery(raw);
		verifyInodes(raw);
		verifyLongChain(raw);
		if (argc == 2)
			verifySample(argv[1]);
		else if (argc == 3 && std::string(argv[1]) == "--fuzz")
			fuzz(raw, std::stoull(argv[2]));
		else if (argc != 1)
			throw std::runtime_error("usage: MFSReadPathTest [sample | --fuzz rounds]");
	}
	catch (const std::exception& error)
	{
		std::fprintf(stderr, "MFS fixture: %s\n", error.what());
		return 1;
	}
	return 0;
}
