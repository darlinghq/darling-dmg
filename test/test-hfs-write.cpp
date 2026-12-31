// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "DiskImage.h"
#include "FileReader.h"
#include "HFSWriteCheck.h"
#include "HFSWriteTree.h"
#include "HFSWriteVolume.h"
#include "HFSHighLevelVolume.h"
#include <unicode/uchar.h>
#include <unicode/utf8.h>
#include "TempPath.h"
#include "be.h"
#include "unichar.h"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <iostream>
#include <random>
#include <set>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <zlib.h>

namespace
{
using Bytes = std::vector<uint8_t>;
constexpr uint64_t MiB = 1024 * 1024;
constexpr uint64_t GiB = 1024 * MiB;
const char* checker = nullptr;

void require(bool condition, const std::string& message)
{
	if (!condition)
		throw std::runtime_error(message);
}

template<class Call> void expect(int code, Call call)
{
	try
	{
		call();
	}
	catch (const StorageError& failure)
	{
		require(failure.code().value() == code, "unexpected errno for " + std::string(failure.what()) +
			", wanted " + std::to_string(code));
		return;
	}
	throw std::runtime_error("expected errno " + std::to_string(code));
}

void eraseDirectory(const std::string& path)
{
	DIR* dir = opendir(path.c_str());
	if (!dir)
		return;
	while (const dirent* child = readdir(dir))
	{
		if (!strcmp(child->d_name, ".") || !strcmp(child->d_name, ".."))
			continue;
		const std::string file = path + "/" + child->d_name;
		struct stat status;
		if (lstat(file.c_str(), &status) == 0 && S_ISDIR(status.st_mode))
			eraseDirectory(file);
		else
			unlink(file.c_str());
	}
	closedir(dir);
	rmdir(path.c_str());
}

class Scratch
{
public:
	Scratch() : directory(testTempPath("hfs-write-XXXXXX"))
	{
		require(mkdtemp(&directory[0]), "cannot make test directory");
	}
	~Scratch() { eraseDirectory(directory); }
	std::string file(const std::string& name) const { return directory + "/" + name; }
private:
	std::string directory;
};

Bytes read(Reader& image, uint64_t offset, size_t count)
{
	Bytes data(count);
	require(image.read(data.data(), data.size(), offset) == int32_t(count), "short test image read");
	return data;
}

void extract(Reader& image, VolumeRange range, const std::string& path, const std::string& raw)
{
	const int output = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
	require(output >= 0, "cannot create fsck input");
	const int source = raw.empty() ? -1 : open(raw.c_str(), O_RDONLY | O_CLOEXEC);
	try
	{
		require(ftruncate(output, range.length) == 0, "cannot size fsck input");
		Bytes bytes(512 * 1024);
		for (uint64_t at = range.offset; at < range.offset + range.length;)
		{
			uint64_t end = range.offset + range.length;
			if (source >= 0)
			{
				const auto data = lseek(source, at, SEEK_DATA);
				if (data < 0 && errno == ENXIO)
					break;
				require(data >= 0, "SEEK_DATA failed on raw test image");
				if (uint64_t(data) >= end)
					break;
				at = data;
				const auto hole = lseek(source, at, SEEK_HOLE);
				require(hole > data, "SEEK_HOLE failed on raw test image");
				end = std::min<uint64_t>(end, hole);
			}
			const int32_t size = std::min<uint64_t>(end - at, bytes.size());
			require(image.read(bytes.data(), size, at) == size, "short volume extraction read");
			if (std::any_of(bytes.begin(), bytes.begin() + size, [](uint8_t b) { return b != 0; }))
				require(pwrite(output, bytes.data(), size, at - range.offset) == size, "short volume extraction write");
			at += size;
		}
	}
	catch (...)
	{
		if (source >= 0)
			close(source);
		close(output);
		throw;
	}
	if (source >= 0)
		close(source);
	close(output);
}

void fsck(const std::string& path)
{
	if (!checker)
		return;
	int exchange[2];
	require(pipe(exchange) == 0, "cannot pipe fsck output");
	const pid_t child = fork();
	require(child >= 0, "cannot run fsck.hfsplus");
	if (!child)
	{
		close(exchange[0]);
		dup2(exchange[1], STDOUT_FILENO);
		dup2(exchange[1], STDERR_FILENO);
		close(exchange[1]);
		execl(checker, checker, "-n", "-f", "-d", path.c_str(), static_cast<char*>(nullptr));
		_exit(127);
	}
	close(exchange[1]);
	std::string output;
	std::array<char, 4096> buffer;
	for (;;)
	{
		const auto n = ::read(exchange[0], buffer.data(), buffer.size());
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (output.size() < 1024 * 1024)
			output.append(buffer.data(), n);
	}
	close(exchange[0]);
	int status;
	pid_t result;
	do result = waitpid(child, &status, 0); while (result < 0 && errno == EINTR);
	require(result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
		output.find("appears to be OK") != std::string::npos, "fsck failed for " + path + "\n" + output);
}

struct Fixture
{
	Scratch space;
	StoreFormat type;
	std::string path;
	std::shared_ptr<WritableStore> store;
	VolumeRange range;
	std::unique_ptr<HFSWriteVolume> volume;

