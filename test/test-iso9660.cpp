// SPDX-License-Identifier: GPL-3.0-or-later

// ISO 9660 images, built here as laid out in ECMA-119, the Joliet Specification, SUSP and RRIP.

#include "TempPath.h"
#include "DiskImage.h"
#include "ISO9660Volume.h"
#include "apm.h"
#include "be.h"
#include "dmg.h"
#include "exceptions.h"
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
#include <unistd.h>
#include <zlib.h>

namespace
{
using Bytes = std::vector<uint8_t>;
using std::string;
constexpr size_t Sector = 2048;
enum { Root = 20, JolietRoot = 21, Sub = 22, Continuation = 23, Data = 24, More = 25, Deep = 26, Sectors = 28 };

#define CHECK(condition) do { if (!(condition)) throw std::runtime_error("line " + std::to_string(__LINE__)); } while (0)

string both16(uint16_t v) { return {char(v), char(v >> 8), char(v >> 8), char(v)}; }
string le(uint32_t v) { return {char(v), char(v >> 8), char(v >> 16), char(v >> 24)}; }
string both32(uint32_t v) { const string l = le(v); return l + string(l.rbegin(), l.rend()); }

string record(const string& name, uint32_t block, uint32_t size, int flags = 0, const string& use = "")
{
	// 2001-02-03 04:05:06, one hour east of GMT.
	string r = string(2, 0) + both32(block) + both32(size) + string({101, 2, 3, 4, 5, 6, 4}) + char(flags) +
			string(2, 0) + both16(1) + char(name.size()) + name;
	if (!(name.size() & 1))
		r += '\0';
	r += use;
	r[0] = r.size();
	return r;
}

void put(Bytes& image, size_t offset, const string& data)
{
	memcpy(&image.at(offset), data.data(), data.size());
}

void directory(Bytes& image, uint32_t block, const std::vector<string>& records, const string& selfUse = "")
{
	string data = record(string(1, 0), block, Sector, 2, selfUse) + record("\1", Root, Sector, 2);
	for (const string& r : records)
		data += r;
	CHECK(data.size() <= Sector);
	// A directory written again keeps nothing of the longer records it had before.
	data.resize(Sector);
	put(image, block * Sector, data);
}

void descriptor(Bytes& image, int sector, int type, const string& volume, uint32_t root, const string& escape = "")
{
	const size_t at = sector * Sector;
	put(image, at, string(1, type) + "CD001\1");
	if (type == 255)
		return;
	put(image, at + 40, volume);
	put(image, at + 80, both32(Sectors));
	put(image, at + 88, escape);
	put(image, at + 128, both16(Sector));
	put(image, at + 156, record(string(1, 0), root, Sector, 2));
}

Bytes makeISO(const std::vector<string>& entries, const string& selfUse = "")
{
	Bytes image(Sectors * Sector);
	descriptor(image, 16, 1, "TESTDISC" + string(24, ' '), Root);
	descriptor(image, 17, 255, "", 0);
	directory(image, Root, entries, selfUse);
	put(image, Data * Sector, "Hello\n");
	put(image, Data * Sector + 2042, "first|");
	put(image, More * Sector, "second");
	return image;
}

const string hello = record("HELLO.TXT;1", Data, 6);

std::vector<string> plainEntries()
{
	return {record("BIG.BIN;1", Data, Sector, 0x80), record("BIG.BIN;1", More, 6),
			record("EMPTY.;1", Data, 0), record("HELLO.TXT;1", More, 6, 4), hello,
			record("HELLO.TXT;0", More, 6), record("SUB", Sub, Sector, 2)};
}

Bytes plainISO()
{
	Bytes image = makeISO(plainEntries());
	directory(image, Sub, {record("INNER.TXT;1", Data, 6)});
	return image;
}

struct Opened
{
	std::string path = testTempPath("iso-test-XXXXXX");
	DiskImage image;
	explicit Opened(const Bytes& data)
	{
		const int fd = mkstemp(&path[0]);
		CHECK(fd >= 0 && write(fd, data.data(), data.size()) == ssize_t(data.size()));
		close(fd);
		try
		{
			openDiskImage(path.c_str(), image);
		}
		catch (...)
		{
			unlink(path.c_str());
			throw;
		}
	}
	~Opened() { unlink(path.c_str()); }
	ReadOnlyVolume& volume() { return *image.volume; }
	string read(const string& file, uint64_t offset = 0)
	{
		string content(8192, 0);
		content.resize(volume().openFile(file)->read(&content[0], content.size(), offset));
		return content;
	}
};

template <typename Error, typename Operation>
void expect(Operation operation, const string& name)
{
	try
	{
		operation();
	}
	catch (const Error&)
	{
		return;
	}
	throw std::runtime_error(name + ": no error");
}

void testPlain()
{
	Opened disc(plainISO());
	ReadOnlyVolume& volume = disc.volume();
	CHECK(string(volume.filesystemKind()) == "cd9660" && volume.volumeName() == "TESTDISC");
	uint64_t total, free;
	volume.usage(total, free);
	CHECK(volume.blockSize() == Sector && total == Sectors * Sector && free == 0);
	const auto listing = volume.listDirectory("/");
	CHECK(listing.size() == 4 && listing.count("BIG.BIN") && listing.count("EMPTY") && listing.count("HELLO.TXT"));
	CHECK(disc.read("/HELLO.TXT") == "Hello\n" && disc.read("/HELLO.TXT", 2) == "llo\n");
	CHECK(disc.read("/SUB/INNER.TXT") == "Hello\n" && disc.read("/EMPTY").empty());
	CHECK(volume.stat("/BIG.BIN").st_size == off_t(Sector + 6));
	CHECK(disc.read("/BIG.BIN", 2042) == "first|second" && disc.read("/BIG.BIN", Sector + 1) == "econd");
	const auto file = volume.stat("/HELLO.TXT");
	CHECK(S_ISREG(file.st_mode) && (file.st_mode & 0777) == 0444 && file.st_mtime == 981169506);
	CHECK(S_ISDIR(volume.stat("/SUB").st_mode));
	CHECK(volume.listXattr("/HELLO.TXT").empty());
	expect<attribute_not_found_error>([&] { volume.getXattr("/HELLO.TXT", "x"); }, "xattr");
	expect<file_not_found_error>([&] { volume.stat("/NONE"); }, "missing");
	expect<not_a_directory_error>([&] { volume.stat("/HELLO.TXT/x"); }, "below a file");
	expect<not_a_directory_error>([&] { volume.listDirectory("/HELLO.TXT"); }, "listing a file");
	expect<is_a_directory_error>([&] { volume.openFile("/SUB"); }, "opening a directory");

	// A zero length record ends a sector's records; the next sector still counts.
	Bytes two = makeISO({});
	put(two, 16 * Sector + 156 + 10, both32(2 * Sector));
	put(two, (Root + 1) * Sector, hello);
	CHECK(Opened(two).volume().listDirectory("/").count("HELLO.TXT"));
}

string ucs2(const string& ascii)
{
	string out;
	for (char c : ascii)
		out += string(1, 0) + c;
	return out;
}

string susp(const string& signature, const string& body)
{
	return signature + char(body.size() + 4) + char(1) + body;
}
const string announce = susp("SP", "\xbe\xef" + string(1, 0));
const string px = susp("PX", both32(040700));
string nm(const string& name, int flags = 0) { return susp("NM", char(flags) + name); }
string ce(uint32_t offset, uint32_t size) { return susp("CE", both32(Continuation) + both32(offset) + both32(size)); }
string component(const string& name, int flags = 0) { return string(1, flags) + char(name.size()) + name; }

void addJoliet(Bytes& image)
{
	descriptor(image, 17, 2, ucs2("Joliet Disc"), JolietRoot, "%/E");
	descriptor(image, 18, 255, "", 0);
	directory(image, JolietRoot, {record(ucs2("Long joliet name.txt;1"), Data, 6)});
}

void testNames()
{
	Bytes joliet = makeISO({hello});
	addJoliet(joliet);
	Opened disc(joliet);
	CHECK(disc.volume().volumeName() == "Joliet Disc");
	CHECK(disc.read("/Long joliet name.txt") == "Hello\n");

	const string target = susp("SL", string(1, 0) + component("", 4) + component("ab", 1)) +
			susp("SL", string(1, 0) + component("cd") + component("", 2) + component("e"));
	Bytes image = makeISO({
			record("A;1", Data, 6, 0, nm("Rock ", 1) + nm("Ridge") + susp("PX", both32(0104755))),
			record("B;1", Data, 6, 0, ce(100, nm("continued").size())),
			record("C;1", Data, 0, 0, nm("link") + target),
			record("D;1", Data, 0, 0, nm("absolute") + susp("SL", string(1, 0) + component("", 8) + component("x"))),
			record("E", Data, 0, 0, nm("moved") + susp("CL", both32(Deep))),
			record("RR", Sub, Sector, 2, nm("rr_moved"))}, announce + px);
	put(image, Continuation * Sector + 100, nm("continued"));
	directory(image, Deep, {record("F;1", Data, 6)});
	directory(image, Sub, {record("G", Deep, Sector, 2, susp("RE", ""))});
	addJoliet(image);
	Opened rock(image);
	ReadOnlyVolume& volume = rock.volume();
	CHECK(volume.listDirectory("/").size() == 6 && rock.read("/Rock Ridge") == "Hello\n");
	CHECK(volume.stat("/Rock Ridge").st_mode == (S_IFREG | 0755));
	CHECK(volume.stat("/").st_mode == (S_IFDIR | 0700));
	CHECK(rock.read("/continued") == "Hello\n");
	CHECK(S_ISLNK(volume.stat("/link").st_mode) && rock.read("/link") == "../abcd/./e");
	CHECK(volume.stat("/link").st_size == 11 && rock.read("/absolute") == "/x");
	CHECK(S_ISDIR(volume.stat("/moved").st_mode) && rock.read("/moved/F") == "Hello\n");
	CHECK(volume.listDirectory("/rr_moved").empty());

	// SUSP without Rock Ridge leaves the Joliet names in use, and SP may follow the 14 bytes of CD-ROM XA.
	Bytes plainSUSP = makeISO({hello}, announce);
	addJoliet(plainSUSP);
	CHECK(Opened(plainSUSP).read("/Long joliet name.txt") == "Hello\n");
	Bytes xa = makeISO({record("y", Data, 6, 0, nm("after XA"))}, string(14, 'X') + announce + px);
	CHECK(Opened(xa).read("/after XA") == "Hello\n");

	// Unpaired surrogates, which no UTF-8 name can hold, become U+FFFD.
	Bytes surrogate = makeISO({hello});
	addJoliet(surrogate);
	directory(surrogate, JolietRoot, {record(string("\xd8\0\0a\xdc\0", 6), Data, 6)});
	CHECK(Opened(surrogate).read("/\xef\xbf\xbd" "a\xef\xbf\xbd") == "Hello\n");
}

// What LargeDisc holds at an offset: it depends on the bits above 4 GiB too, so a truncated offset shows.
uint8_t pattern(uint64_t offset) { return offset / Sector + (offset >> 32); }

// A disc whose data lies past 4 GiB, without holding it.
class LargeDisc final : public Reader
{
public:
	explicit LargeDisc(Bytes head) : m_head(std::move(head)) {}
	uint64_t length() override { return uint64_t(12) << 30; }
	int32_t read(void* buf, int32_t count, uint64_t offset) override
	{
		++reads;
		if (offset + count > length())
			throw std::logic_error("read past the end");
		for (int32_t i = 0; i < count; ++i)
			static_cast<uint8_t*>(buf)[i] = offset + i < m_head.size() ? m_head[offset + i] : pattern(offset + i);
		return count;
	}
	unsigned reads = 0;

private:
	Bytes m_head;
};

void testLargeAndCached()
{
	const uint32_t far = (uint64_t(5) << 30) / Sector, size = 3u << 30;
	const auto disc = std::make_shared<LargeDisc>(makeISO({record("x", far + 1, 6),
			record("y", far, size, 0x80), record("y", far + 7, size), record("z", Data, 0)}));
	const auto volume = openISO9660Volume(disc);
	uint8_t byte = 0;
	CHECK(volume->openFile("/x")->read(&byte, 1, 0) == 1 && byte == pattern(uint64_t(far + 1) * Sector));
	CHECK(volume->stat("/y").st_size == off_t(size) * 2);
	// 4.5 GiB into the file, in its second section.
	CHECK(volume->openFile("/y")->read(&byte, 1, uint64_t(size) + (uint64_t(3) << 29)) == 1 && byte == pattern(uint64_t(far + 7) * Sector + (uint64_t(3) << 29)));
	const unsigned reads = disc->reads;
	CHECK(volume->stat("/x").st_size == 6 && volume->listDirectory("/").size() == 3 && disc->reads == reads);

	// An empty file may record a location outside the image.
	CHECK(Opened(makeISO({record("e", 1000000, 0)})).read("/e").empty());
}

// Empty directories take room in the cache too: after enough of them it starts over and reads the root again.
void testManyEmptyDirectories()
{
	constexpr uint32_t sectors = 660, count = sectors * 50;
	Bytes image = makeISO({});
	image.resize((Sectors + sectors) * Sector);
	put(image, 16 * Sector + 156 + 2, both32(Sectors));
	put(image, 16 * Sector + 156 + 10, both32(sectors * Sector));
	for (uint32_t sector = 0; sector < sectors; ++sector)
	{
		string records;
		for (uint32_t i = 0; i < 50; ++i)
			records += record(std::to_string(10000 + sector * 50 + i), 100000 + sector * 50 + i, 0, 2);
		put(image, (Sectors + sector) * Sector, records);
	}
	const auto disc = std::make_shared<LargeDisc>(image);
	const auto volume = openISO9660Volume(disc);
	CHECK(volume->listDirectory("/").size() == count);
	const unsigned reads = disc->reads;
	for (uint32_t i = 0; i < count; ++i)
		CHECK(volume->listDirectory("/" + std::to_string(10000 + i)).empty());
	CHECK(disc->reads > reads);
}

// Entries which share one long link target in a continuation area take far more memory than the directory.
void testSharedTargets()
{
	constexpr uint32_t first = Sectors, sectors = 700;
	Bytes image = makeISO({record("big", first, sectors * Sector, 2)}, announce + px);
	image.resize((first + sectors) * Sector);
	string links;
	for (int i = 0; i < 8; ++i)
		links += susp("SL", string(1, 0) + component(string(240, 'a')));
	put(image, Continuation * Sector, links);
	for (uint32_t sector = 0; sector < sectors; ++sector)
	{
		string records;
		for (int i = 0; i < 30; ++i)
			records += record(std::to_string(10000 + sector * 30 + i), Data, 0, 0, ce(0, links.size()));
		put(image, (first + sector) * Sector, records);
	}
	expect<io_error>([&] { Opened(image).volume().listDirectory("/big"); }, "shared targets");
}

// A disc image in a partition of an Apple partition map, so not at the start of the file.
Bytes partitioned(const Bytes& disc)
{
	Bytes image(64 * 512);
	Block0 block{};
	block.sbSig = htobe16(BLOCK0_SIGNATURE);
	block.sbBlkSize = htobe16(512);
	memcpy(image.data(), &block, sizeof(block));
	DPME entry{};
	entry.dpme_signature = htobe16(DPME_SIGNATURE);
	entry.dpme_map_entries = htobe32(1);
	entry.dpme_pblock_start = htobe32(64);
	entry.dpme_pblocks = entry.dpme_lblocks = htobe32(disc.size() / 512);
	strcpy(entry.dpme_type, "Some_Type");
	memcpy(&image[512], &entry, sizeof(entry));
	image.insert(image.end(), disc.begin(), disc.end());
	return image;
}

// The classic HFS fixture as an Apple partition map's second entry, after the ISO data.
Bytes hybrid(const Bytes& hfs)
{
	Bytes image = plainISO();
	const uint32_t first = image.size() / 512;
	Block0 block{};
	block.sbSig = htobe16(BLOCK0_SIGNATURE);
	block.sbBlkSize = htobe16(512);
	memcpy(image.data(), &block, sizeof(block));
	DPME entry{};
	entry.dpme_signature = htobe16(DPME_SIGNATURE);
	entry.dpme_map_entries = htobe32(hfs.empty() ? 1 : 2);
	entry.dpme_pblock_start = htobe32(1);
	entry.dpme_pblocks = entry.dpme_lblocks = htobe32(63);
	strcpy(entry.dpme_type, "Apple_partition_map");
	memcpy(&image[512], &entry, sizeof(entry));
	if (!hfs.empty())
	{
		entry.dpme_pblock_start = htobe32(first);
		entry.dpme_pblocks = entry.dpme_lblocks = htobe32(hfs.size() / 512);
		strcpy(entry.dpme_type, "Apple_HFS");
		memcpy(&image[1024], &entry, sizeof(entry));
		image.insert(image.end(), hfs.begin(), hfs.end());
	}
	return image;
}

string base64(const Bytes& data)
{
	const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	string out;
	uint32_t bits = 0;
	int count = 0;
	for (uint8_t byte : data)
	{
		bits = bits << 8 | byte;
		for (count += 8; count >= 6; count -= 6)
			out += alphabet[(bits >> (count - 6)) & 63];
	}
	if (count)
		out += alphabet[(bits << (6 - count)) & 63];
	while (out.size() % 4)
		out += '=';
	return out;
}

// A UDIF image with one zlib compressed partition holding the whole disc. With the ID -1, which is not listed among
// the partitions, an empty free area follows it, as in a UDIF image converted from an ISO image.
Bytes udif(const Bytes& disc, int id = 0)
{
	uLongf length = compressBound(disc.size());
	Bytes image(length);
	CHECK(compress2(image.data(), &length, disc.data(), disc.size(), 6) == Z_OK);
	image.resize(length);
	const uint64_t sectors = disc.size() / 512;
	BLKXTable table{};
	table.fUDIFBlocksSignature = htobe32(0x6d697368);
	table.infoVersion = htobe32(1);
	table.sectorCount = htobe64(sectors);
	table.blocksRunCount = htobe32(2);
	BLKXRun runs[2] = {};
	runs[0].type = htobe32(uint32_t(RunType::Zlib));
	runs[0].sectorCount = htobe64(sectors);
	runs[0].compLength = htobe64(length);
	runs[1].type = htobe32(uint32_t(RunType::Terminator));
	runs[1].sectorStart = htobe64(sectors);
	Bytes blkx(sizeof(table) + sizeof(runs));
	memcpy(blkx.data(), &table, sizeof(table));
	memcpy(blkx.data() + sizeof(table), runs, sizeof(runs));
	string entries = "<dict><key>ID</key><string>" + std::to_string(id) +
			"</string><key>Name</key><string>disc (Some_Type : 0)</string><key>Data</key><data>" +
			base64(blkx) + "</data></dict>";
	if (id == -1)
	{
		BLKXTable free = table;
		free.firstSectorNumber = htobe64(sectors);
		free.sectorCount = htobe64(8);
		BLKXRun freeRuns[2] = {};
		freeRuns[0].type = htobe32(uint32_t(RunType::Unknown));
		freeRuns[0].sectorCount = htobe64(8);
		freeRuns[1].type = htobe32(uint32_t(RunType::Terminator));
		freeRuns[1].sectorStart = htobe64(8);
		Bytes freeBlkx(sizeof(free) + sizeof(freeRuns));
		memcpy(freeBlkx.data(), &free, sizeof(free));
		memcpy(freeBlkx.data() + sizeof(free), freeRuns, sizeof(freeRuns));
		entries += "<dict><key>ID</key><string>0</string><key>Name</key><string> (Apple_Free : 1)</string>"
				"<key>Data</key><data>" + base64(freeBlkx) + "</data></dict>";
	}
	const string xml = "<plist version=\"1.0\"><dict><key>resource-fork</key><dict><key>blkx</key><array>" + entries +
			"</array></dict></dict></plist>";
	UDIFResourceFile trailer{};
	trailer.fUDIFSignature = htobe32(UDIF_SIGNATURE);
	trailer.fUDIFXMLOffset = htobe64(image.size());
	trailer.fUDIFXMLLength = htobe64(xml.size());
	image.insert(image.end(), xml.begin(), xml.end());
	const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&trailer);
	image.insert(image.end(), bytes, bytes + sizeof(trailer));
	return image;
}

