// Copyright (C) 2026 Lubos Dolezel
// SPDX-License-Identifier: GPL-3.0-or-later

#include "TempPath.h"
#include "DiskImage.h"
#include "MacBinary.h"
#include "MemoryReader.h"
#include "NDIFReader.h"
#include "apm.h"
#include "be.h"
#include "dmg.h"
#include "exceptions.h"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/xattr.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <thread>
#include <unistd.h>
#include <vector>

#ifdef __linux__
static std::atomic<int> g_xattrError{0};
static std::atomic<unsigned> g_xattrCalls{0};

extern "C" ssize_t getxattr(const char* path, const char* name, void* value, size_t size) noexcept
{
	++g_xattrCalls;
	const int error = g_xattrError.load();
	if (error)
	{
		errno = error;
		return -1;
	}
	return syscall(SYS_getxattr, path, name, value, size);
}
#endif

namespace
{
using Bytes = std::vector<uint8_t>;
constexpr size_t SectorSize = 512;

void check(bool condition, const std::string& message)
{
	if (!condition)
		throw std::runtime_error(message);
}

template<typename Error, typename Function>
void expectError(Function operation, const std::string& description)
{
	try
	{
		operation();
	}
	catch (const Error&)
	{
		return;
	}
	throw std::runtime_error("expected error: " + description);
}

void put16(Bytes& bytes, size_t offset, uint16_t value)
{
	bytes.at(offset) = value >> 8;
	bytes.at(offset + 1) = value;
}

void put24(Bytes& bytes, size_t offset, uint32_t value)
{
	bytes.at(offset) = value >> 16;
	bytes.at(offset + 1) = value >> 8;
	bytes.at(offset + 2) = value;
}

void put32(Bytes& bytes, size_t offset, uint32_t value)
{
	put16(bytes, offset, value >> 16);
	put16(bytes, offset + 2, value);
}

uint32_t get32(const Bytes& bytes, size_t offset)
{
	return uint32_t(bytes.at(offset)) << 24 | uint32_t(bytes.at(offset + 1)) << 16 |
		uint32_t(bytes.at(offset + 2)) << 8 | bytes.at(offset + 3);
}

struct MapEntry
{
	uint32_t sector;
	uint8_t type;
	uint32_t offset;
	uint32_t length;
};

Bytes blockMap(uint32_t sectors, const std::vector<MapEntry>& entries, uint32_t dataStart = 0)
{
	Bytes map(128 + entries.size() * 12);
	put16(map, 0, 0x000b);
	const std::string name = "NDIFTest";
	map[4] = name.size();
	std::copy(name.begin(), name.end(), map.begin() + 5);
	put32(map, 68, sectors);
	uint32_t largest = 0;
	for (size_t index = 1; index < entries.size(); ++index)
		if (entries[index].sector > entries[index - 1].sector)
			largest = std::max(largest, entries[index].sector - entries[index - 1].sector);
	put32(map, 72, largest);
	put32(map, 76, dataStart);
	put32(map, 124, entries.size());
	for (size_t index = 0; index < entries.size(); ++index)
	{
		const size_t at = 128 + index * 12;
		put24(map, at, entries[index].sector);
		map[at + 3] = entries[index].type;
		put32(map, at + 4, entries[index].offset);
		put32(map, at + 8, entries[index].length);
	}
	return map;
}

Bytes resourceFork(const Bytes& map)
{
	constexpr size_t dataOffset = 256;
	const size_t dataLength = 4 + map.size();
	const size_t mapOffset = dataOffset + dataLength;
	constexpr size_t mapLength = 50;
	Bytes fork(mapOffset + mapLength);
	put32(fork, 0, dataOffset);
	put32(fork, 4, mapOffset);
	put32(fork, 8, dataLength);
	put32(fork, 12, mapLength);
	put32(fork, dataOffset, map.size());
	std::copy(map.begin(), map.end(), fork.begin() + dataOffset + 4);

	std::copy_n(fork.begin(), 16, fork.begin() + mapOffset);
	put16(fork, mapOffset + 24, 28);
	put16(fork, mapOffset + 26, mapLength);
	put16(fork, mapOffset + 28, 0); // one resource type
	fork[mapOffset + 30] = 'b';
	fork[mapOffset + 31] = 'c';
	fork[mapOffset + 32] = 'e';
	fork[mapOffset + 33] = 'm';
	put16(fork, mapOffset + 34, 0); // one resource
	put16(fork, mapOffset + 36, 10); // reference offset from the type list
	put16(fork, mapOffset + 38, 128);
	put16(fork, mapOffset + 40, 0xffff);
	put32(fork, mapOffset + 42, 0);
	return fork;
}

Bytes minimalMFS()
{
	constexpr size_t sectors = 48;
	Bytes image(sectors * SectorSize);
	const size_t header = 2 * SectorSize;
	put16(image, header, 0xd2d7);
	put16(image, header + 14, 4);
	put16(image, header + 16, 1);
	put16(image, header + 18, 40);
	put32(image, header + 20, SectorSize);
	put32(image, header + 24, SectorSize);
	put16(image, header + 28, 8);
	put32(image, header + 30, 16);
	put16(image, header + 34, 40);
	const std::string name = "NDIFTest";
	image[header + 36] = name.size();
	std::copy(name.begin(), name.end(), image.begin() + header + 37);
	return image;
}

std::string base64(const Bytes& input)
{
	static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string output;
	for (size_t index = 0; index < input.size(); index += 3)
	{
		uint32_t value = uint32_t(input[index]) << 16;
		if (index + 1 < input.size()) value |= uint32_t(input[index + 1]) << 8;
		if (index + 2 < input.size()) value |= input[index + 2];
		output += digits[(value >> 18) & 63];
		output += digits[(value >> 12) & 63];
		output += index + 1 < input.size() ? digits[(value >> 6) & 63] : '=';
		output += index + 2 < input.size() ? digits[value & 63] : '=';
	}
	return output;
}

Bytes udif(const Bytes& volume)
{
	Bytes table(sizeof(BLKXTable) + 2 * sizeof(BLKXRun));
	BLKXTable* blocks = reinterpret_cast<BLKXTable*>(table.data());
	blocks->fUDIFBlocksSignature = htobe32(0x6d697368);
	blocks->infoVersion = htobe32(1);
	blocks->sectorCount = htobe64(volume.size() / SectorSize);
	blocks->blocksRunCount = htobe32(2);
	blocks->runs[0].type = htobe32(uint32_t(RunType::Raw));
	blocks->runs[0].sectorCount = htobe64(volume.size() / SectorSize);
	blocks->runs[0].compLength = htobe64(volume.size());
	blocks->runs[1].type = htobe32(uint32_t(RunType::Terminator));
	blocks->runs[1].sectorStart = htobe64(volume.size() / SectorSize);
	const std::string xml =
		"<?xml version=\"1.0\"?><plist><dict><key>resource-fork</key><dict><key>blkx</key><array>"
		"<dict><key>Data</key><data>" + base64(table) +
		"</data><key>ID</key><string>0</string><key>Name</key><string>Whole Disk (Apple_MFS : 0)</string></dict>"
		"</array></dict></dict></plist>";

	Bytes image = volume;
	UDIFResourceFile trailer{};
	trailer.fUDIFSignature = htobe32(UDIF_SIGNATURE);
	trailer.fUDIFVersion = htobe32(4);
	trailer.fUDIFHeaderSize = htobe32(512);
	trailer.fUDIFDataForkLength = htobe64(volume.size());
	trailer.fUDIFXMLOffset = htobe64(image.size());
	trailer.fUDIFXMLLength = htobe64(xml.size());
	trailer.fUDIFSectorCount = htobe64(volume.size() / SectorSize);
	image.insert(image.end(), xml.begin(), xml.end());
	const size_t at = image.size();
	image.resize(at + 512);
	std::memcpy(image.data() + at, &trailer, sizeof(trailer));
	return image;
}

Bytes repeatedZeroADC()
{
	Bytes encoded{0x80, 0, 0x40, 0, 0}; // one literal, then four bytes at distance one
	for (size_t index = 0; index < 28; ++index)
	{
		encoded.push_back(0x3c); // eighteen bytes at distance one
		encoded.push_back(0);
	}
	encoded.push_back(0); // three bytes at distance one
	encoded.push_back(0);
	return encoded;
}

struct NDIF
{
	Bytes data;
	Bytes resource;
};

NDIF compressedMFS()
{
	const Bytes volume = minimalMFS();
	NDIF image;
	image.data.insert(image.data.end(), volume.begin(), volume.begin() + 4 * SectorSize);
	const Bytes compressed = repeatedZeroADC();
	image.data.insert(image.data.end(), compressed.begin(), compressed.end());
	image.resource = resourceFork(blockMap(volume.size() / SectorSize, {
		{0, 2, 0, 4 * SectorSize},
		{4, 0x83, 4 * SectorSize, uint32_t(compressed.size())},
		{5, 0, 0, 0},
		{uint32_t(volume.size() / SectorSize), 0xff, uint32_t(image.data.size()), 0}
	}));
	return image;
}

Bytes macBinary(const Bytes& data, const Bytes& resource)
{
	const size_t resourceStart = 128 + ((data.size() + 127) / 128) * 128;
	Bytes output(resourceStart + resource.size());
	MacBinaryHeader header{};
	header.filename_len = 8;
	std::memcpy(header.filename, "test.img", 8);
	header.data_len = htobe32(data.size());
	header.resource_len = htobe32(resource.size());
	header.signature = htobe32(0x6d42494e);
	header.version_write = 130;
	header.version_read = 129;
	std::memcpy(output.data(), &header, sizeof(header));
	std::copy(data.begin(), data.end(), output.begin() + 128);
	std::copy(resource.begin(), resource.end(), output.begin() + resourceStart);
	return output;
}

Bytes appleDouble(const Bytes& resource)
{
	Bytes output(38 + resource.size());
	put32(output, 0, 0x00051607);
	put32(output, 4, 0x00020000);
	put16(output, 24, 1);
	put32(output, 26, 2);
	put32(output, 30, 38);
	put32(output, 34, resource.size());
	std::copy(resource.begin(), resource.end(), output.begin() + 38);
	return output;
}

Bytes duplicateAppleDouble(const Bytes& resource)
{
	Bytes output(50 + 2 * resource.size());
	put32(output, 0, 0x00051607);
	put32(output, 4, 0x00020000);
	put16(output, 24, 2);
	put32(output, 26, 2);
	put32(output, 30, 50);
	put32(output, 34, resource.size());
	put32(output, 38, 2);
	put32(output, 42, 50 + resource.size());
	put32(output, 46, resource.size());
	std::copy(resource.begin(), resource.end(), output.begin() + 50);
	std::copy(resource.begin(), resource.end(), output.begin() + 50 + resource.size());
	return output;
}

Bytes partitioned(const Bytes& volume)
{
	constexpr uint32_t first = 8;
	const uint32_t sectors = volume.size() / SectorSize;
	Bytes disk((first + sectors) * SectorSize);
	Block0 block{};
	block.sbSig = htobe16(BLOCK0_SIGNATURE);
	block.sbBlkSize = htobe16(SectorSize);
	block.sbBlkCount = htobe32(first + sectors);
	std::memcpy(disk.data(), &block, sizeof(block));
	DPME entry{};
	entry.dpme_signature = htobe16(DPME_SIGNATURE);
	entry.dpme_map_entries = htobe32(2);
	entry.dpme_pblock_start = htobe32(1);
	entry.dpme_pblocks = htobe32(first - 1);
	entry.dpme_lblocks = entry.dpme_pblocks;
	std::strcpy(entry.dpme_name, "Partition map");
	std::strcpy(entry.dpme_type, "Apple_partition_map");
	std::memcpy(disk.data() + SectorSize, &entry, sizeof(entry));
	entry.dpme_pblock_start = htobe32(first);
	entry.dpme_pblocks = htobe32(sectors);
	entry.dpme_lblocks = entry.dpme_pblocks;
	std::strcpy(entry.dpme_name, "MFS");
	std::strcpy(entry.dpme_type, "Apple_MFS");
	std::memcpy(disk.data() + 2 * SectorSize, &entry, sizeof(entry));
	std::copy(volume.begin(), volume.end(), disk.begin() + first * SectorSize);
	return disk;
}

NDIF storedImage(const Bytes& disk)
{
	check(disk.size() % SectorSize == 0, "stored test disk sector alignment");
	NDIF image{disk, {}};
	image.resource = resourceFork(blockMap(disk.size() / SectorSize, {
		{0, 2, 0, uint32_t(disk.size())},
		{uint32_t(disk.size() / SectorSize), 0x7f, uint32_t(disk.size()), 0}
	}));
	return image;
}

void writeFile(const std::string& path, const Bytes& bytes)
{
	const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
	check(fd >= 0, "cannot create test file");
	size_t done = 0;
	while (done < bytes.size())
	{
		const ssize_t count = write(fd, bytes.data() + done, bytes.size() - done);
		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0)
			break;
		done += count;
	}
	const int result = close(fd);
	check(done == bytes.size() && result == 0, "cannot write test file");
}

