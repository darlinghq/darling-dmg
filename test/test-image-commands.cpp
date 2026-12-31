// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Lubos Dolezel

#include "ImageCommands.h"
#include "DiskImage.h"
#include "DMGDisk.h"
#include "FileReader.h"
#include "HFSWriteCheck.h"
#include "HFSWriteVolume.h"
#include "SubReader.h"
#include "TempPath.h"
#include "be.h"
#include "exceptions.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <memory>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <thread>
#include <unistd.h>
#include <zlib.h>

namespace
{
constexpr uint64_t MiB = 1024 * 1024;
const char* checker = "";
const char* fixtures = "";
using Bytes = std::vector<uint8_t>;

void require(bool ok, const std::string& message)
{
	if (!ok)
		throw std::runtime_error(message);
}

template<typename Call>
void expect(int code, Call call)
{
	try { call(); }
	catch (const StorageError& failure)
	{
		require(failure.code().value() == code, failure.what());
		return;
	}
	throw std::runtime_error("Expected error " + std::to_string(code));
}

void removeTest(const std::string& path)
{
	struct stat info;
	if (lstat(path.c_str(), &info))
		return;
	if (!S_ISDIR(info.st_mode))
	{
		unlink(path.c_str());
		return;
	}
	DIR* dir = opendir(path.c_str());
	if (dir)
	{
		while (const dirent* child = readdir(dir))
			if (strcmp(child->d_name, ".") && strcmp(child->d_name, ".."))
				removeTest(path + "/" + child->d_name);
		closedir(dir);
	}
	rmdir(path.c_str());
}

struct Area
{
	std::string directory = testTempPath("image-command-XXXXXX");
	Area() { require(mkdtemp(&directory[0]), "cannot make test folder"); }
	~Area() { removeTest(directory); }
	std::string file(const std::string& name) { return directory + "/" + name; }