void testContainers(const Bytes& hfs)
{
	CHECK(Opened(hybrid(hfs)).volume().volumeName() == "ClassicFixture");
	Opened mapped(hybrid({}));
	CHECK(mapped.volume().volumeName() == "TESTDISC" && mapped.read("/HELLO.TXT") == "Hello\n");
	Opened inside(partitioned(plainISO()));
	CHECK(inside.volume().volumeName() == "TESTDISC" && inside.read("/HELLO.TXT") == "Hello\n");
	Opened compressed(udif(plainISO()));
	CHECK(compressed.volume().volumeName() == "TESTDISC" && compressed.read("/HELLO.TXT") == "Hello\n");
	Opened unlisted(udif(plainISO(), -1));
	CHECK(unlisted.volume().volumeName() == "TESTDISC" && unlisted.read("/HELLO.TXT") == "Hello\n");
}

// A partition which cannot be read leaves the result as it was without ISO 9660.
void testUnreadablePartition()
{
	Bytes image = udif(plainISO());
	for (int i = 2; i < 40; ++i)
		image[i] ^= 0xff;
	try
	{
		Opened disc(image);
	}
	catch (const function_not_implemented_error& error)
	{
		CHECK(string(error.what()) == "No suitable partition found in file");
		return;
	}
	CHECK(!"the image opened");
}