class TempImage
{
public:
	explicit TempImage(const Bytes& bytes)
	{
		const int fd = mkstemp(&m_path[0]);
		check(fd >= 0, "cannot create temporary image");
		close(fd);
		writeFile(m_path, bytes);
	}
	~TempImage()
	{
		unlink(m_path.c_str());
		unlink(companion().c_str());
	}
	const char* path() const { return m_path.c_str(); }
	std::string companion() const
	{
		const std::string path = m_path;
		const size_t slash = path.rfind('/');
		return path.substr(0, slash + 1) + "._" + path.substr(slash + 1);
	}
private:
	std::string m_path = testTempPath("ndif-test-XXXXXX");
};

void verifyVolume(const char* path, const std::string& scheme = "")
{
	DiskImage image;
	openDiskImage(path, image);
	check(image.volumeName() == "NDIFTest", "NDIF volume name");
	check(partitionScheme(image) == scheme, "NDIF partition scheme");
	check(image.openVolume()->listDirectory("/").empty(), "NDIF volume contents");
}

void verifyPlainImage(const Bytes& bytes, const Bytes& companion)
{
	TempImage image(bytes);
	writeFile(image.companion(), companion);
	verifyVolume(image.path());
}

void verifyCompanionIsSpeculative(const Bytes& companion)
{
	verifyPlainImage(minimalMFS(), companion);
	verifyPlainImage(udif(minimalMFS()), companion);
}