	Fixture(uint64_t bytes, StoreFormat type = StoreFormat::Raw, PartitionMap map = PartitionMap::None,
		bool binary = false, uint32_t block = 4096, uint64_t band = 0)
		: type(type), path(space.file(type == StoreFormat::SparseBundle ? "image.sparsebundle" : "image")),
		  store(WritableStore::create(path, type, bytes, band)), range(writePartitionMap(*store, map))
	{
		HFSWriteVolume::Format format;
		format.name = "Caf\xc3\xa9";
		format.caseSensitive = binary;
		format.blockSize = block;
		HFSWriteVolume::format(store, range, format);
		volume = HFSWriteVolume::open(store, range);
	}
	void closeWriter()
	{
		volume->close();
		volume.reset();
		store.reset();
	}
	void checkDisk(Reader* input = nullptr)
	{
		if (!input)
		{
			require(type == StoreFormat::Raw, "a decoded sparse store is required");
			FileReader raw(path);
			checkDisk(&raw);
			return;
		}
		checkHFSImage(*input, range.offset, range.length);
		if (!checker)
			return;
		if (type == StoreFormat::Raw && !range.offset && range.length == input->length())
			fsck(path);
		else
		{
			const std::string partition = space.file("partition");
			extract(*input, range, partition, type == StoreFormat::Raw ? path : "");
			fsck(partition);
			require(unlink(partition.c_str()) == 0, "could not remove extracted test volume");
		}
	}
	DiskImage reader() const
	{
		DiskImage image;
		openDiskImage(path.c_str(), image);
		require(image.volumeName() == "Cafe\xcc\x81", "volume name was not decomposed");
		return image;
	}
};

uint64_t little(const Bytes& data, size_t at, size_t count)
{
	uint64_t value = 0;
	for (size_t i = count; i; --i)
		value = (value << 8) | data.at(at + i - 1);
	return value;
}

void putBig(Bytes& bytes, size_t offset, size_t width, uint64_t value)
{
	for (size_t i = 0; i < width; ++i)
		bytes.at(offset + width - 1 - i) = value >> (i * 8);
}

void sparseIndexes()
{
	// Build the expected bytes independently of WritableStore.
	constexpr uint64_t indexSize = 4096;
	constexpr uint32_t bands = 2100;
	constexpr uint64_t next = indexSize + 1008 * MiB;
	constexpr uint64_t last = next + indexSize + 1010 * MiB;
	constexpr uint64_t size = bands * MiB;
	constexpr uint64_t large = uint64_t(2) << 40;
	Scratch area;
	const auto path = area.file("bands.sparseimage");
	auto store = WritableStore::create(path, StoreFormat::SparseImage, size);
	FileReader file(path);
	Bytes head(indexSize);
	memcpy(head.data(), "sprs", 4);
	putBig(head, 4, 4, 3);
	putBig(head, 8, 4, 2048);
	putBig(head, 16, 4, size / 512);
	putBig(head, 28, 8, size / 512);
	require(read(file, 0, indexSize) == head, "empty sparse image header differs");
	const uint32_t zero = 0;
	store->write(&zero, sizeof(zero), 31 * MiB);
	require(file.length() == indexSize, "empty sparse image allocated a zero band");
	Bytes middle(indexSize), tail(indexSize);
	memcpy(middle.data(), "sprs", 4);
	memcpy(tail.data(), "sprs", 4);
	putBig(head, 12, 4, 1);
	putBig(head, 20, 8, next);
	putBig(middle, 8, 4, 1);
	putBig(middle, 12, 8, last);
	putBig(tail, 4, 4, 1);
	putBig(tail, 8, 4, 1);
	for (uint32_t slot = 0; slot < bands; ++slot)
	{
		const uint32_t id = (slot * 37) % bands;
		const uint32_t data = id + 0x11220000;
		if (slot == 1009 || slot == 2019)
		{
			store.reset();
			store = WritableStore::open(path);
		}
		store->write(&data, sizeof(data), id * MiB + 17);
		if (slot < 1008)
			putBig(head, 64 + 4 * slot, 4, id + 1);
		else if (slot < 2018)
			putBig(middle, 56 + 4 * (slot - 1008), 4, id + 1);
		else
			putBig(tail, 56 + 4 * (slot - 2018), 4, id + 1);
	}
	store.reset();
	require(read(file, 0, indexSize) == head && read(file, next, indexSize) == middle &&
		read(file, last, indexSize) == tail, "sparse image index bytes differ");
	struct stat info{};
	require(stat(path.c_str(), &info) == 0 && uint64_t(info.st_blocks) * 512 < 32 * MiB,
		"2100-band test image is not sparse");
	auto backing = std::make_shared<FileReader>(path);
	auto decoded = openSparseImage(backing);
	require(decoded && decoded->length() == size, "2100 MiB virtual size differs");
	for (uint32_t id = 0; id < bands; ++id)
	{
		uint32_t value = 0;
		require(decoded->read(&value, sizeof(value), id * MiB + 17) == sizeof(value) &&
			value == id + 0x11220000, "wrong decoded sparse image band");
	}
	decoded.reset();
	store = WritableStore::open(path);
	store->grow(large);
	store->flush();
	store.reset();
	putBig(head, 16, 4, 0);
	putBig(head, 28, 8, large / 512);
	require(read(file, 0, indexSize) == head, "growth changed unrelated sparse header fields");
	decoded = openSparseImage(backing);
	require(decoded && decoded->length() == large, "64-bit sparse image size was lost");
	require(read(*decoded, bands * MiB, 16) == Bytes(16), "missing sparse band must read as zeros");
	decoded.reset();

	const int fd = open(path.c_str(), O_RDWR | O_CLOEXEC);
	require(fd >= 0, "cannot edit test sparse indexes");
	auto damage = [&](uint64_t offset, size_t width, uint64_t damaged, uint64_t original) {
		Bytes bytes(width);
		putBig(bytes, 0, width, damaged);
		require(pwrite(fd, bytes.data(), width, offset) == ssize_t(width), "cannot damage test sparse image");
		expect(EIO, [&] { openSparseImage(backing); });
		putBig(bytes, 0, width, original);
		require(pwrite(fd, bytes.data(), width, offset) == ssize_t(width), "cannot restore test sparse image");
	};
	try
	{
		damage(20, 8, file.length() + indexSize, next);
		damage(last + 12, 8, next, 0);
		damage(next + 56, 4, 1, (1008 * 37) % bands + 1);
		damage(64, 4, (large / MiB) + 1, 1);
		damage(last + 56 + 4 * 120, 4, 20000, 0);
	}
	catch (...)
	{
		close(fd);
		throw;
	}
	close(fd);

	const auto small = area.file("512-byte-bands.sparseimage");
	store = WritableStore::create(small, StoreFormat::SparseImage, 1010 * 512, 512);
	for (uint32_t id = 1010; id > 0; --id)
		store->write(&id, sizeof(id), uint64_t(id - 1) * 512 + 508);
	store.reset();
	decoded = openSparseImage(std::make_shared<FileReader>(small));
	for (uint32_t id = 1; id <= 1010; ++id)
	{
		uint32_t value = 0;
		require(decoded->read(&value, sizeof(value), uint64_t(id - 1) * 512 + 508) == sizeof(value) && value == id,
			"wrong nondefault sparse band size");
	}
	std::cout << "2100 MiB, 2100 bands, three exact index blocks, five corruptions rejected; "
		<< info.st_blocks * 512 << " bytes on disk; 1010 additional 512-byte bands\n";
}

void checkGPT(Reader& disk, VolumeRange range)
{
	const auto mbr = read(disk, 0, 512);
	require(mbr[450] == 0xee && little(mbr, 510, 2) == 0xaa55 && little(mbr, 454, 4) == 1, "bad protective MBR");
	const uint64_t final = disk.length() / 512 - 1;
	Bytes previous;
	for (uint64_t at : {uint64_t(1), final})
	{
		auto header = read(disk, at * 512, 512);
		require(!memcmp(header.data(), "EFI PART", 8) && little(header, 24, 8) == at &&
			little(header, 32, 8) == (at == 1 ? final : 1), "GPT headers do not refer to each other");
		const uint32_t given = little(header, 16, 4);
		std::fill(header.begin() + 16, header.begin() + 20, 0);
		require(crc32(0, header.data(), 92) == given, "invalid GPT header CRC");
		const auto entries = read(disk, little(header, 72, 8) * 512, 16384);
		const uint8_t hfsType[] = {0, 0x53, 0x46, 0x48, 0, 0, 0xaa, 0x11, 0xaa, 0x11, 0, 0x30, 0x65, 0x43, 0xec, 0xac};
		require(!memcmp(entries.data(), hfsType, 16) && little(entries, 32, 8) * 512 == range.offset &&
			(little(entries, 40, 8) + 1) * 512 == range.offset + range.length &&
			crc32(0, entries.data(), entries.size()) == little(header, 88, 4), "invalid GPT table or CRC");
		if (!previous.empty())
			require(previous == entries, "GPT table copies differ");
		previous = entries;
	}
}

void containers()
{
	for (const auto kind : {StoreFormat::Raw, StoreFormat::SparseImage, StoreFormat::SparseBundle})
	{
		const auto scheme = kind == StoreFormat::Raw ? PartitionMap::GPT :
			kind == StoreFormat::SparseImage ? PartitionMap::Apple : PartitionMap::None;
		Fixture image(kind == StoreFormat::Raw ? 16 * GiB : 16 * MiB, kind, scheme, false, 4096, MiB);
		expect(EBUSY, [&] { WritableStore::open(image.path); });
		expect(EBUSY, [&] { HFSWriteVolume::open(image.store, image.range); });
		image.volume->create("/test", 0644);
		image.volume->write("/test", "abc", 3, 0);
		image.volume->close();
		image.volume.reset();

		if (kind != StoreFormat::Raw)
		{
			const uint64_t before = kind == StoreFormat::SparseImage ? FileReader(image.path).length() : 0;
			image.store->grow(20 * MiB);
			const Bytes zeros(512);
			image.store->write(zeros.data(), zeros.size(), 19 * MiB);
			if (kind == StoreFormat::SparseBundle)
				require(access((image.path + "/bands/13").c_str(), F_OK) < 0 && errno == ENOENT,
					"all-zero bundle band was materialized");
			else
			{
				FileReader encoded(image.path);
				require(encoded.length() == before, "all-zero sparse image band was materialized");
			}
			require(read(*image.store, 19 * MiB, zeros.size()) == zeros, "absent band does not read as zeros");
			// A bare HFS+ volume keeps its original byte range after its backing store grows.
			image.store->write("band", 4, 18 * MiB);
			image.store->flush();
		}
		else
		{
			checkGPT(*image.store, image.range);
			struct stat st;
			require(stat(image.path.c_str(), &st) == 0 && st.st_blocks * 512ULL < 8 * MiB, "16 GiB image is not sparse");
		}
		image.store.reset();
		const auto reader = image.reader().openVolume();
		require(read(*reader->openFile("/test"), 0, 3) == Bytes({'a', 'b', 'c'}), "container read-only open failed");
		{
			auto writable = HFSWriteVolume::open(image.path);
			require(writable->stat("/test").status.st_size == 3, "partition discovery returned the wrong range");
			writable->close();
		}
		const auto reopened = WritableStore::open(image.path);
		if (kind != StoreFormat::Raw)
		{
			require(reopened->length() == 20 * MiB && read(*reopened, 18 * MiB, 4) == Bytes({'b', 'a', 'n', 'd'}) &&
				read(*reopened, 18 * MiB + 4, 512) == Bytes(512), "grown sparse store failed to reopen");
			if (kind == StoreFormat::SparseImage)
			{
				FileReader encoded(image.path);
				const auto header = read(encoded, 0, 4096);
				require(!memcmp(header.data(), "sprs", 4) && HFSWrite::get32(header, 8) == MiB / 512 &&
					HFSWrite::get32(header, 16) == 20 * MiB / 512, "sparse image header differs from the format notes");
				bool found = false;
				for (size_t i = 64; i < header.size(); i += 4)
				{
					if (HFSWrite::get32(header, i) == 19)
					{
						const uint64_t at = 4096 + (i - 64) / 4 * MiB;
						require(read(encoded, at, 4) == Bytes({'b', 'a', 'n', 'd'}), "sparse band table points to the wrong slot");
						found = true;
					}
				}
				require(found, "allocated band is missing from sparse image header");
			}
			else
			{
				FileReader band(image.path + "/bands/12");
				require(band.length() == 4 && read(band, 0, 4) == Bytes({'b', 'a', 'n', 'd'}), "invalid bundle band file");
				FileReader info(image.path + "/Info.plist"), backup(image.path + "/Info.bckup");
				require(info.length() == backup.length() && read(info, 0, info.length()) == read(backup, 0, backup.length()),
					"sparse bundle property list copies differ");
			}
		}
		image.checkDisk(reopened.get());
	}
	Fixture image(MiB, StoreFormat::Raw, PartitionMap::None, false, 512);
	image.volume->create("/small", 0644);
	image.closeWriter();
	image.checkDisk();
}

void largeGeometry()
{
	Fixture image(2048 * GiB);
	image.volume->create("/small", 0644);
	image.closeWriter();
	image.checkDisk();
}

std::string utf8Letter(unsigned cp)
{
	char data[4];
	int32_t count = 0;
	U8_APPEND_UNSAFE(data, count, cp);
	return std::string(data, count);
}

void reproducer(unsigned megabytes, unsigned files, unsigned end)
{
	for (bool binary : {false, true})
	{
		Fixture image(megabytes * MiB, StoreFormat::Raw, PartitionMap::None, binary);
		auto& v = *image.volume;
		v.mkdir("/Folder", 0755, 501, 20);
		v.create("/Folder/data.bin", 0644, 501, 20);
		const Bytes payload(300000, 42);
		v.write("/Folder/data.bin", payload.data(), payload.size(), 0);
		v.symlink("Folder/data.bin", "/link", 501, 20);
		v.link("/Folder/data.bin", "/hard");
		v.setXattr("/Folder/data.bin", "org.example.small", Bytes(20, 7));
		v.setXattr("/Folder/data.bin", "org.example.large", Bytes(100000, 9));
		v.create("/Folder/Fa\xc3\xa7" "ade", 0644, 501, 20);
		for (unsigned i = 0; i < files; ++i)
		{
			const std::string name = "/Folder/file " + std::to_string(i);
			v.create(name, 0644, 501, 20);
			v.write(name, name.data(), name.size(), 0);
		}
		v.mkdir("/Letters", 0755, 501, 20);
		for (unsigned cp = 0xa1; cp < end; ++cp)
		{
			try { v.create("/Letters/a" + utf8Letter(cp), 0644, 501, 20); }
			catch (const StorageError& failure)
			{
				if (failure.code().value() != EEXIST)
					throw;
			}
		}
		image.closeWriter();
		image.checkDisk();
	}
	std::cout << "reproducer " << megabytes << " MiB, " << files << " small files, letters below U+"
		<< std::hex << end << std::dec << " passed on HFS+ and HFSX\n";
}

void letters()
{
	Fixture image(96 * MiB);
	auto& v = *image.volume;
	v.mkdir("/Letters", 0755);
	v.mkdir("/Pairs", 0755);
	unsigned single = 0, pairs = 0, equivalent = 0;
	for (unsigned cp = 1; cp < 0x10000; ++cp)
	{
		if (!u_isalpha(cp))
			continue;
		const std::string letter = utf8Letter(cp);
		const std::string id = std::to_string(cp);
		v.create("/Letters/a" + letter + "-" + id, 0644);
		++single;
		const UChar32 lower = u_tolower(cp);
		if (lower != static_cast<UChar32>(cp) && lower <= 0xffff)
		{
			const std::string context = "/Pairs/" + id + "-";
			v.create(context + letter, 0644);
			try { v.create(context + utf8Letter(lower), 0644); }
			catch (const StorageError& failure)
			{
				if (failure.code().value() != EEXIST)
					throw;
				++equivalent;
			}
			++pairs;
		}
	}
	image.closeWriter();
	image.checkDisk();
	std::cout << single << " assigned BMP letters, " << pairs << " one-letter pairs, "
		<< equivalent << " equivalent by HFS+ folding\n";
}

void names()
{
	// The mapping which fsck.hfsplus uses to compare names, found by its verdict on volumes with every code point
	// placed between the names it is equal to, and all the others in a row. U+0000 comes last.
	uint32_t crc = crc32(0, nullptr, 0);
	for (uint32_t c = 0; c < 0x10000; ++c)
	{
		const uint16_t folded = foldHFSPlus(c);
		const uint8_t bytes[] = {uint8_t(folded >> 8), uint8_t(folded)};
		crc = crc32(crc, bytes, sizeof(bytes));
	}
	require(crc == 0x46291121, "the case folding of HFS+ names changed");

	Fixture image(128 * MiB);
	auto& v = *image.volume;
	std::map<HFSWriteVolume::CNID, std::pair<HFSWriteVolume::CNID, std::string>> files;
	unsigned equivalent = 0;
	const auto add = [&](HFSWriteVolume::CNID folder, const std::string& name) {
		try { files[v.create(HFSWriteVolume::Reference::child(folder, name), 0644, 0, 0).status.st_ino] = {folder, name}; }
		catch (const StorageError& failure)
		{
			if (failure.code().value() != EEXIST)
				throw;
			++equivalent;
		}
	};
	const auto letters = v.mkdir(HFSWriteVolume::Reference::path("/One"), 0755, 0, 0).status.st_ino;
	const auto strings = v.mkdir(HFSWriteVolume::Reference::path("/Many"), 0755, 0, 0).status.st_ino;
	std::vector<unsigned> disputed;
	for (unsigned c = 1; c < 0x10000; ++c)
	{
		// All of the letters with case are in what is left. An ideograph or a syllable is like the next one.
		if (U_IS_SURROGATE(c) || c == '/' || c == '.' || (c >= 0x3100 && c < 0xf900 && c % 64))
			continue;
		add(letters, utf8Letter(c));
		if (c > 0x7f && (u_tolower(c) != UChar32(c) || u_toupper(c) != UChar32(c) || !foldHFSPlus(c)))
			disputed.push_back(c);
	}
	std::mt19937 random(168);
	for (unsigned i = 0; i < 15000; ++i)
	{
		// A few characters, so that many names share a beginning.
		std::string name;
		const unsigned base = random() % disputed.size();
		for (unsigned length = 1 + random() % 4; length; --length)
			name += utf8Letter(random() % 4 ? disputed[(base + random() % 6) % disputed.size()] : 'a' + random() % 3);
		if (random() % 8 == 0)
			name += utf8Letter(0x10400 + random() % 80);
		add(strings, name);
	}
	for (const auto& file : files)
	{
		require(v.stat(HFSWriteVolume::Reference::child(file.second.first, file.second.second)).status.st_ino == file.first,
			"a name does not lead to its file");
	}
	image.closeWriter();
	image.checkDisk();
	std::cout << files.size() << " names, " << equivalent << " equal to another one\n";
}

void largeAttributes()
{
	// The list has what a program can read through Linux: attributes up to 64 KiB. It needs none of their data.
	Fixture image(16 * MiB);
	auto& v = *image.volume;
	v.create("/file", 0644);
	v.setXattr("/file", "org.example.small", Bytes(3, 1));
	v.setXattr("/file", "org.example.64k", Bytes(65536, 2));
	v.setXattr("/file", "org.example.larger", Bytes(65537, 3));
	v.setXattr("/file", "org.example.other", Bytes(65535, 4));
	image.closeWriter();
	const auto check = [&] {
		const auto disk = image.reader();
		const auto names = disk.volume->listXattr("/file");
		require(std::set<std::string>(names.begin(), names.end()) ==
			std::set<std::string>{"org.example.small", "org.example.64k", "org.example.other"},
			"wrong list of extended attributes");
		require(disk.volume->getXattr("/file", "org.example.small") == Bytes(3, 1), "small attribute differs");
	};
	check();

	// macOS allows more than the writer. The record says 5 MiB here, and its extents do not fit that.
	const int fd = open(image.path.c_str(), O_RDWR | O_CLOEXEC);
	require(fd >= 0, "cannot open the test image");
	Bytes bytes(16 * MiB);
	require(pread(fd, bytes.data(), bytes.size(), 0) == ssize_t(bytes.size()), "cannot read the test image");
	for (uint32_t size : {65535U, 65537U})
	{
		Bytes field(8);
		HFSWrite::put32(field, 4, size);
		field.insert(field.begin(), {0, 0, 0, 0x20, 0, 0, 0, 0});
		const auto at = std::search(bytes.begin(), bytes.end(), field.begin(), field.end());
		require(at != bytes.end(), "no record of the attribute fork");
		const uint8_t large[] = {0, 0x50, 0, 0};
		require(pwrite(fd, large, sizeof(large), at - bytes.begin() + 12) == sizeof(large), "cannot change the record");
	}
	close(fd);
	const auto disk = image.reader();
	require(disk.volume->listXattr("/file").size() == 2, "a large attribute hides the others");
	require(disk.volume->getXattr("/file", "org.example.small") == Bytes(3, 1), "small attribute differs");
	try { disk.volume->getXattr("/file", "org.example.larger"); }
	catch (const std::exception&) { return; }
	throw std::runtime_error("read an attribute without all of its extents");
}

void ownerModes()
{
	// As on other file systems, a new owner takes the set-ID bits of a file, but not a folder's.
	Fixture image(16 * MiB);
	auto& v = *image.volume;
	v.create("/file", 06755);
	v.mkdir("/folder", 02755);
	v.chown("/file", 501, 20);
	v.chown("/folder", 501, 20);
	require((v.stat("/file").status.st_mode & 07777) == 0755, "a new owner got a set-ID file");
	require((v.stat("/folder").status.st_mode & 07777) == 02755, "a folder lost its set-group-ID bit");
	image.closeWriter();
	image.checkDisk();
}

void mapNodes()
{
	using namespace HFSWrite;
	Tree tree(512, 10, 512, false, KeyCompareType{}, [](const Bytes& a, const Bytes& b) {
		const uint32_t x = get32(a, 4), y = get32(b, 4);
		return x == y ? 0 : x < y ? -1 : 1;
	});
	const auto key = [](uint32_t id) {
		Bytes k(12);
		put16(k, 0, 10);
		put32(k, 4, id);
		return k;
	};
	for (uint32_t i = 1; i <= 18000; ++i)
		tree.insert({key(i), Bytes(64)});
	require(tree.length() > 2048 * 512, "test failed to allocate a map node");
	Bytes image(tree.length());
	tree.save([&](const void* p, int32_t n, uint64_t at) { memcpy(image.data() + at, p, n); });
	require(get32(image, 0) != 0, "header has no map node link");
	tree.load(image.size(), [&](void* p, int32_t n, uint64_t at) { memcpy(p, image.data() + at, n); });
	for (uint32_t i = 1; i <= 17000; ++i)
		tree.erase(key(i));
	for (auto phase : {Tree::WritePhase::NewNodes, Tree::WritePhase::ChangedNodes,
		Tree::WritePhase::Header, Tree::WritePhase::EraseNodes})
		tree.saveChanges(phase, [&](const void* p, int32_t n, uint64_t at) { memcpy(image.data() + at, p, n); });
	tree.published();
	for (uint32_t i = 1; i <= 17000; ++i)
		tree.insert({key(i), Bytes(64, 1)});
	require(tree.length() == image.size(), "B-tree did not reuse emptied nodes");
}

void operations()
{
	Fixture image(12 * MiB, StoreFormat::Raw, PartitionMap::None, false);
	auto& v = *image.volume;
	v.mkdir("/from", 0755);
	v.mkdir("/to", 0755);
	v.mkdir("/from/sub", 0700);
	v.create("/from/AbC", 0640, 35, 44);
	expect(EEXIST, [&] { v.create("/from/abc", 0644); });
	v.rename("/from/AbC", "/from/ABC");
	require(v.listDirectory("/from").count("ABC"), "case-only rename did not change spelling");
	expect(ENOTEMPTY, [&] { v.rmdir("/from"); });
	expect(EINVAL, [&] { v.rename("/from", "/from/sub/again"); });
	expect(EINVAL, [&] { v.rmdir("/from/."); });
	expect(ENOTDIR, [&] { v.create("/from/ABC/no", 0600); });
	v.create("/to/replace", 0600);
	v.rename("/from/ABC", "/to/replace");
	v.chown("/to/replace", 20, 30);
	v.chmod("/to/replace", 0605);
	v.write("/to/replace", "text", 4, 9000);
	Bytes sparse(9004);
	require(v.read("/to/replace", sparse.data(), sparse.size(), 0) == int32_t(sparse.size()) &&
		std::count(sparse.begin(), sparse.end(), 0) == 9000 && !memcmp(sparse.data() + 9000, "text", 4), "wrong hole bytes");
	v.truncate("/to/replace", 9002);
	v.truncate("/to/replace", 9010);
	v.write("/to/replace", "rsrc", 4, 0, true);
	Bytes finder(32);
	std::fill(finder.begin(), finder.begin() + 16, 1);
	v.setXattr("/to/replace", "com.apple.FinderInfo", finder);
	v.setXattr("/to/replace", "attr", Bytes({1, 2, 3}), HFSWriteVolume::XattrMode::Create);
	expect(EEXIST, [&] { v.setXattr("/to/replace", "attr", {}, HFSWriteVolume::XattrMode::Create); });
	v.removeXattr("/to/replace", "attr");
	expect(ENODATA, [&] { v.getXattr("/to/replace", "attr"); });
	const Bytes big(128 * 1024, 57);
	v.setXattr("/to/replace", "large", big);
	v.setXattr("/to/replace", "empty", {});
	v.link("/to/replace", "/from/link");
	v.link("/from/link", "/from/link2");
	v.unlink("/to/replace");
	require(v.stat("/from/link").status.st_nlink == 2 && v.getXattr("/from/link2", "large") == big,
		"hard link did not preserve file identity or attributes");
	v.utimes("/from/link", {100000, 200000, 300000});
	v.chflags("/from/link", 0x00020002);
	expect(EPERM, [&] { v.truncate("/from/link", 7); });
	expect(EINVAL, [&] { v.chflags("/from/link", 0x8000); });
	v.chflags("/from/link", 0x800000);
	v.symlink("../from/link", "/to/symlink");
	require(v.readlink("/to/symlink") == "../from/link", "wrong symlink contents");
	v.create("/from/a:b", 0600);
	v.create("/from/" + std::string(255, 'x'), 0600);
	expect(ENAMETOOLONG, [&] { v.create("/from/" + std::string(256, 'x'), 0600); });
	v.create("/from/d\xc3\xa9", 0600);

	// Interleave both fork types to make the extent record keys distinguishable.
	v.create("/a", 0600);
	v.create("/b", 0600);
	Bytes chunk(4096, 81);
	for (uint32_t i = 0; i < 80; ++i)
		for (bool resource : {false, true})
			for (const char* path : {"/a", "/b"})
				v.write(path, chunk.data(), chunk.size(), i * chunk.size(), resource);
	v.truncate("/b", 63 * chunk.size());
	const auto st = v.stat("/from/link");
	require(st.creationTime == 300000 && st.status.st_atime == 100000 && st.status.st_mtime == 200000 &&
		st.status.st_uid == 20 && st.status.st_gid == 30 && (st.status.st_mode & 0777) == 0605 &&
		st.bsdFlags == 0x800000, "file metadata mismatch");
	v.flush();
	require(!(HFSWrite::get32(read(*image.store, 1024, 512), 4) & 0x100), "flush cleared the in-use state");
	v.close();
	image.volume.reset();
	image.store.reset();
	auto reader = image.reader().openVolume();
	require(reader->getXattr("/from/link2", "large") == big && reader->getXattr("/from/link2", "empty").empty() &&
		reader->getXattr("/from/link", "com.apple.ResourceFork") == Bytes({'r', 's', 'r', 'c'}) &&
		reader->getXattr("/from/link", "com.apple.FinderInfo") == finder, "read-only attribute mismatch");
	require(read(*reader->openFile("/a"), 79 * 4096, 4096) == chunk &&
		read(*reader->openFile("/b#..namedfork#rsrc"), 79 * 4096, 4096) == chunk, "overflow fork data mismatch");
	require(read(*reader->openFile("/from/link"), 9000, 10) == Bytes({'t', 'e', 0, 0, 0, 0, 0, 0, 0, 0}),
		"truncate did not restore zeros");
	require(reader->listDirectory("/from").count("a:b") && reader->listDirectory("/from").count("de\xcc\x81"),
		"read-only filename mapping mismatch");
	image.volume = HFSWriteVolume::open(image.path);
	image.closeWriter();
	image.checkDisk();
}

void refusal()
{
	Fixture image(4 * MiB);
	image.volume->create("/survivor", 0600);
	image.volume->write("/survivor", "existing", 8, 0);
	image.closeWriter();
	const pid_t child = fork();
	require(child >= 0, "could not start independent writer");
	if (!child)
	{
		try
		{
			auto opened = HFSWriteVolume::open(image.path);
			opened->create("/interrupted", 0600);
			_exit(0);
		}
		catch (...)
		{
			_exit(1);
		}
	}
	int status;
	require(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
		"interrupted writer failed");
	expect(EROFS, [&] { HFSWriteVolume::open(image.path); });
	{
		auto readable = image.reader().openVolume();
		require(read(*readable->openFile("/survivor"), 0, 8) == Bytes({'e', 'x', 'i', 's', 't', 'i', 'n', 'g'}),
			"interrupted create changed existing data");
		require(!readable->listDirectory("/").count("interrupted"), "unpublished file appeared in catalog");
	}
	auto store = WritableStore::open(image.path);
	const Bytes dirty = read(*store, 1024, 512);
	Bytes alternate = dirty;
	const uint32_t flags = HFSWrite::get32(dirty, 4) | 0x100;
	auto headers = [&](const Bytes& bytes) {
		store->write(bytes.data(), bytes.size(), 1024);
		store->write(bytes.data(), bytes.size(), image.range.length - 1024);
	};
	for (uint32_t flag : {0x80, 0x8000, 0x800, 0x2000})
	{
		HFSWrite::put32(alternate, 4, flags | flag);
		headers(alternate);
		expect(EROFS, [&] { HFSWriteVolume::open(store, image.range); });
	}
	HFSWrite::put32(alternate, 4, flags);
	HFSWrite::put32(alternate, 8, 0x666f726e);
	headers(alternate);
	expect(EROFS, [&] { HFSWriteVolume::open(store, image.range); });
	require(read(*store, 1024, 512) == alternate, "refusing a foreign volume changed it");
	HFSWrite::put32(alternate, 8, HFSWriteVolume::WriterVersion);
	headers(alternate);
	{
		auto own = HFSWriteVolume::open(store, image.range);
		own->chmod("/survivor", 0700);
		own->close();
	}
	Bytes clean = read(*store, 1024, 512);
	HFSWrite::put32(alternate = clean, 48, 0);
	headers(alternate);
	expect(EROFS, [&] { HFSWriteVolume::open(store, image.range); });
	headers(clean);
	store->flush();
	image.checkDisk(store.get());
}

struct Model
{
	bool dir;
	mode_t mode;
	uid_t uid = 0;
	gid_t gid = 0;
	Bytes data;
	std::map<std::string, Bytes> attrs;
	time_t creation = -1;
	Model(bool dir, mode_t mode) : dir(dir), mode(mode) {}
};

void modelCheck(ReadOnlyVolume& disk, const std::map<std::string, Model>& model)
{
	std::map<std::string, std::set<std::string>> names;
	for (const auto& pair : model)
	{
		const auto& path = pair.first;
		const auto& expected = pair.second;
		const auto info = disk.stat(path);
		require(bool(S_ISDIR(info.st_mode)) == expected.dir && (info.st_mode & 0777) == expected.mode &&
			info.st_uid == expected.uid && info.st_gid == expected.gid, "mode or ownership differs: " + path);
		if (expected.dir)
			names[path];
		if (path != "/")
		{
			const auto slash = path.rfind('/');
			names[slash ? path.substr(0, slash) : "/"].insert(path.substr(slash + 1));
		}
		if (!expected.dir)
		{
			auto file = disk.openFile(path);
			require(file->length() == expected.data.size() &&
				(expected.data.empty() || read(*file, 0, expected.data.size()) == expected.data), "data differs: " + path);
		}
		const auto attributes = disk.listXattr(path);
		require(attributes.size() == size_t(std::count_if(expected.attrs.begin(), expected.attrs.end(),
			[](const std::pair<const std::string, Bytes>& attr) { return attr.second.size() <= 65536; })),
			"attribute count differs: " + path);
		for (const auto& attr : expected.attrs)
			require(disk.getXattr(path, attr.first) == attr.second, "attribute value differs: " + path);
	}
	for (const auto& dir : names)
	{
		const auto children = disk.listDirectory(dir.first);
		require(children.size() == dir.second.size(), "directory count differs: " + dir.first);
		for (const auto& name : dir.second)
			require(children.count(name), "directory entry missing: " + dir.first + "/" + name);
	}
	uint32_t files = 0, dirs = 0;
	require(disk.itemCounts(files, dirs) && dirs == names.size() - 1 &&
		files == model.size() - names.size(), "volume counts differ from the model");
}

class FaultStore : public WritableStore
{
public:
	explicit FaultStore(Bytes bytes) : bytes(std::move(bytes)) {}
	int32_t read(void* data, int32_t size, uint64_t offset) override
	{
		if (size <= 0 || offset >= bytes.size())
			return 0;
		const int32_t n = std::min<uint64_t>(size, bytes.size() - offset);
		memcpy(data, bytes.data() + offset, n);
		return n;
	}
	void write(const void* data, int32_t size, uint64_t offset) override
	{
		require(size >= 0 && offset <= bytes.size() && uint64_t(size) <= bytes.size() - offset, "fault store write out of range");
		if (writes == stop)
			throw StorageError(EIO, "injected write failure");
		++writes;
		memcpy(bytes.data() + offset, data, size);
	}
	void grow(uint64_t size) override
	{
		require(size <= 16 * MiB, "fault store size limit");
		bytes.resize(size);
	}
	uint64_t length() override { return bytes.size(); }
	void flush() override {}
	size_t writes = 0, stop = SIZE_MAX;
	Bytes bytes;
};


void randomSeed(uint32_t seed, std::size_t operations)
{
	// Exercise repeated publication and reload in memory, then extract the final
	// bytes to a sparse file for the existing reader and the black-box checker.
	Scratch scratch;
	auto store = std::make_shared<FaultStore>(Bytes((2 + seed % 4) * MiB));
	const VolumeRange range{0, store->length()};
	HFSWriteVolume::Format format;
	format.caseSensitive = seed & 1;
	HFSWriteVolume::format(store, range, format);
	auto writer = HFSWriteVolume::open(store, range);
	std::map<std::string, Model> model;
	model.emplace("/", Model(true, 0755));
	std::mt19937 random(seed);
	unsigned noSpace = 1;
	writer->create("/space", 0600);
	expect(ENOSPC, [&] { writer->truncate("/space", range.length - 4096); });
	require(!writer->stat("/space").status.st_size, "ENOSPC changed the file");
	writer->unlink("/space");
	writer->mkdir("/many", 0755);
	model.emplace("/many", Model(true, 0755));
	const auto directory = [&] { return "/d" + std::to_string(random() % 3); };
	const auto file = [&] { return directory() + "/f" + std::to_string(random() % 28); };
	for (size_t step = 0; step < operations; ++step)
	{
		auto& volume = *writer;
		const unsigned op = random() % 11;
		const auto path = op < 2 ? directory() : file();
		const auto found = model.find(path);
		const bool exists = found != model.end();
		const uint32_t amount = random() % (150 * 1024);
		const auto attr = "attr." + std::to_string(random() % 4);
		const size_t slash = path.rfind('/');
		const std::string parent = slash ? path.substr(0, slash) : "/";
		try
		{
			switch (op)
			{
				case 0:
					if (!exists)
					{
						volume.mkdir(path, 0750);
						model.emplace(path, Model(true, 0750));
					}
					break;
				case 1:
					if (exists)
					{
						auto next = std::next(found);
						if (next != model.end() && next->first.compare(0, path.size() + 1, path + "/") == 0)
							expect(ENOTEMPTY, [&] { volume.rmdir(path); });
						else
						{
							volume.rmdir(path);
							model.erase(found);
						}
					}
					break;
				case 2:
					if (!model.count(parent))
						break;
					if (exists)
						expect(EEXIST, [&] { volume.create(path, 0640); });
					else
					{
						volume.create(path, 0640);
						model.emplace(path, Model(false, 0640));
					}
					break;
				case 3:
					if (exists)
					{
						volume.unlink(path);
						model.erase(found);
					}
					break;
				case 4:
					if (exists)
					{
						const std::string target = file();
						if (model.count(target.substr(0, target.rfind('/'))) && target != path)
						{
							volume.rename(path, target);
							model.erase(target);
							model.emplace(target, std::move(found->second));
							model.erase(found);
						}
					}
					break;
				case 5:
					if (exists)
					{
						const size_t start = (random() & 1) ? amount : 0;
						Bytes bytes(1 + random() % 4600, random() % 256);
						volume.write(path, bytes.data(), bytes.size(), start);
						auto& data = found->second.data;
						if (data.size() < start + bytes.size())
							data.resize(start + bytes.size());
						std::copy(bytes.begin(), bytes.end(), data.begin() + start);
					}
					break;
				case 6:
					if (exists)
					{
						volume.truncate(path, amount);
						found->second.data.resize(amount);
					}
					break;
				case 7:
					if (exists)
					{
						const uint32_t size = random() % 21 == 0 ? 128 * 1024 : random() % 8192;
						Bytes value(size, random() % 256);
						volume.setXattr(path, attr, value);
						found->second.attrs[attr] = std::move(value);
					}
					break;
				case 8:
					if (exists)
					{
						if (!found->second.attrs.count(attr))
							expect(ENODATA, [&] { volume.removeXattr(path, attr); });
						else
						{
							volume.removeXattr(path, attr);
							found->second.attrs.erase(attr);
						}
					}
					break;
				case 9:
					if (exists)
					{
						const mode_t mode = random() % 01000;
						const uid_t uid = random() % 1000;
						const gid_t gid = random() % 1000;
						volume.chmod(path, mode);
						found->second.mode = mode;
						volume.chown(path, uid, gid);
						found->second.uid = uid;
						found->second.gid = gid;
					}
					break;
				case 10:
					if (exists)
					{
						volume.utimes(path, {1, 2, amount});
						found->second.creation = amount;
					}
					break;
			}
		}
		catch (const StorageError& failure)
		{
			if (failure.code().value() != ENOSPC)
				throw;
			++noSpace;
		}
		if (step % 500 == 166)
		{
			for (unsigned i = 0; i < 45; ++i)
			{
				const auto name = "/many/p" + std::to_string(step) + "-" + std::to_string(i);
				if (volume.statfs().f_bavail < 12)
					break;
				try
				{
					volume.create(name, 0600);
					auto entry = model.emplace(name, Model(false, 0600)).first;
					const uint8_t value = i;
					volume.write(name, &value, 1, 0);
					entry->second.data.push_back(value);
				}
				catch (const StorageError& failure)
				{
					if (failure.code().value() != ENOSPC)
						throw;
					++noSpace;
					break;
				}
			}
			auto first = model.lower_bound("/many/");
			while (first != model.end() && first->first.compare(0, 6, "/many/") == 0)
			{
				if (first->first.find("/many/p" + std::to_string(step) + "-") == 0)
				{
					++first;
					continue;
				}
				volume.unlink(first->first);
				first = model.erase(first);
			}
		}
		if (random() % 997 == 0)
			volume.flush();
		if (random() % 1709 == 0)
		{
			volume.close();
			writer = HFSWriteVolume::open(store, range);
		}
	}
	for (const auto& entry : model)
		if (entry.second.creation != -1)
			require(writer->stat(entry.first).creationTime == entry.second.creation, "creation date differs from model");
	writer->close();
	const std::string diskPath = scratch.file("model.img");
	extract(*store, range, diskPath, "");
	DiskImage image;
	openDiskImage(diskPath.c_str(), image);
	modelCheck(*image.openVolume(), model);
	FileReader disk(diskPath);
	checkHFSImage(disk, 0, range.length);
	fsck(diskPath);
	std::cout << "seed " << seed << ", " << operations << " operations, " << noSpace << " ENOSPC\n";
}

// Keeps the writes since the last flush apart, so that a test can look at the image as a power failure leaves it:
// with any of them missing, or only some of their sectors there.
class CrashStore : public FaultStore
{
public:
	explicit CrashStore(Bytes image) : FaultStore(std::move(image)), durable(bytes) {}
	void write(const void* data, int32_t size, uint64_t offset) override
	{
		FaultStore::write(data, size, offset);
		for (int32_t at = 0; at < size;)
		{
			const int32_t n = std::min<int32_t>(size - at, 512 - (offset + at) % 512);
			const auto* first = static_cast<const uint8_t*>(data) + at;
			pending.push_back({offset + at, Bytes(first, first + n)});
			at += n;
		}
		if (observe)
			observe();
	}
	void flush() override
	{
		for (const auto& sector : pending)
			std::copy(sector.second.begin(), sector.second.end(), durable.begin() + sector.first);
		pending.clear();
		if (observe)
			observe();
	}
	Bytes crash(std::mt19937& random) const
	{
		Bytes image = durable;
		const unsigned chance = random() % 5;
		for (const auto& sector : pending)
			if (random() % 4 < chance)
				std::copy(sector.second.begin(), sector.second.end(), image.begin() + sector.first);
		return image;
	}
	std::function<void()> observe;
	Bytes durable;
	std::vector<std::pair<uint64_t, Bytes>> pending;
};

// Random operations on a few names which are equal to each other in several ways, with hard links and open files,
// compared with a model. At random points the image is also looked at as after a power failure.
void linksSeed(uint32_t seed, size_t operations)
{
	using Ref = HFSWriteVolume::Reference;
	using Id = HFSWriteVolume::CNID;
	struct Node
	{
		bool dir = false;
		unsigned links = 1, opened = 0;
		Bytes data;
		std::map<std::string, Bytes> attrs;
	};
	struct Tree
	{
		std::map<Id, Node> nodes;
		std::map<Id, std::map<unsigned, std::pair<std::string, Id>>> folders;
	};
	const bool binary = seed & 1;
	// Name and class, without and with case. The same number means the same name.
	struct Choice { std::string name; unsigned folded, exact; };
	const std::string longName(254, 'n');
	const std::vector<Choice> choices = {
		{"a", 0, 0}, {"A", 0, 1}, {"b", 1, 2}, {"caf\xc3\xa9", 2, 3}, {"cafe\xcc\x81", 2, 3}, {"CAF\xc3\x89", 2, 4},
		{"\xd3\x94z", 3, 5}, {"\xd3\x95" "a", 4, 6}, {"\xd3\x94" "a", 5, 7}, {"x\xe2\x80\x8dy", 6, 8}, {"xY", 6, 9},
		{longName + "o", 7, 10}, {longName + "O", 7, 11}, {longName + "p", 8, 12}, {"p:q", 9, 13},
		{"\xf0\x9f\x8d\x8e", 10, 14}, {"\xef\xbf\xbd", 11, 15}, {"c", 12, 16}, {"d", 13, 17}, {"E", 14, 18}, {"e", 14, 19}};
	std::mt19937 random(seed);
	const uint32_t block = 512U << (seed % 4);
	auto store = std::make_shared<CrashStore>(Bytes((2 + seed % 3) * MiB));
	const VolumeRange range{0, store->length()};
	HFSWriteVolume::Format format;
	format.caseSensitive = binary;
	format.blockSize = block;
	HFSWriteVolume::format(store, range, format);
	auto volume = HFSWriteVolume::open(store, range);
	Tree now, flushed;
	std::set<Id> changed; // since the last completed flush
	now.nodes[HFSWriteVolume::Root].dir = true;
	now.folders[HFSWriteVolume::Root];
	flushed = now;
	// An operation on a nearly full volume flushes what is there by itself: then "flushed" is out of date.
	bool closing = false, publishing = false, touched = false, full = false;
	size_t crashes = 0, refusals = 0, reopened = 0, noSpace = 0;

	const auto compare = [&](HFSWriteVolume& v, const Tree& tree) {
		for (const auto& folder : tree.folders)
		{
			const auto list = v.listDirectory(Ref::inode(folder.first));
			require(list.size() == folder.second.size(), "folder count differs");
			for (const auto& child : folder.second)
			{
				const auto entry = v.stat(Ref::child(folder.first, child.second.first));
				require(entry.status.st_ino == child.second.second, "name leads to another file");
			}
		}
		for (const auto& node : tree.nodes)
		{
			const auto entry = v.stat(Ref::inode(node.first));
			if (node.second.dir)
				continue;
			require(entry.status.st_nlink == node.second.links, "link count differs");
			Bytes data(node.second.data.size() + 1);
			require(v.read(Ref::inode(node.first), data.data(), data.size(), 0) == int32_t(node.second.data.size()), "length differs");
			data.pop_back();
			require(data == node.second.data, "data differs");
			require(v.listXattr(Ref::inode(node.first)).size() == node.second.attrs.size(), "attribute count differs");
			for (const auto& attr : node.second.attrs)
				require(v.getXattr(Ref::inode(node.first), attr.first) == attr.second, "attribute differs");
		}
	};
	const auto crash = [&] {
		++crashes;
		auto after = std::make_shared<CrashStore>(store->crash(random));
		std::unique_ptr<HFSWriteVolume> v;
		try { v = HFSWriteVolume::open(after, range); }
		catch (const StorageError& failure)
		{
			require(failure.code().value() == EROFS, "wrong error after a power failure");
			++refusals;
		}
		if (v)
		{
			// Before the first change, or with all of close() done.
			require(closing || !touched, "a volume in use was accepted after a power failure");
			compare(*v, closing ? now : flushed);
			v->close();
			++reopened;
		}
		if (publishing || full)
			return;
		// Nothing but the data of files is written between two flushes: what was flushed is there.
		HFSHighLevelVolume reader(std::make_shared<HFSVolume>(after));
		std::function<void(Id, const std::string&)> walk = [&](Id folder, const std::string& path) {
			const auto list = reader.listDirectory(path.empty() ? "/" : path);
			require(list.size() == flushed.folders.at(folder).size(), "a flushed folder differs after a power failure");
			for (const auto& child : flushed.folders.at(folder))
			{
				const auto name = path + "/" + child.second.first;
				const auto& node = flushed.nodes.at(child.second.second);
				if (node.dir)
					walk(child.second.second, name);
				else if (!changed.count(child.second.second))
				{
					auto file = reader.openFile(name);
					require(file->length() == node.data.size() &&
						(node.data.empty() || read(*file, 0, node.data.size()) == node.data), "flushed data differs after a power failure");
				}
			}
		};
		walk(HFSWriteVolume::Root, "");
	};
	store->observe = [&] {
		if (random() % (publishing ? 40 : 150) == 0)
			crash();
	};

	const auto pick = [&](bool dir) {
		std::vector<Id> ids;
		for (const auto& node : now.nodes)
			if (node.second.dir == dir && (!dir || now.folders.count(node.first)))
				ids.push_back(node.first);
		return ids.empty() ? 0 : ids[random() % ids.size()];
	};
	const auto drop = [&](Id id) {
		auto& node = now.nodes.at(id);
		changed.insert(id);
		if (node.dir)
		{
			now.folders.erase(id);
			now.nodes.erase(id);
		}
		else if (!--node.links && !node.opened)
			now.nodes.erase(id);
	};
	const auto parentOf = [&](Id id) -> Id {
		for (const auto& folder : now.folders)
			for (const auto& child : folder.second)
				if (child.second.second == id)
					return folder.first;
		return 0;
	};
	for (size_t step = 0; step < operations; ++step)
	{
		const auto space = volume->statfs();
		full = full || space.f_bavail * space.f_bsize < 512 * 1024;
		const Id folder = pick(true), target = pick(true), file = pick(false);
		const auto& from = choices[random() % choices.size()];
		const auto& to = choices[random() % choices.size()];
		const unsigned fromClass = binary ? from.exact : from.folded, toClass = binary ? to.exact : to.folded;
		auto& children = now.folders.at(folder);
		auto& others = now.folders.at(target);
		const auto source = children.find(fromClass);
		const auto existing = others.find(toClass);
		const auto ref = Ref::child(folder, from.name), destination = Ref::child(target, to.name);
		const auto attr = "org.example." + std::to_string(random() % 3);
		try
		{
			switch (random() % 14)
			{
				case 0: case 1:
					if (source != children.end())
						expect(EEXIST, [&] { volume->create(ref, 0644, 1, 2); });
					else
					{
						const Id id = volume->create(ref, 0644, 1, 2).status.st_ino;
						now.nodes[id];
						children[fromClass] = {from.name, id};
						changed.insert(id);
					}
					break;
				case 2:
					if (source == children.end() && now.folders.size() < 9)
					{
						const Id id = volume->mkdir(ref, 0755, 1, 2).status.st_ino;
						now.nodes[id].dir = true;
						now.folders[id];
						children[fromClass] = {from.name, id};
					}
					break;
				case 3: case 4:
					if (source == children.end())
						expect(ENOENT, [&] { volume->unlink(ref); });
					else if (now.nodes.at(source->second.second).dir)
						expect(EISDIR, [&] { volume->unlink(ref); });
					else
					{
						volume->unlink(ref);
						const Id id = source->second.second;
						children.erase(source);
						drop(id);
					}
					break;
				case 5:
					if (source != children.end() && now.nodes.at(source->second.second).dir)
					{
						const Id id = source->second.second;
						if (!now.folders.at(id).empty())
							expect(ENOTEMPTY, [&] { volume->rmdir(ref); });
						else
						{
							volume->rmdir(ref);
							children.erase(source);
							drop(id);
						}
					}
					break;
				case 6: case 7:
				{
					if (source == children.end())
					{
						expect(ENOENT, [&] { volume->rename(ref, destination); });
						break;
					}
					const Id id = source->second.second;
					const bool dir = now.nodes.at(id).dir;
					bool inside = false;
					for (Id at = target; dir && at && !inside; at = parentOf(at))
						inside = at == id;
					if (inside)
						expect(EINVAL, [&] { volume->rename(ref, destination); });
					else if (existing != others.end() && (folder != target || fromClass != toClass))
					{
						const Id old = existing->second.second;
						if (old == id)
							volume->rename(ref, destination); // both names stay
						else if (now.nodes.at(old).dir != dir)
							expect(dir ? ENOTDIR : EISDIR, [&] { volume->rename(ref, destination); });
						else if (dir && !now.folders.at(old).empty())
							expect(ENOTEMPTY, [&] { volume->rename(ref, destination); });
						else
						{
							volume->rename(ref, destination);
							children.erase(source);
							others[toClass] = {to.name, id};
							drop(old);
							changed.insert(id);
						}
					}
					else
					{
						volume->rename(ref, destination);
						children.erase(source);
						others[toClass] = {to.name, id};
						changed.insert(id);
					}
					break;
				}
				case 8:
					if (!file)
						break;
					if (!now.nodes.at(file).links)
						expect(existing == others.end() ? ENOENT : EEXIST, [&] {
							try { volume->link(Ref::inode(file), destination); }
							catch (const StorageError& failure)
							{
								if (failure.code().value() == ENOENT && existing != others.end())
									throw StorageError(EEXIST, failure.what()); // either answer is right
								throw;
							}
						});
					else if (existing != others.end())
						expect(EEXIST, [&] { volume->link(Ref::inode(file), destination); });
					else
					{
						volume->link(Ref::inode(file), destination);
						others[toClass] = {to.name, file};
						++now.nodes.at(file).links;
						changed.insert(file);
					}
					break;
				case 9: case 10:
					if (file)
					{
						auto& data = now.nodes.at(file).data;
						const size_t start = random() % 3 ? random() % (data.size() + 1) : random() % 60000;
						Bytes bytes(1 + random() % 20000);
						for (auto& byte : bytes)
							byte = random();
						changed.insert(file);
						volume->write(Ref::inode(file), bytes.data(), bytes.size(), start);
						data.resize(std::max(data.size(), start + bytes.size()));
						std::copy(bytes.begin(), bytes.end(), data.begin() + start);
					}
					break;
				case 11:
					if (file)
					{
						HFSWriteVolume::Attributes size;
						size.fields = HFSWriteVolume::Attributes::Size;
						size.size = random() % 50000;
						changed.insert(file);
						volume->setattr(Ref::inode(file), size);
						now.nodes.at(file).data.resize(size.size);
					}
					break;
				case 12:
					if (file)
					{
						auto& node = now.nodes.at(file);
						changed.insert(file);
						if (node.attrs.count(attr) && random() % 2)
						{
							volume->removeXattr(Ref::inode(file), attr);
							node.attrs.erase(attr);
						}
						else
						{
							const Bytes value(random() % 4 ? random() % 300 : random() % 20000, uint8_t(random()));
							volume->setXattr(Ref::inode(file), attr, value);
							node.attrs[attr] = value;
						}
					}
					break;
				case 13:
					if (file)
					{
						auto& node = now.nodes.at(file);
						if (node.opened && random() % 2)
						{
							volume->release(file);
							changed.insert(file);
							if (!--node.opened && !node.links)
								now.nodes.erase(file);
						}
						else if (node.links)
						{
							volume->retain(file);
							++node.opened;
						}
					}
					break;
			}
		}
		catch (const StorageError& failure)
		{
			if (failure.code().value() != ENOSPC)
				throw;
			++noSpace;
		}
		touched = true;
		if (random() % 90 == 0)
		{
			publishing = true;
			volume->flush();
			publishing = full = false;
			flushed = now;
			changed.clear();
			compare(*volume, now);
		}
		if (random() % 400 == 0)
		{
			for (auto node = now.nodes.begin(); node != now.nodes.end();)
			{
				for (; node->second.opened; --node->second.opened)
					volume->release(node->first);
				node = node->second.links ? std::next(node) : now.nodes.erase(node);
			}
			publishing = closing = true;
			volume->close();
			publishing = closing = touched = full = false;
			checkHFSImage(*store, 0, range.length);
			volume = HFSWriteVolume::open(store, range);
			compare(*volume, now);
			flushed = now;
			changed.clear();
		}
	}
	for (auto& node : now.nodes)
		for (; node.second.opened; --node.second.opened)
			volume->release(node.first);
	store->observe = nullptr;
	volume->close();
	Scratch scratch;
	const auto path = scratch.file("links.img");
	extract(*store, range, path, "");
	fsck(path);
	std::cout << "links seed " << seed << ", " << operations << " operations, " << noSpace << " ENOSPC, " << crashes
		<< " power failures: " << refusals << " refused, " << reopened << " complete\n";
}

void scale()
{
	Fixture image(128 * MiB, StoreFormat::Raw, PartitionMap::None, true);
	auto& v = *image.volume;
	v.mkdir("/bulk", 0755);
	const auto begin = std::chrono::steady_clock::now();
	std::vector<std::thread> writers;
	std::array<std::exception_ptr, 4> errors{};
	for (unsigned thread = 0; thread < errors.size(); ++thread)
		writers.emplace_back([&, thread] {
			try
			{
				for (int i = thread; i < 20000; i += errors.size())
					v.create("/bulk/file-" + std::to_string(i), 0644);
			}
			catch (...)
			{
				errors[thread] = std::current_exception();
			}
		});
	for (auto& worker : writers)
		worker.join();
	for (const auto& error : errors)
		if (error)
			std::rethrow_exception(error);
	const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
	std::cout << "20,000 creates in " << seconds << " s\n";
	v.create("/One", 0600);
	v.create("/one", 0600);
	std::string path;
	for (unsigned i = 0; i < 200; ++i)
	{
		path += "/dir";
		v.mkdir(path, 0755);
	}
	v.create(path + "/last", 0600);
	image.closeWriter();
	const auto disk = image.reader().openVolume();
	require(disk->listDirectory("/bulk").size() == 20000 && S_ISREG(disk->stat(path + "/last").st_mode) &&
		disk->stat("/One").st_ino != disk->stat("/one").st_ino, "large or deep catalog reopened incorrectly");
	image.checkDisk();
}


class CountStore : public WritableStore
{
public:
	explicit CountStore(std::shared_ptr<WritableStore> backing) : backing(std::move(backing)) {}
	uint64_t length() override { return backing->length(); }
	int32_t read(void* data, int32_t count, uint64_t offset) override
	{
		return backing->read(data, count, offset);
	}
	void grow(uint64_t bytes) override { backing->grow(bytes); }
	void write(const void* data, int32_t count, uint64_t offset) override
	{
		backing->write(data, count, offset);
		written += count;
	}
	void zero(uint64_t offset, uint64_t count) override
	{
		backing->zero(offset, count);
		written += count;
	}
	void flush() override
	{
		const auto start = std::chrono::steady_clock::now();
		backing->flush();
		sync += std::chrono::steady_clock::now() - start;
	}
	uint64_t written = 0;
	std::chrono::duration<double> sync{};
private:
	std::shared_ptr<WritableStore> backing;
};

void throughput(bool frequent)
{
	Scratch scratch;
	const auto path = scratch.file("bench");
	auto backing = WritableStore::create(path, StoreFormat::Raw, 768 * MiB);
	auto counted = std::make_shared<CountStore>(backing);
	const VolumeRange range{0, counted->length()};
	HFSWriteVolume::Format format;
	format.name = "Measured";
	HFSWriteVolume::format(counted, range, format);
	auto volume = HFSWriteVolume::open(counted, range);
	const Bytes data(100, 0x7a);
	const auto begin = std::chrono::steady_clock::now();
	const auto baseline = counted->sync;
	for (unsigned folder = 0; folder < 1000; ++folder)
	{
		const auto dir = "/dir" + std::to_string(folder);
		volume->mkdir(dir, 0755);
		for (unsigned file = 0; file < 100; ++file)
		{
			const auto name = dir + "/file" + std::to_string(file);
			volume->create(name, 0600);
			volume->write(name, data.data(), data.size(), 0);
		}
		if (frequent)
			volume->flush();
	}
	const double wall = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
	const double excludingSync = wall - (counted->sync - baseline).count();
	struct rusage memory{};
	require(getrusage(RUSAGE_SELF, &memory) == 0, "could not measure memory");
	std::cout << "100000 data files, " << (frequent ? "flush every 100" : "one publication")
		<< ", " << wall << " s elapsed, " << excludingSync << " s excluding sync, "
		<< memory.ru_maxrss << " KiB peak resident before verification\n";
	require(memory.ru_maxrss < 250000 * 1000 / 1024, "writer exceeds 250 MB resident");
	require(frequent ? excludingSync < 60 : wall < 20, "writer throughput below target");
	volume->flush();
	const uint64_t prior = counted->written;
	const auto alternate = read(*backing, range.length - 1024, 512);
	volume->create("/dir710/one-more-file", 0600);
	volume->flush();
	const uint64_t delta = counted->written - prior;
	std::cout << "create and flush after 100000 files wrote " << delta << " bytes\n";
	require(delta < 256 * 1024 && alternate == read(*backing, range.length - 1024, 512),
		"incremental flush exceeded the write budget or changed the alternate");
	volume->close();
	volume = HFSWriteVolume::open(counted, range);
	require(volume->stat("/dir710/file50").status.st_size == 100, "large volume could not reopen for writing");
	require(getrusage(RUSAGE_SELF, &memory) == 0, "could not measure reopened volume memory");
	std::cout << memory.ru_maxrss << " KiB peak resident after writable reload\n";
	require(memory.ru_maxrss < 250000 * 1000 / 1024, "writable reload exceeds 250 MB resident");
	volume->close();
	checkHFSImage(*backing, 0, range.length);
	fsck(path);
}

uint64_t metadataBlocks(WritableStore& store)
{
	const Bytes header = read(store, 1024, 512);
	uint64_t blocks = 0;
	for (size_t fork : {112, 192, 272, 352})
		blocks += HFSWrite::get32(header, fork + 12);
	return blocks;
}

bool hasSpecialOverflow(WritableStore& store, size_t offset)
{
	const Bytes header = read(store, 1024, 512);
	uint64_t inlineBlocks = 0;
	for (size_t i = 0; i < 8; ++i)
		inlineBlocks += HFSWrite::get32(header, offset + 20 + i * 8);
	return inlineBlocks < HFSWrite::get32(header, offset + 12);
}

void fragmentedAttributes()
{
	Fixture image(32 * MiB);
	const Bytes data(3000, 0x63);
	const char content = 'x';
	for (unsigned i = 0; i < 1550; ++i)
	{
		const auto name = "/file" + std::to_string(i + 10000);
		image.volume->create(name, 0600);
		image.volume->setXattr(name, "org.example.fill", data);
		image.volume->write(name, &content, 1, 0);
	}
	image.volume->close();
	require(hasSpecialOverflow(*image.store, 352), "attributes file did not reach overflow extents");
	image.volume = HFSWriteVolume::open(image.store, image.range);
	require(image.volume->getXattr("/file11549", "org.example.fill") == data, "could not reload the attributes file");
	image.volume->close();
	image.checkDisk(image.store.get());
	require(image.reader().openVolume()->getXattr("/file11549", "org.example.fill") == data,
		"read-only reopen of the fragmented attributes file failed");
}

void fillSpace(unsigned megabytes)
{
	const bool sparse = megabytes >= 1024;
	Fixture image(megabytes * MiB, sparse ? StoreFormat::SparseImage : StoreFormat::Raw);
	const auto initial = image.volume->statfs();
	const auto initialMetadata = metadataBlocks(*image.store);
	std::vector<bool> live;
	const auto name = [](size_t i) { return "/file-" + std::to_string(i + 1000000); };
	const char value = sparse ? 0 : 'a';
	auto fill = [&](bool firstFill) {
		const size_t previous = live.size();
		for (size_t i = 0; i < initial.f_blocks * 2; ++i)
		{
			if (i < previous && live[i])
				continue;
			const auto path = name(i);
			try
			{
				image.volume->create(path, 0600);
				if (i == live.size())
					live.push_back(true);
				else
					live[i] = true;
				image.volume->write(path, &value, 1, 0);
			}
			catch (const StorageError& failure)
			{
				if (failure.code().value() != ENOSPC)
					throw;
				const auto space = image.volume->statfs();
				const double fraction = 100.0 * space.f_bfree / space.f_blocks;
				std::cout << megabytes << " MiB, " << (firstFill ? "initial fill" : "refill") << ", "
					<< fraction << "% free at ENOSPC (" << space.f_bfree << " blocks)\n";
				require(fraction < (megabytes == 4 ? 15 : 5), "premature ENOSPC");
				return;
			}
		}
		throw std::runtime_error("fill workload did not reach ENOSPC");
	};
	auto checkpoint = [&] {
		image.volume->close();
		image.checkDisk(image.store.get());
		image.volume = HFSWriteVolume::open(image.store, image.range);
	};
	fill(true);
	checkpoint();
	if (sparse)
	{
		require(hasSpecialOverflow(*image.store, 272), "catalog file did not reach overflow extents");
		require(image.reader().openVolume()->stat("/file-1000001").st_size == 1,
			"read-only reopen of the fragmented catalog failed");
		std::cout << "catalog overflow extents reopened for writing and reading\n";
	}
	for (size_t i = 0; i < live.size(); i += 2)
	{
		image.volume->unlink(name(i));
		live[i] = false;
	}
	checkpoint();
	fill(false);
	checkpoint();
	for (size_t i = 0; i < live.size(); ++i)
		if (live[i])
			image.volume->unlink(name(i));
	checkpoint();
	const auto final = image.volume->statfs();
	require(final.f_bfree + metadataBlocks(*image.store) == initial.f_bfree + initialMetadata,
		"allocation changed beyond special-file growth");
	std::cout << megabytes << " MiB, free " << initial.f_bfree << " -> " << final.f_bfree
		<< " blocks, special files " << initialMetadata << " -> " << metadataBlocks(*image.store) << " blocks\n";
	image.closeWriter();
}


void interruption()
{
	auto base = std::make_shared<FaultStore>(Bytes(4 * MiB));
	const VolumeRange range{0, base->length()};
	HFSWriteVolume::format(base, range, HFSWriteVolume::Format{});
	const auto payload = [](unsigned id) {
		Bytes bytes(100, uint8_t(id));
		HFSWrite::put32(bytes, 0, id);
		return bytes;
	};
	auto path = [](unsigned i) { return "/d" + std::to_string(i % 7) + "/f" + std::to_string(i + 10000); };
	{
		auto writer = HFSWriteVolume::open(base, range);
		for (unsigned i = 0; i < 7; ++i)
			writer->mkdir("/d" + std::to_string(i), 0755);
		for (unsigned i = 0; i < 28; ++i)
		{
			const auto name = path(i);
			writer->create(name, 0600);
			const Bytes content = payload(i);
			writer->write(name, content.data(), content.size(), 0);
		}
		writer->close();
	}
	const auto execute = [&](std::shared_ptr<FaultStore> disk, size_t k, std::set<unsigned>& unchanged) {
		auto v = HFSWriteVolume::open(disk, range);
		v->chmod("/d0", 0755);
		v->flush();
		disk->writes = 0;
		disk->stop = k;
		for (unsigned i = 0; i < 28; ++i)
			unchanged.insert(i);
		try
		{
			for (unsigned batch = 0; batch < 24; ++batch)
			{
				// Old files removed by this batch are outside its unchanged set.
				const unsigned remove = batch;
				v->unlink(path(remove));
				unchanged.erase(remove);
				for (unsigned i = 28 + batch * 13; i < 28 + (batch + 1) * 13; ++i)
				{
					const auto name = path(i);
					v->create(name, 0600);
					const Bytes content = payload(i);
					v->write(name, content.data(), content.size(), 0);
				}
				if (k == SIZE_MAX)
				{
					HFSHighLevelVolume previous(std::make_shared<HFSVolume>(disk));
					const Bytes expected = payload(remove);
					require(read(*previous.openFile(path(remove)), 0, expected.size()) == expected,
						"a freed block was overwritten before publication");
				}
				v->flush();
				for (unsigned i = 28 + batch * 13; i < 28 + (batch + 1) * 13; ++i)
					unchanged.insert(i);
			}
			v->close();
			require(k == SIZE_MAX, "fault workload did not hit a requested cutoff");
			checkHFSImage(*disk, 0, range.length);
			return disk->writes;
		}
		catch (const StorageError& failure)
		{
			require(k != SIZE_MAX && failure.code().value() == EIO && disk->writes == k,
				"fault workload saw a filesystem error before the cutoff");
		}
		v.reset();
		require(!(HFSWrite::get32(read(*disk, 1024, 512), 4) & 0x100), "interruption published a clean primary header");
		return size_t(0);
	};

	std::set<unsigned> names;
	const size_t writes = execute(std::make_shared<FaultStore>(base->bytes), SIZE_MAX, names);
	const size_t samples = 320;
	require(writes >= samples, "fault workload needs more distinct write positions");
	std::set<size_t> cutoffs{writes - 2, writes - 1};
	for (size_t position = 0; position < samples; ++position)
		cutoffs.insert(position * (writes - 1) / (samples - 1));
	const size_t cases = cutoffs.size();
	size_t good = 0, files = 0, goodFiles = 0;
	for (const size_t cutoff : cutoffs)
	{
		auto disk = std::make_shared<FaultStore>(base->bytes);
		names.clear();
		execute(disk, cutoff, names);
		files += names.size();
		bool allReadable = true;
		try
		{
			HFSHighLevelVolume reader(std::make_shared<HFSVolume>(disk));
			for (auto i : names)
			{
				try
				{
					auto file = reader.openFile(path(i));
					const Bytes content = payload(i);
					require(file->length() == content.size() && read(*file, 0, content.size()) == content,
						"unchanged data differs after interrupted publication");
					++goodFiles;
				}
				catch (const std::exception&)
				{
					allReadable = false;
				}
			}
		}
		catch (const std::exception&)
		{
			allReadable = false;
		}
		if (allReadable)
			++good;
		else
			std::cout << "interruption lost access at write " << cutoff << " of " << writes << '\n';
	}
	std::cout << good << "/" << cases << " complete interrupted cases, " << goodFiles << "/" << files
		<< " unchanged files readable; every primary header in use\n";
	require(good * 100 >= cases * 99, "interruption recovery below 99 percent");
}


void performance()
{
	constexpr uint64_t payload = 32 * MiB;
	const Bytes chunk(256 * 1024, 0x6a);
	{
		Scratch space;
		auto file = WritableStore::create(space.file("plain-data"), StoreFormat::Raw, payload);
		const auto begin = std::chrono::steady_clock::now();
		for (uint64_t at = 0; at < payload; at += chunk.size())
			file->write(chunk.data(), chunk.size(), at);
		const auto written = std::chrono::steady_clock::now();
		file->flush();
		const auto buffered = std::chrono::duration<double>(written - begin).count();
		const auto durable = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
		std::cout << "Plain file, 256 KiB writes, " << payload / buffered / 1000000.0 << " MB/s"
			<< ", including flush " << payload / durable / 1000000.0 << " MB/s\n";
	}
	for (const auto type : {StoreFormat::Raw, StoreFormat::SparseImage})
	{
		Fixture image(payload + 8 * MiB, type);
		image.volume->create("/stream", 0644);
		const auto begin = std::chrono::steady_clock::now();
		for (uint64_t at = 0; at < payload; at += chunk.size())
			require(image.volume->write("/stream", chunk.data(), chunk.size(), at) == int32_t(chunk.size()), "short sequential write");
		const auto written = std::chrono::steady_clock::now();
		image.volume->close();
		const auto seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - begin).count();
		const auto buffered = std::chrono::duration<double>(written - begin).count();
		std::cout << (type == StoreFormat::Raw ? "Raw HFS+ file" : "Sparse image HFS+ file")
			<< ", 256 KiB writes, " << payload / buffered / 1000000.0 << " MB/s"
			<< ", including close " << payload / seconds / 1000000.0 << " MB/s\n";
		image.checkDisk(image.store.get());
	}
}
}