// A volume which is there but cannot be read says why, also when it is in a partition.
void testUnsupportedInPartition()
{
	Bytes blocks = plainISO();
	put(blocks, 16 * Sector + 128, both16(512));
	try
	{
		Opened disc(udif(blocks));
	}
	catch (const function_not_implemented_error& error)
	{
		CHECK(string(error.what()) == "Unsupported ISO 9660 logical block size");
		return;
	}
	CHECK(!"the image opened");
}

// Opening the image, listing "/" and reading the path must fail with Error.
template <typename Error = io_error>
void bad(const Bytes& image, const string& name, const string& path = "/x")
{
	expect<Error>([&] {
		Opened disc(image);
		disc.volume().listDirectory("/");
		disc.read(path);
	}, name);
}

// Continuation areas and relocated directories far past the end, also behind a compressed UDIF partition.
void testFarLocations()
{
	for (const string& use : {susp("CE", both32(1572864) + both32(0) + both32(28)), susp("CL", both32(1572864)),
			susp("CE", both32(8000000) + both32(0) + both32(28)), susp("CL", both32(8000000))})
	{
		const Bytes image = makeISO({record("x", Data, 6, 0, use)}, announce + px);
		bad(udif(image), "far location in a UDIF image");
		// The large disc is 12 GiB long, so only the second pair of blocks lies past its end.
		if (use.find(both32(8000000)) != string::npos)
			expect<io_error>([&] { openISO9660Volume(std::make_shared<LargeDisc>(image))->listDirectory("/"); },
					"far location");
	}
}