std::shared_ptr<Reader> openMapped(const Bytes& data, const Bytes& map);

void testReader()
{
	const Bytes expected = minimalMFS();
	const NDIF image = compressedMFS();
	auto reader = openNDIF(std::make_shared<MemoryReader>(image.data),
		std::make_shared<MemoryReader>(image.resource));
	check(reader && reader->length() == expected.size(), "NDIF reader length");
	Bytes output(37);
	for (size_t offset = 0; offset < expected.size(); ++offset)
	{
		const size_t amount = std::min(output.size(), expected.size() - offset);
		check(reader->read(output.data(), output.size(), offset) == int32_t(amount) &&
				std::equal(output.begin(), output.begin() + amount, expected.begin() + offset),
			"NDIF random read at every byte");
	}
	check(reader->read(output.data(), output.size(), 4 * SectorSize - 7) == int32_t(output.size()),
		"NDIF read across stored and ADC chunks");
	check(reader->read(output.data(), output.size(), 5 * SectorSize - 7) == int32_t(output.size()),
		"NDIF read across ADC and zero chunks");
	check(reader->read(output.data(), output.size(), expected.size()) == 0, "NDIF read at EOF");
	expectError<io_error>([&] { reader->read(output.data(), -1, 0); }, "negative NDIF read");

	Bytes prefixed(4, 0xff);
	prefixed.insert(prefixed.end(), SectorSize, 0x2a);
	auto offsetReader = openMapped(prefixed, blockMap(1, {
		{0, 2, 0, SectorSize}, {1, 0x7f, SectorSize, 0}
	}, 4));
	check(offsetReader->read(output.data(), output.size(), 0) == int32_t(output.size()) &&
			std::all_of(output.begin(), output.end(), [](uint8_t byte) { return byte == 0x2a; }),
		"NDIF data-fork base offset");
}