int main(int argc, char** argv)
{
	try
	{
		std::cout << std::unitbuf;
		require(argc == 3 || argc == 4, "usage: HFSWriteTest suite fsck-path-or-empty [long]");
		if (*argv[2])
			checker = argv[2];
		const std::string suite = argv[1];
		if (suite == "containers")
			containers();
		else if (suite == "sparse-indexes")
			sparseIndexes();
		else if (suite == "operations")
		{
			mapNodes();
			largeAttributes();
			ownerModes();
			operations();
			refusal();
		}
		else if (suite == "random")
		{
			for (uint32_t seed = 0; seed < (argc == 4 ? 40U : 20U); ++seed)
			{
				try { randomSeed(0x482b + seed, argc == 4 ? 6000 : 3000); }
				catch (const std::exception& e) { throw std::runtime_error("seed " + std::to_string(0x482b + seed) + " " + e.what()); }
			}
		}
		else if (suite == "links")
			for (uint32_t seed = 0; seed < 12; ++seed)
			{
				try { linksSeed(seed, 2500); }
				catch (const std::exception& e) { throw std::runtime_error("links seed " + std::to_string(seed) + " " + e.what()); }
			}
		else if (suite == "scale")
			scale();
		else if (suite == "large-geometry")
			largeGeometry();
		else if (suite == "names")
			names();
		else if (suite == "letters")
			letters();
		else if (suite == "fragmented-attributes")
			fragmentedAttributes();
		else if (suite == "reproducer")
			reproducer(64, 200, 0x500);
		else if (suite == "reproducer-matrix")
		{
			reproducer(64, 3000, 0xa1);
			reproducer(64, 10, 0x2100);
			reproducer(1024, 3000, 0x2100);
		}
		else if (suite == "fill")
		{
			for (unsigned size : {4U, 16U})
				fillSpace(size);
		}
		else if (suite == "fill-long")
		{
			for (unsigned size : {64U, 1024U})
				fillSpace(size);
		}
		else if (suite == "interruption")
			interruption();
		else if (suite == "throughput" || suite == "throughput-sync")
			throughput(suite == "throughput-sync");
		else if (suite == "performance")
			performance();
		else
			throw std::runtime_error("unknown HFS writer test suite");
		return 0;
	}
	catch (const std::exception& e)
	{
		std::cerr << e.what() << '\n';
		return 1;
	}
}