void testHostile()
{
	bad(makeISO({record("x", Data, 0xffffff00)}), "file past the end");
	expect<io_error>([] {
		Opened(makeISO({record("x", 1000000, 6)})).volume().openFile("/x");
	}, "file beyond the image");
	bad(makeISO({record("x", 1000000, Sector, 2)}), "directory beyond the image", "/x/y");
	Bytes huge = makeISO({record("x", Sectors - 1, 16 * 1024 * 1024 + Sector, 2)});
	huge.resize(17 * 1024 * 1024);
	bad(huge, "huge directory", "/x/y");
	string r = hello;
	r[0] = 20;
	bad(makeISO({r}), "short record");
	r = hello;
	r[32] = 120;
	bad(makeISO({r}), "name past the record");
	Bytes crossing = makeISO({});
	// Its header and name are inside the directory and only its end is not, so nothing else refuses it.
	put(crossing, 16 * Sector + 156 + 10, both32(114));
	put(crossing, Root * Sector + 68, record("HELLO.TXT;1", Data, 6, 0, string(10, 'x')));
	bad(crossing, "record past the directory", "/HELLO.TXT");
	r = record("x", Data, 6);
	r[26] = 1;
	bad<function_not_implemented_error>(makeISO({r}), "interleaved");
	bad<function_not_implemented_error>(makeISO({record("x", Data, 6, 0, susp("ZF", "pz"))}, announce + px), "zisofs");
	bad(makeISO({record("x", Data, 6, 0x80)}), "unfinished multi-extent");
	bad(makeISO({record("x", Data, 6, 0x80), record("y", Data, 6)}), "mixed multi-extent");
	bad<function_not_implemented_error>(makeISO({record("x", Sub, Sector, 0x82), record("x", Sub, Sector, 2)}),
			"multi-extent directory", "/x/y");
	// Neither stops the rest of the directory from being read.
	r = record("x", Data, 6);
	r[26] = 1;
	Opened others(makeISO({r, record("y", Sub, Sector, 0x82), record("y", Sub, Sector, 2), hello}));
	CHECK(others.volume().listDirectory("/").size() == 3 && others.read("/HELLO.TXT") == "Hello\n");
	Bytes loop = makeISO({record("x", Sub, Sector, 2)});
	directory(loop, Sub, {record("y", Root, Sector, 2)});
	bad(loop, "directory loop", "/x/y/x");
	Bytes blocks = plainISO();
	put(blocks, 16 * Sector + 128, both16(512));
	bad<function_not_implemented_error>(blocks, "block size");
	Bytes noRoot = plainISO();
	noRoot[16 * Sector + 156 + 25] = 0;
	bad(noRoot, "root is not a directory");
	Bytes secondary = plainISO();
	secondary[16 * Sector] = 0;
	bad(secondary, "no primary descriptor");
	Bytes blank(40 * Sector);
	bad<function_not_implemented_error>(blank, "no descriptors");

	const auto rock = [](const string& use) { return makeISO({record("x", Data, 6, 0, use)}, announce + px); };
	bad(rock(nm("a/b")), "slash in a name");
	bad(rock(nm("..")), "dot dot name");
	bad(rock(string("NM\2\1", 4)), "short system use entry");
	bad(rock(string("NM\x40\1\0", 5)), "system use entry past the record");
	bad(rock(ce(0, Sector + 1)), "large continuation area");
	bad(rock(ce(Sector * 100, 8)), "continuation beyond the image");
	bad(rock(susp("SL", string(1, 0) + string("\0\x40", 2))), "link component past the entry");
	bad(rock(susp("CL", both32(1000000))), "relocation beyond the image");
	bad(rock(susp("CL", both32(2))), "relocation to nothing");
	Bytes cycle = rock(ce(0, 28));
	put(cycle, Continuation * Sector, ce(0, 28));
	bad(cycle, "continuation loop");

	// A record too short for its header, in the last bytes of a sector.
	string filler = record(string(1, 0), Root, Sector, 2);
	filler.resize(254);
	filler[0] = char(254);
	Bytes truncated = makeISO({filler, filler, filler, filler, filler, filler, filler});
	filler.resize(196);
	filler[0] = char(196);
	put(truncated, Root * Sector + 68 + 7 * 254, filler + string(1, 4));
	bad(truncated, "short record at the end of a sector");

	// An extended attribute record comes before the data, and SP says how many bytes to skip in other records.
	r = record("x", Data - 1, 6);
	r[1] = 1;
	CHECK(Opened(makeISO({r})).read("/x") == "Hello\n");
	Opened skipping(makeISO({record("y", Data, 6, 0, "??" + nm("skipped"))}, susp("SP", "\xbe\xef\2") + px));
	CHECK(skipping.read("/skipped") == "Hello\n");

	// Seven long name entries in one area pass the limit for a name.
	string names;
	for (int i = 0; i < 7; ++i)
		names += nm(string(240, 'a'), 1);
	Bytes longName = rock(ce(0, names.size()));
	put(longName, Continuation * Sector, names);
	bad(longName, "name too long");

	// A link target needs three such areas, one per sector, to pass its limit.
	Bytes longLink = rock(ce(0, 7 * 247 + 28));
	for (int area = 0; area < 3; ++area)
	{
		string links;
		for (int i = 0; i < 7; ++i)
			links += susp("SL", string(1, 0) + component(string(240, 'a')));
		if (area < 2)
			links += ce((area + 1) * Sector, 7 * 247 + (area ? 0 : 28));
		put(longLink, (Continuation + area) * Sector, links);
	}
	bad(longLink, "link target too long");
}
}

int main(int argc, char** argv)
{
	try
	{
		CHECK(argc == 2);
		gzFile input = gzopen(argv[1], "rb");
		CHECK(input != nullptr);
		Bytes hfs, chunk(32768);
		int count;
		while ((count = gzread(input, chunk.data(), chunk.size())) > 0)
			hfs.insert(hfs.end(), chunk.begin(), chunk.begin() + count);
		gzclose(input);
		CHECK(!hfs.empty());
		testPlain();
		testNames();
		testContainers(hfs);
		testLargeAndCached();
		testHostile();
		testSharedTargets();
		testManyEmptyDirectories();
		testFarLocations();
		testUnreadablePartition();
		testUnsupportedInPartition();
	}
	catch (const std::exception& error)
	{
		std::cerr << "FAIL: " << error.what() << std::endl;
		return 1;
	}
	std::cout << "PASS" << std::endl;
	return 0;
}