Bytes literalADC(uint8_t value)
{
	Bytes encoded;
	for (unsigned part = 0; part < 4; ++part)
	{
		encoded.push_back(0xff);
		encoded.insert(encoded.end(), 128, value);
	}
	return encoded;
}

void testConcurrentReads()
{
	const Bytes first = literalADC(0x31);
	const Bytes second = literalADC(0xa7);
	Bytes data = first;
	data.insert(data.end(), second.begin(), second.end());
	auto reader = openMapped(data, blockMap(2, {
		{0, 0x83, 0, uint32_t(first.size())},
		{1, 0x83, uint32_t(first.size()), uint32_t(second.size())},
		{2, 0x7f, 0, 0}
	}));
	std::atomic<bool> correct{true};
	std::vector<std::thread> threads;
	for (unsigned thread = 0; thread < 8; ++thread)
	{
		threads.emplace_back([&, thread] {
			try
			{
				for (unsigned iteration = 0; iteration < 2000; ++iteration)
				{
					const uint64_t sector = (thread + iteration) & 1;
					uint8_t output[31];
					if (reader->read(output, sizeof(output), sector * SectorSize + iteration % 400) != sizeof(output) ||
							!std::all_of(output, output + sizeof(output), [sector](uint8_t byte) {
								return byte == (sector ? 0xa7 : 0x31);
							}))
						correct = false;
				}
			}
			catch (const std::exception&)
			{
				correct = false;
			}
		});
	}
	for (auto& thread : threads)
		thread.join();
	check(correct, "concurrent NDIF ADC reads");
}