	void noStaging()
	{
		DIR* dir = opendir(directory.c_str());
		require(dir, "cannot enumerate test output");
		bool left = false;
		while (const dirent* item = readdir(dir))
			left |= strncmp(item->d_name, ".hdiutil-", 9) == 0;
		closedir(dir);
		require(!left, "partial output left in staging directory");
	}
};

ImageCommand parse(bool convert, std::initializer_list<std::string> arguments)
{
	std::vector<const char*> args;
	for (const auto& a : arguments)
		args.push_back(a.c_str());
	return parseImageCommand(convert, args.size(), args.data());
}

void options()
{
	for (const auto& unit : {std::make_pair("1b", uint64_t(512)), std::make_pair("1k", uint64_t(1024)),
		std::make_pair("1m", MiB), std::make_pair("1g", uint64_t(1) << 30),
		std::make_pair("1T", uint64_t(1) << 40), std::make_pair("1p", uint64_t(1) << 50),
		std::make_pair("1e", uint64_t(1) << 60), std::make_pair("16", uint64_t(8192))})
		require(parse(false, {"-size", unit.first, "output"}).size == unit.second, "bad size suffix");
	require(parse(false, {"-megabytes", "8", "out"}).size == 8 * MiB, "bad megabyte size");
	require(parse(false, {"-sectors", "257", "out"}).size == 257 * 512, "bad sector size");
	const auto command = parse(false, {"-srcfolder", "folder", "-fs", "Case-sensitive HFS+",
		"-type", "SPARSEBUNDLE", "-layout", "SPUD", "-volname", "Name", "-ov", "-attach",
		"-plist", "-quiet", "-verbose", "out"});
	require(command.caseSensitive && command.format == ImageFormat::UDSB && command.map == PartitionMap::Apple &&
		command.name == "Name" && command.source == "folder" && command.destination == "out.sparsebundle" &&
		command.attach && command.overwrite && command.plist && command.quiet && command.verbose, "invalid create options");
	require(parse(false, {"-size", "10m", "out.DMG"}).destination == "out.DMG", "duplicated extension");
	require(parse(false, {"-size", "10m", "out.sparseimage"}).destination == "out.sparseimage.dmg",
		"another format's suffix was taken for the output's");
	require(parse(false, {"-srcdir", "folder", "out"}).format == ImageFormat::UDZO &&
		parse(false, {"-size", "10m", "out"}).format == ImageFormat::UDRW, "wrong default format");
	require(parse(false, {"-srcfolder", "folder", "-format", "UDSB", "out"}).destination == "out.sparsebundle",
		"wrong suffix for -format");
	require(parse(true, {"image.dmg", "-format", "UDSP", "-o", "out"}).destination == "out.sparseimage",
		"wrong conversion suffix");
	expect(EINVAL, [] { parse(false, {"-fs", "APFS", "-size", "8m", "out"}); });
	expect(EINVAL, [] { parse(false, {"-fs", "Journaled HFS+", "-size", "8m", "out"}); });
	expect(EINVAL, [] { parse(false, {"-layout", "unknown", "-size", "8m", "out"}); });
	expect(EINVAL, [] { parse(false, {"-size", "0", "out"}); });
	expect(EINVAL, [] { parse(false, {"-size", "-1m", "out"}); });
	expect(EINVAL, [] { parse(false, {"-size", "30q", "out"}); });
	expect(EINVAL, [] { parse(false, {"-size", "3m", "-sectors", "50", "out"}); });
	expect(EINVAL, [] { parse(false, {"-megabytes", "3m", "out"}); });
	expect(EINVAL, [] { parse(false, {"-size", "3m", "-format", "UDZO", "out"}); });
	expect(EFBIG, [] { parse(false, {"-size", "8e", "out"}); });
	expect(EFBIG, [] { parse(false, {"-size", "184467440737095516160", "out"}); });
	std::cout << "Size units through exabytes, overflows, format, layout, filesystem and command options passed\n";
}

Bytes readBytes(Reader& reader, uint64_t at, size_t count)
{
	Bytes data(count);
	require(reader.read(data.data(), data.size(), at) == ssize_t(data.size()), "short image read");
	return data;
}

void fsck(Area& area, Reader& input, const VolumeRange& range)
{
	if (!*checker)
		return;
	const auto path = area.file("fsck.raw");
	{
		auto raw = WritableStore::create(path, StoreFormat::Raw, range.length);
		SubReader partition(std::shared_ptr<Reader>(&input, [](Reader*) {}), range.offset, range.length);
		copyImageBytes(partition, *raw);
	}
	int output[2];
	require(pipe(output) == 0, "cannot pipe checker");
	const auto child = fork();
	require(child >= 0, "cannot start checker");
	if (!child)
	{
		close(output[0]);
		dup2(output[1], STDOUT_FILENO);
		dup2(output[1], STDERR_FILENO);
		close(output[1]);
		execl(checker, checker, "-n", "-f", "-d", path.c_str(), static_cast<char*>(nullptr));
		_exit(127);
	}
	close(output[1]);
	std::string report;
	char buffer[4096];
	for (;;)
	{
		const auto n = read(output[0], buffer, sizeof(buffer));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (report.size() < MiB)
			report.append(buffer, n);
	}
	close(output[0]);
	int status;
	pid_t result;
	do result = waitpid(child, &status, 0); while (result < 0 && errno == EINTR);
	unlink(path.c_str());
	require(result == child && WIFEXITED(status) && WEXITSTATUS(status) == 0 &&
		report.find("appears to be OK") != std::string::npos, "fsck failed: " + report);
}

void verify(Area& area, const std::string& path, bool content)
{
	auto payload = openImagePayload(path);
	const auto range = findHFSPartition(payload);
	checkHFSImage(*payload, range.offset, range.length);
	fsck(area, *payload, range);
	DiskImage image;
	openDiskImage(path.c_str(), image);
	if (content)
	{
		const auto data = image.volume->stat("/dir/Data");
		const auto link = image.volume->stat("/alias");
		require(data.st_ino == link.st_ino && data.st_nlink == 2 && link.st_nlink == 2, "lost imported hard link");
		require((data.st_mode & 0777) == 0640 && data.st_mtime == 1212345678, "lost imported mode or mtime");
		require(S_ISLNK(image.volume->stat("/symbol").st_mode), "lost imported symlink");
		require(readBytes(*image.volume->openFile("/symbol"), 0, 8) == Bytes({'d','i','r','/','D','a','t','a'}),
			"lost imported symlink destination");
		require(readBytes(*image.volume->openFile("/alias"), 0, 65536) == Bytes(65536, 'q'), "lost imported data");
		require(image.volume->getXattr("/alias", "example") == Bytes({1, 2, 3}), "lost imported attribute");
		require(image.volume->getXattr("/alias", "com.apple.ResourceFork") == Bytes({4, 5, 6}), "lost imported resource fork");
		const auto finder = image.volume->getXattr("/alias", "com.apple.FinderInfo");
		require(finder.size() == 32 && finder[0] == 0x41, "lost imported Finder info");
	}
}

void sourceFiles(Area& area)
{
	const auto source = area.file("source");
	require(mkdir(source.c_str(), 0755) == 0 && mkdir((source + "/dir").c_str(), 0755) == 0, "cannot make import source");
	const auto data = source + "/dir/Data";
	{
		std::ofstream out(data, std::ios::binary);
		out << std::string(65536, 'q');
		require(bool(out), "cannot make import file");
	}
	require(chmod(data.c_str(), 0640) == 0, "cannot set test mode");
	struct timespec times[] = {{1212345677, 0}, {1212345678, 0}};
	require(utimensat(AT_FDCWD, data.c_str(), times, 0) == 0, "cannot set import times");
	require(link(data.c_str(), (source + "/alias").c_str()) == 0 &&
		symlink("dir/Data", (source + "/symbol").c_str()) == 0, "cannot make source links");
	const unsigned char bytes[] = {1, 2, 3, 4, 5, 6};
	const unsigned char finder[32] = {0x41};
	require(setxattr(data.c_str(), "user.example", bytes, 3, 0) == 0 &&
		setxattr(data.c_str(), "user.com.apple.ResourceFork", bytes + 3, 3, 0) == 0 &&
		setxattr(data.c_str(), "user.com.apple.FinderInfo", finder, sizeof(finder), 0) == 0, "cannot make source attributes");
}

void imageWork(bool matrix)
{
	Area area;
	sourceFiles(area);
	const auto source = area.file("source");
	auto rw = parse(false, {"-srcfolder", source, "-fs", "HFSX", "-volname", "Folder & Image",
		"-layout", "GPTSPUD", "-format", "UDRW", "-plist", area.file("writable")});
	runImageCommand(rw);
	std::unique_ptr<char, decltype(&free)> absolute(realpath(rw.destination.c_str(), nullptr), free);
	require(absolute && imageCommandResult(rw) == "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		"<plist version=\"1.0\">\n<array>\n\t<string>" + std::string(absolute.get()) + "</string>\n</array>\n</plist>\n",
		"wrong create plist");
	// UDRW is the plain disk, without a trailer.
	require(!DMGDisk::isDMG(std::make_shared<FileReader>(rw.destination)), "UDRW image has a trailer");
	verify(area, rw.destination, true);

	std::shared_ptr<WritableStore> lifetime;
	auto volume = HFSWriteVolume::openForMount(rw.destination, &lifetime);
	volume->create("/Write-back", 0644);
	volume->write("/Write-back", "rw", 2, 0);
	bool rejected = false;
	try { openImagePayload(rw.destination); }
	catch (const StorageError& failure) { rejected = failure.code().value() == EBUSY; }
	require(rejected, "conversion did not honor the writable mount lock");
	const int fd = open(rw.destination.c_str(), O_RDONLY | O_CLOEXEC);
	require(fd >= 0, "cannot open written image");
	require(!HFSWriteVolume::waitForMountClose(fd, false, 0), "a mounted image was reported as closed");
	std::atomic<bool> checking{false}, done{false};
	std::exception_ptr failure;
	bool closed = false;
	std::thread detach([&] {
		checking = true;
		try { closed = HFSWriteVolume::waitForMountClose(fd, false, 60); }
		catch (...) { failure = std::current_exception(); }
		done = true;
	});
	while (!checking)
		std::this_thread::yield();
	usleep(10000);
	const bool waited = !done;
	volume->close();
	lifetime.reset();
	detach.join();
	close(fd);
	if (failure)
		std::rethrow_exception(failure);
	require(waited && closed, "detach did not wait for the mount lock");
	verify(area, rw.destination, true);

	const std::array<std::string, 5> formats{{"UDRW", "UDRO", "UDZO", "UDSP", "UDSB"}};
	std::array<std::string, 5> inputs;
	inputs[0] = rw.destination;
	for (size_t i = 1; i < inputs.size(); ++i)
	{
		auto command = parse(false, {"-srcfolder", source, "-fs", "HFSX", "-layout",
			i == 1 ? "SPUD" : i == 2 ? "GPTSPUD" : "NONE",
			i < 3 ? "-format" : "-type",
			i < 3 ? formats[i] : i == 3 ? "SPARSE" : "SPARSEBUNDLE", area.file("input-" + formats[i])});
		runImageCommand(command);
		verify(area, command.destination, true);
		inputs[i] = command.destination;
	}

	for (size_t i = 0; i < inputs.size(); ++i)
	{
		for (size_t j = 0; j < formats.size(); ++j)
		{
			if (!matrix && j != (i + 1) % formats.size())
				continue;
			auto command = parse(true, {inputs[i], "-format", formats[j], "-o", area.file("output") , "-ov"});
			runImageCommand(command);
			verify(area, command.destination, true);
			{
				auto original = openImagePayload(inputs[i]);
				auto converted = openImagePayload(command.destination);
				require(original->length() == converted->length(), "conversion changed image size");
				for (uint64_t at = 0; at < original->length();)
				{
					const auto size = std::min(MiB, original->length() - at);
					require(readBytes(*original, at, size) == readBytes(*converted, at, size),
						"conversion changed disk sectors");
					at += size;
				}
			}
			removeTest(command.destination);
		}
	}
	{
		auto encoded = std::make_shared<FileReader>(inputs[2]);
		UDIFResourceFile trailer{};
		require(encoded->read(&trailer, sizeof(trailer), encoded->length() - sizeof(trailer)) == sizeof(trailer),
			"missing trailer");
		const auto data = readBytes(*encoded, 0, be(trailer.fUDIFDataForkLength));
		require(be(trailer.fUDIFDataForkChecksum.type) == 2 &&
			be(trailer.fUDIFDataForkChecksum.data[0]) == crc32(0, data.data(), data.size()), "UDIF data CRC differs");
		DMGDisk disk(encoded);
		Bytes table;
		require(disk.resource("blkx", 3, table) && table.size() >= sizeof(BLKXTable), "missing HFS block table");
		const auto* block = reinterpret_cast<const BLKXTable*>(table.data());
		require(be(block->blocksRunCount) <= (table.size() - sizeof(*block)) / sizeof(BLKXRun), "short test block table");
		bool zlib = false;
		for (size_t i = 0; i < be(block->blocksRunCount); ++i)
			zlib |= RunType(be(block->runs[i].type)) == RunType::Zlib;
		require(zlib, "UDZO has no zlib runs");

		uint32_t master = crc32(0, nullptr, 0);
		const auto payload = openImagePayload(inputs[2]);
		uint64_t end = 0;
		for (int id = -1; end < payload->length(); ++id)
		{
			require(disk.resource("blkx", id, table) && table.size() >= sizeof(BLKXTable), "missing block table");
			block = reinterpret_cast<const BLKXTable*>(table.data());
			require(be(block->firstSectorNumber) * 512 == end, "UDIF regions are not consecutive");
			const auto content = readBytes(*payload, end, be(block->sectorCount) * 512);
			end += content.size();
			require(be(block->checksum.data[0]) == crc32(0, content.data(), content.size()), "UDIF region CRC differs");
			master = crc32(master, reinterpret_cast<const uint8_t*>(&block->checksum.data[0]), 4);
		}
		require(end == payload->length(), "UDIF regions do not cover the disk");
		require(be(trailer.fUDIFMasterChecksum.type) == 2 && be(trailer.fUDIFMasterChecksum.size) == 32 &&
			be(trailer.fUDIFMasterChecksum.data[0]) == master, "UDIF master CRC differs");
	}
	area.noStaging();
	std::cout << (matrix ? 25 : 5) << " conversion directions, five formats, imported metadata, block tables, and detach barrier passed\n";
}

// A disk without an HFS+ volume converts as well, and the result opens like the original.
void otherVolumes()
{
	Area area;
	std::unique_ptr<gzFile_s, decltype(&gzclose)> packed(
		gzopen((std::string(fixtures) + "/classic-hfs.img.gz").c_str(), "rb"), gzclose);
	require(bool(packed), "cannot open the HFS fixture");
	Bytes volume(4 * MiB);
	const int length = gzread(packed.get(), volume.data(), volume.size());
	require(length > 0 && length % 512 == 0 && size_t(length) < volume.size(), "cannot unpack the HFS fixture");
	for (const auto map : {PartitionMap::None, PartitionMap::Apple, PartitionMap::GPT})
	{
		const auto plain = area.file("plain");
		{
			auto raw = WritableStore::create(plain, StoreFormat::Raw, map == PartitionMap::None ? length : 8 * MiB);
			const auto range = writePartitionMap(*raw, map);
			raw->write(volume.data(), length, range.offset);
		}
		DiskImage original;
		openDiskImage(plain.c_str(), original);
		const auto names = original.volume->listDirectory("/");
		for (const auto* format : {"UDZO", "UDRO", "UDSP", "UDSB"})
		{
			const auto command = parse(true, {plain, "-format", format, "-ov", "-o", area.file(format)});
			runImageCommand(command);
			DiskImage converted;
			openDiskImage(command.destination.c_str(), converted);
			const auto found = converted.volume->listDirectory("/");
			require(!names.empty() && names.size() == found.size(), std::string("wrong HFS contents in ") + format);
			for (const auto& name : names)
				require(found.count(name.first), "missing " + name.first);
		}
		removeTest(plain);
	}
	const auto noise = area.file("noise");
	{
		auto raw = WritableStore::create(noise, StoreFormat::Raw, MiB);
		const Bytes bytes(MiB, 0x5a);
		raw->write(bytes.data(), bytes.size(), 0);
	}
	const auto encoded = parse(true, {noise, "-format", "UDZO", "-o", area.file("encoded")});
	runImageCommand(encoded);
	require(readBytes(*openImagePayload(encoded.destination), 0, MiB) == Bytes(MiB, 0x5a), "wrong unknown disk contents");
	// The disk in an image with a header of its own, not the file with the header.
	const auto wrapped = area.file("wrapped");
	Bytes container = {'2', 'I', 'M', 'G', 't', 'e', 's', 't', 64, 0, 1, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 8, 0, 0,
		64, 0, 0, 0, 0, 0, 0x10, 0};
	container.resize(64);
	container.resize(64 + MiB, 0x5a);
	std::ofstream(wrapped, std::ios::binary).write(reinterpret_cast<const char*>(container.data()), container.size());
	auto command = parse(true, {wrapped, "-format", "UDZO", "-o", area.file("unwrapped")});
	runImageCommand(command);
	const auto unwrapped = openImagePayload(command.destination);
	require(unwrapped->length() == MiB && readBytes(*unwrapped, 0, MiB) == Bytes(MiB, 0x5a), "wrong disk from a 2IMG image");
	// An encrypted image is no disk. Its signature is at the start, or in the last 8 bytes in the older kind.
	for (const bool atEnd : {false, true})
	{
		const auto encrypted = area.file("encrypted");
		std::string bytes(MiB, 0x33);
		bytes.replace(atEnd ? bytes.size() - 8 : 0, 8, atEnd ? "cdsaencr" : "encrcdsa");
		std::ofstream(encrypted, std::ios::binary) << bytes;
		command = parse(true, {encrypted, "-format", "UDZO", "-o", area.file("decrypted")});
		bool refused = false;
		try { runImageCommand(command); }
		catch (const std::exception& failure) { refused = std::string(failure.what()).find("ncrypted") != std::string::npos; }
		require(refused && access(command.destination.c_str(), F_OK) < 0, "converted an encrypted image");
	}
	area.noStaging();
	std::cout << "HFS volumes with and without a partition map and an unrecognized disk converted\n";
}

void failures()
{
	Area area;
	const auto source = area.file("source");
	require(mkdir(source.c_str(), 0755) == 0, "cannot make failure source");
	std::ofstream(source + "/name") << "first";
	std::ofstream(source + "/NAME") << "second";
	const auto collision = parse(false, {"-srcfolder", source, "-layout", "NONE", "-type", "SPARSE",
		"-volname", "Collision", area.file("collision")});
	expect(EEXIST, [&] { runImageCommand(collision); });
	require(access(collision.destination.c_str(), F_OK) < 0, "published collision output");
	area.noStaging();
	unlink((source + "/NAME").c_str());

	{
		const int fd = open((source + "/name").c_str(), O_RDWR | O_CLOEXEC);
		require(fd >= 0 && ftruncate(fd, 4 * MiB) == 0, "cannot make no-space input");
		close(fd);
	}
	const auto small = parse(false, {"-srcfolder", source, "-layout", "NONE", "-size", "1m",
		"-type", "SPARSEBUNDLE", area.file("small")});
	expect(ENOSPC, [&] { runImageCommand(small); });
	require(access(small.destination.c_str(), F_OK) < 0, "published ENOSPC output");
	area.noStaging();

	const auto existing = parse(false, {"-size", "4m", "-layout", "NONE", "-type", "SPARSEBUNDLE", area.file("existing")});
	runImageCommand(existing);
	expect(EEXIST, [&] { runImageCommand(existing); });
	auto replace = existing;
	replace.overwrite = true;
	replace.name = "Replaced";
	runImageCommand(replace);
	DiskImage image;
	openDiskImage(existing.destination.c_str(), image);
	require(image.volumeName() == "Replaced", "-ov did not replace sparse bundle");
	{
		const auto named = parse(false, {"-srcfolder", source, area.file("named")});
		runImageCommand(named);
		const auto unnamed = parse(false, {"-size", "4m", "-volname", "", area.file("unnamed")});
		runImageCommand(unnamed);
		DiskImage first, second;
		openDiskImage(named.destination.c_str(), first);
		openDiskImage(unnamed.destination.c_str(), second);
		require(first.volumeName() == "source" && second.volumeName() == "untitled", "wrong default volume name");
	}
	verify(area, replace.destination, false);

	const auto corrupt = area.file("corrupt.dmg");
	{
		auto raw = WritableStore::create(corrupt, StoreFormat::Raw, 4096);
		UDIFResourceFile trailer{};
		trailer.fUDIFSignature = be(uint32_t(UDIF_SIGNATURE));
		trailer.fUDIFXMLOffset = be(uint64_t(1));
		trailer.fUDIFXMLLength = be(uint64_t(UINT64_MAX));
		raw->write(&trailer, sizeof(trailer), 4096 - sizeof(trailer));
	}
	const auto checksummed = parse(false, {"-srcfolder", source, "-size", "8m", "-layout", "NONE",
		"-format", "UDRO", area.file("checksummed")});
	runImageCommand(checksummed);
	{
		auto imageFile = WritableStore::open(checksummed.destination);
		auto byte = readBytes(*imageFile, 0, 1);
		byte[0] ^= 1;
		imageFile->write(byte.data(), byte.size(), 0);
	}
	try
	{
		openImagePayload(checksummed.destination);
		throw std::runtime_error("accepted a damaged UDIF data fork checksum");
	}
	catch (const io_error& failure)
	{
		require(std::string(failure.what()).find("checksum") != std::string::npos, "wrong damaged UDIF checksum error");
	}
	auto convert = parse(true, {corrupt, "-format", "UDSB", "-o", existing.destination, "-ov"});
	bool rejected = false;
	try { runImageCommand(convert); }
	catch (const std::exception&) { rejected = true; }
	require(rejected, "accepted damaged UDIF");
	openDiskImage(existing.destination.c_str(), image);
	require(image.volumeName() == "Replaced", "failed conversion changed the existing image");
	area.noStaging();
	std::cout << "Name collision, ENOSPC, overwrite refusal, sparse bundle replacement and damaged UDIF cleanup passed\n";
}
}

int main(int argc, char** argv)
{
	try
	{
		require(argc == 4, "usage: ImageCommandsTest options|images|matrix|failures|other checker-or-empty fixtures");
		checker = argv[2];
		fixtures = argv[3];
		const std::string suite = argv[1];
		if (suite == "options") options();
		else if (suite == "images" || suite == "matrix") imageWork(suite == "matrix");
		else if (suite == "failures") failures();
		else if (suite == "other") otherVolumes();
		else throw std::runtime_error("unknown image command test");
	}
	catch (const std::exception& failure)
	{
		std::cerr << failure.what() << '\n';
		return 1;
	}
	return 0;
}