void testContainers()
{
	const NDIF image = compressedMFS();
	TempImage wrapped(macBinary(image.data, image.resource));
	verifyVolume(wrapped.path());

	TempImage sidecar(image.data);
	writeFile(sidecar.companion(), appleDouble(image.resource));
	verifyVolume(sidecar.path());

	TempImage extended(image.data);
	if (setxattr(extended.path(), "user.com.apple.ResourceFork", image.resource.data(), image.resource.size(), 0) != 0)
	{
		if (errno == ENOTSUP || errno == EOPNOTSUPP)
			std::puts("SKIP: resource-fork extended attributes are unavailable");
		else
			throw std::runtime_error("cannot set test resource-fork extended attribute");
	}
	else
	{
		verifyVolume(extended.path());
		const int fd = open(extended.path(), O_RDONLY | O_CLOEXEC);
		check(fd >= 0, "cannot reopen xattr NDIF data fork");
		DiskImage reopened;
		openDiskImage(fd, extended.path(), reopened);
		close(fd);
		check(reopened.volumeName() == "NDIFTest", "descriptor reopen retains NDIF resource fork");
	}

	const NDIF apm = storedImage(partitioned(minimalMFS()));
	TempImage partitionMap(macBinary(apm.data, apm.resource));
	verifyVolume(partitionMap.path(), "Apple_partition_scheme");
}

void testSpeculativeResourceForks()
{
	const NDIF image = compressedMFS();
	verifyCompanionIsSpeculative(Bytes(12, 0));

	Bytes wrongVersion = appleDouble(image.resource);
	put32(wrongVersion, 4, 0x00010000);
	verifyCompanionIsSpeculative(wrongVersion);
	verifyCompanionIsSpeculative(duplicateAppleDouble(image.resource));

	Bytes emptyEntry(38);
	put32(emptyEntry, 0, 0x00051607);
	put32(emptyEntry, 4, 0x00020000);
	put16(emptyEntry, 24, 1);
	put32(emptyEntry, 26, 2);
	verifyCompanionIsSpeculative(emptyEntry);

	Bytes outside = appleDouble(image.resource);
	put32(outside, 30, outside.size() + 1);
	verifyCompanionIsSpeculative(outside);
	verifyCompanionIsSpeculative(appleDouble(Bytes(32, 0)));
	Bytes unrelated = image.resource;
	const size_t mapOffset = get32(unrelated, 4);
	std::copy_n("TEXT", 4, unrelated.begin() + mapOffset + 30);
	verifyCompanionIsSpeculative(appleDouble(unrelated));

	for (const Bytes& bytes : { minimalMFS(), udif(minimalMFS()) })
	{
		TempImage plain(bytes);
		writeFile(plain.companion(), appleDouble(image.resource));
		if (chmod(plain.companion().c_str(), 0) == 0)
		{
			if (access(plain.companion().c_str(), R_OK) != 0)
				verifyVolume(plain.path());
			else
				std::puts("SKIP: cannot make AppleDouble companion unreadable");
			chmod(plain.companion().c_str(), 0600);
		}
	}

#ifdef __linux__
	for (const Bytes& bytes : { minimalMFS(), udif(minimalMFS()) })
	{
		TempImage plain(bytes);
		const Bytes damaged(32, 0);
		if (setxattr(plain.path(), "user.com.apple.ResourceFork", damaged.data(), damaged.size(), 0) == 0)
			verifyVolume(plain.path());
		else if (errno != ENOTSUP && errno != EOPNOTSUPP)
			throw std::runtime_error("cannot set malformed resource-fork extended attribute");
	}

	for (int error : { EACCES, EPERM, ERANGE, ELOOP })
	{
		g_xattrCalls = 0;
		g_xattrError = error;
		TempImage raw(minimalMFS());
		TempImage dmg(udif(minimalMFS()));
		verifyVolume(raw.path());
		verifyVolume(dmg.path());
		check(g_xattrCalls >= 2, "forced resource-fork xattr error reached discovery");
		g_xattrError = 0;
	}
#endif

	std::string directory = testTempPath("ndif-long-name-XXXXXX");
	check(mkdtemp(&directory[0]) != nullptr, "cannot create long-name test directory");
	const long limit = pathconf(directory.c_str(), _PC_NAME_MAX);
	check(limit > 2, "invalid NAME_MAX for test directory");
	for (const Bytes& bytes : { minimalMFS(), udif(minimalMFS()) })
	{
		const std::string path = std::string(directory) + "/" + std::string(limit, 'n');
		writeFile(path, bytes);
		verifyVolume(path.c_str());
		unlink(path.c_str());
	}
	rmdir(directory.c_str());

	TempImage wrapped(macBinary(minimalMFS(), Bytes(32, 0)));
	verifyVolume(wrapped.path());
}

std::shared_ptr<Reader> openMapped(const Bytes& data, const Bytes& map)
{
	return openNDIF(std::make_shared<MemoryReader>(data),
		std::make_shared<MemoryReader>(resourceFork(map)));
}

void testDamage()
{
	const Bytes data(2048, 0x5a);
	const auto rejects = [&](uint32_t sectors, std::vector<MapEntry> entries, const std::string& description) {
		expectError<std::runtime_error>([&] { openMapped(data, blockMap(sectors, entries)); }, description);
	};
	rejects(2, {{0, 2, 0, 512}, {0, 2, 512, 512}, {2, 0x7f, 1024, 0}}, "empty chunk");
	rejects(2, {{1, 2, 0, 512}, {2, 0x7f, 512, 0}}, "missing initial chunk");
	rejects(2, {{0, 2, 0, 1024}, {1, 0x7f, 1024, 0}}, "end before sector count");
	rejects(2, {{0, 2, 0, 512}, {2, 2, 512, 0}}, "missing end marker");
	rejects(2, {{0, 2, 1800, 1024}, {2, 0x7f, 0, 0}}, "data outside fork");
	rejects(2, {{0, 2, 0, 511}, {1, 0, 0, 0}, {2, 0x7f, 0, 0}}, "stored length mismatch");
	rejects(2, {{0, 2, 0, 512}, {1, 2, 256, 512}, {2, 0x7f, 0, 0}}, "overlapping data");
	rejects(2, {{0, 0x80, 0, 1}, {1, 0, 0, 0}, {2, 0x7f, 0, 0}}, "KenCode at open time");
	rejects(2, {{0, 0x91, 0, 1}, {1, 0, 0, 0}, {2, 0x7f, 0, 0}}, "unknown chunk at open time");
	rejects(0xffffffff, {{0, 0, 0, 0}, {0xffffff, 0x7f, 0, 0}}, "sector count beyond entry range");

	Bytes badCount = blockMap(1, {{0, 0, 0, 0}, {1, 0x7f, 0, 0}});
	put32(badCount, 124, 0xffffffff);
	expectError<io_error>([&] { openMapped(data, badCount); }, "chunk count outside map");
	Bytes version = blockMap(1, {{0, 0, 0, 0}, {1, 0x7f, 0, 0}});
	put16(version, 0, 10);
	check(openMapped(data, version) != nullptr, "NDIF version 10");
	put16(version, 0, 12);
	check(openMapped(data, version) != nullptr, "NDIF version 12");

	Bytes padded = blockMap(2, {{0, 0, 0x12345678, 99}, {2, 0x7f, 0x87654321, 77}});
	put32(padded, 72, 0);
	padded.insert(padded.end(), 19, 0xaa);
	auto relaxed = openMapped(data, padded);
	Bytes zeros(1024, 0xff);
	check(relaxed->read(zeros.data(), zeros.size(), 0) == int32_t(zeros.size()) &&
			std::all_of(zeros.begin(), zeros.end(), [](uint8_t byte) { return byte == 0; }),
		"unused NDIF header, zero-chunk, end-marker fields and map padding are ignored");

	Bytes badResource = resourceFork(blockMap(1, {{0, 0, 0, 0}, {1, 0x7f, 0, 0}}));
	put32(badResource, 4, badResource.size() + 1);
	check(openNDIF(std::make_shared<MemoryReader>(data), std::make_shared<MemoryReader>(badResource)) == nullptr,
		"resource fork without a usable map is not NDIF");
	badResource = resourceFork(blockMap(1, {{0, 0, 0, 0}, {1, 0x7f, 0, 0}}));
	const uint32_t mapOffset = uint32_t(260 + blockMap(1, {{0, 0, 0, 0}, {1, 0x7f, 0, 0}}).size());
	put32(badResource, mapOffset + 42, 0x00ffffff);
	expectError<io_error>([&] {
		openNDIF(std::make_shared<MemoryReader>(data), std::make_shared<MemoryReader>(badResource));
	}, "resource data pointer outside fork");
	Bytes shortADC{0x80, 0x33};
	auto shortReader = openMapped(shortADC, blockMap(1, {
		{0, 0x83, 0, uint32_t(shortADC.size())}, {1, 0x7f, uint32_t(shortADC.size()), 0}
	}));
	uint8_t byte;
	expectError<io_error>([&] { shortReader->read(&byte, 1, 0); }, "ADC decodes too little");
	Bytes invalidADC{0, 0};
	auto invalidReader = openMapped(invalidADC, blockMap(1, {
		{0, 0x83, 0, uint32_t(invalidADC.size())}, {1, 0x7f, uint32_t(invalidADC.size()), 0}
	}));
	expectError<io_error>([&] { invalidReader->read(&byte, 1, 0); }, "ADC back-reference before output");
	Bytes longADC(5 * 129);
	for (size_t at = 0; at < longADC.size(); at += 129)
		longADC[at] = 0xff;
	auto longReader = openMapped(longADC, blockMap(1, {
		{0, 0x83, 0, uint32_t(longADC.size())}, {1, 0x7f, uint32_t(longADC.size()), 0}
	}));
	expectError<io_error>([&] { longReader->read(&byte, 1, 0); }, "ADC decodes too much");

	const Bytes kenMap = blockMap(1, {{0, 0x80, 0, 1}, {1, 0x7f, 1, 0}});
	TempImage ken(macBinary(Bytes{0}, resourceFork(kenMap)));
	DiskImage ignored;
	expectError<function_not_implemented_error>([&] { openDiskImage(ken.path(), ignored); },
		"KenCode rejected while image is attached");
}
}

int main()
{
	try
	{
		testReader();
		testConcurrentReads();
		testContainers();
		testSpeculativeResourceForks();
		testDamage();
	}
	catch (const std::exception& error)
	{
		std::fprintf(stderr, "FAIL: %s\n", error.what());
		return 1;
	}
	std::puts("PASS");
	return 0;
}
