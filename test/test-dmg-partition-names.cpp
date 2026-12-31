/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * Partition names of a UDIF image whose blkx entries carry the name in "Name" only (no "CFName"),
 * as in images written by older tools, and of one that has both ("CFName" wins).
 * Each blkx name is a "Name (Type : N)" string.
 */
#include "TempPath.h"
#include "DMGDisk.h"
#include "GPTDisk.h"
#include "gpt-image.h"
#include "DiskImage.h"
#include "exceptions.h"
#include "MemoryReader.h"
#include "be.h"
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <stdlib.h>
#include <memory>
#include <string>
#include <vector>

static std::string base64(const std::vector<uint8_t>& in)
{
	static const char* tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	std::string out;
	for (size_t i = 0; i < in.size(); i += 3)
	{
		uint32_t v = in[i] << 16;
		if (i + 1 < in.size()) v |= in[i + 1] << 8;
		if (i + 2 < in.size()) v |= in[i + 2];
		out += tbl[(v >> 18) & 63];
		out += tbl[(v >> 12) & 63];
		out += i + 1 < in.size() ? tbl[(v >> 6) & 63] : '=';
		out += i + 2 < in.size() ? tbl[v & 63] : '=';
	}
	return out;
}

// A blkx entry whose data is stored as a single raw run
struct Blkx
{
	int id;
	uint64_t firstSector;
	std::vector<uint8_t> data;
	std::string nameKeys;
};

static std::vector<uint8_t> makeUDIF(const std::vector<Blkx>& entries)
{
	std::vector<uint8_t> file;
	std::string dicts;
	uint64_t totalSectors = 0;

	for (const Blkx& entry : entries)
	{
		const uint64_t sectors = entry.data.size() / 512;
		std::vector<uint8_t> blkx(sizeof(BLKXTable) + 2 * sizeof(BLKXRun), 0);
		BLKXTable* t = reinterpret_cast<BLKXTable*>(blkx.data());
		t->fUDIFBlocksSignature = htobe32(0x6d697368);
		t->infoVersion = htobe32(1);
		t->firstSectorNumber = htobe64(entry.firstSector);
		t->sectorCount = htobe64(sectors);
		t->blocksRunCount = htobe32(2);
		t->runs[0].type = htobe32(uint32_t(RunType::Raw));
		t->runs[0].sectorCount = htobe64(sectors);
		t->runs[0].compOffset = htobe64(file.size());
		t->runs[0].compLength = htobe64(entry.data.size());
		t->runs[1].type = htobe32(uint32_t(RunType::Terminator));
		t->runs[1].sectorStart = htobe64(sectors);

		dicts += "<dict><key>Attributes</key><string>0x0050</string><key>Data</key><data>" + base64(blkx) +
			"</data><key>ID</key><string>" + std::to_string(entry.id) + "</string>" + entry.nameKeys + "</dict>";
		file.insert(file.end(), entry.data.begin(), entry.data.end());
		totalSectors += sectors;
	}

	const std::string xml =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>resource-fork</key><dict>"
		"<key>blkx</key><array>" + dicts + "</array></dict></dict></plist>\n";

	UDIFResourceFile koly;
	memset(&koly, 0, sizeof(koly));
	koly.fUDIFSignature = htobe32(UDIF_SIGNATURE);
	koly.fUDIFVersion = htobe32(4);
	koly.fUDIFHeaderSize = htobe32(512);
	koly.fUDIFDataForkLength = htobe64(file.size());
	koly.fUDIFXMLOffset = htobe64(file.size());
	koly.fUDIFXMLLength = htobe64(xml.size());
	koly.fUDIFSectorCount = htobe64(totalSectors);

	file.insert(file.end(), xml.begin(), xml.end());
	size_t kolyAt = file.size();
	file.resize(kolyAt + 512, 0);
	memcpy(&file[kolyAt], &koly, sizeof(koly));
	return file;
}

// One partition of 8 sectors
static std::vector<uint8_t> makeImageBytes(const std::string& nameKeys, const char* magic = nullptr, size_t magicAt = 0)
{
	std::vector<uint8_t> data(8 * 512, 0);
	if (magic)
		memcpy(&data[magicAt], magic, strlen(magic));
	return makeUDIF({ { 0, 0, data, nameKeys } });
}

static std::shared_ptr<Reader> makeImage(const std::string& nameKeys)
{
	std::vector<uint8_t> file = makeImageBytes(nameKeys);
	return std::make_shared<MemoryReader>(file.data(), file.size());
}

// Opens an image through openDiskImage(); returns the error message, or "" if it opened
static std::string openBytes(const std::vector<uint8_t>& file)
{
	std::string path = testTempPath("dmg-names-test-XXXXXX");
	int fd = mkstemp(&path[0]);
	if (fd < 0 || write(fd, file.data(), file.size()) != (ssize_t) file.size())
		return "cannot write test file";
	close(fd);

	std::string result;
	try
	{
		DiskImage image;
		openDiskImage(path.c_str(), image);
	}
	catch (const std::exception& e)
	{
		result = e.what();
	}
	unlink(path.c_str());
	return result;
}

static std::string openWithContents(const char* magic, size_t magicAt)
{
	return openBytes(makeImageBytes("<key>Name</key><string>Whole_Disk</string>", magic, magicAt));
}

static int checkAPFSPartitionType()
{
	int failures = 0;
	std::vector<uint8_t> content(8 * 512, 0);
	memcpy(&content[32], "NXSB", 4);
	const std::vector<uint8_t> image = makeAPFSGPTImage(content);

	GPTDisk disk(std::make_shared<MemoryReader>(image));
	const std::string type = disk.partitions().at(0).type;
	if (type != "Apple_APFS")
	{
		fprintf(stderr, "FAIL APFS partition type: \"%s\"\n", type.c_str());
		failures++;
	}
	else
		printf("ok APFS partition type\n");

	// without the APFS reader this is "not supported", with it the bare magic is not a readable container
	const std::string error = openBytes(image);
	if (error.find("APFS") == std::string::npos)
	{
		fprintf(stderr, "FAIL raw GPT image with an APFS superblock: \"%s\"\n", error.c_str());
		failures++;
	}
	else
		printf("ok raw GPT image reaches the APFS reader\n");
	return failures;
}

static int check(const char* what, const std::string& nameKeys, const char* name, const char* type)
{
	DMGDisk disk(makeImage(nameKeys));
	const auto& parts = disk.partitions();
	if (parts.size() != 1 || parts[0].name != name || parts[0].type != type || parts[0].size != 8 * 512)
	{
		fprintf(stderr, "FAIL %s: %zu partitions\n", what, parts.size());
		for (const auto& p : parts)
			fprintf(stderr, "  \"%s\" \"%s\" %llu\n", p.name.c_str(), p.type.c_str(), (unsigned long long) p.size);
		return 1;
	}
	printf("ok %s\n", what);
	return 0;
}

class FailingReader : public Reader
{
public:
	int32_t read(void*, int32_t, uint64_t) override { return -1; }
	uint64_t length() override { return 128 * sizeof(GPTPartition); }
};

static std::shared_ptr<Reader> protectiveMBR()
{
	return std::make_shared<MemoryReader>(makeProtectiveMBR());
}

static int checkPartitionTableReads()
{
	int failures = 0;

	// a table that ends inside its second entry holds one partition
	std::vector<uint8_t> table(sizeof(GPTPartition) + 50, 0);
	GPTDisk shortTable(protectiveMBR(), std::make_shared<MemoryReader>(table));
	if (shortTable.partitions().size() != 1)
	{
		fprintf(stderr, "FAIL short GPT table: %zu partitions\n", shortTable.partitions().size());
		failures++;
	}
	else
		printf("ok short GPT table\n");

	try
	{
		GPTDisk disk(protectiveMBR(), std::make_shared<FailingReader>());
		fprintf(stderr, "FAIL unreadable GPT table: %zu partitions\n", disk.partitions().size());
		failures++;
	}
	catch (const io_error&)
	{
		printf("ok unreadable GPT table is an I/O error\n");
	}
	return failures;
}

// A name with "(" and no ":" makes DMGDisk read the GPT stored in the image instead of the blkx names.
// Block ID -1 is the protective MBR, ID 1 the partition table.
static std::vector<uint8_t> makeGPTFallbackImage(bool withTable)
{
	const uint64_t firstLBA = 34;
	std::vector<uint8_t> content(8 * 512, 0);
	memcpy(&content[32], "NXSB", 4);

	std::vector<Blkx> entries = {
		{ -1, 0, makeProtectiveMBR(), "" },
		{ 0, firstLBA, content, "<key>Name</key><string>disk image (Apple_APFS)</string>" },
	};
	if (withTable)
	{
		std::vector<uint8_t> table = makeAPFSEntry(firstLBA, content.size() / 512);
		table.resize(512, 0);
		entries.push_back({ 1, 2, table, "" });
	}
	return makeUDIF(entries);
}

static int checkGPTFallback()
{
	int failures = 0;

	const std::string apfs = openBytes(makeGPTFallbackImage(true));
	if (apfs.find("APFS") == std::string::npos)
	{
		fprintf(stderr, "FAIL UDIF GPT fallback with an APFS partition: \"%s\"\n", apfs.c_str());
		failures++;
	}
	else
		printf("ok UDIF GPT fallback reaches the APFS reader\n");

	const std::string missing = openBytes(makeGPTFallbackImage(false));
	if (missing != "Missing GPT partition table")
	{
		fprintf(stderr, "FAIL UDIF GPT fallback without a table: \"%s\"\n", missing.c_str());
		failures++;
	}
	else
		printf("ok UDIF GPT fallback without a table is an I/O error\n");
	return failures;
}

int main()
{
	// keep the "ok" lines when a sanitizer aborts the program
	setvbuf(stdout, nullptr, _IOLBF, 0);

	int failures = 0;
	failures += check("Name only", "<key>Name</key><string>whole disk (Apple_HFS : 0)</string>", "whole disk", "Apple_HFS");
	failures += check("CFName only", "<key>CFName</key><string>disk image (Apple_HFSX : 0)</string>", "disk image", "Apple_HFSX");
	failures += check("CFName wins", "<key>CFName</key><string>cf (Apple_HFS : 0)</string><key>Name</key><string>plain (Apple_Free : 0)</string>", "cf", "Apple_HFS");
	// A blkx name without a "(Type : N)" part is a name only; the type is unknown
	failures += check("Name without type", "<key>CFName</key><string>Whole_Disk</string><key>Name</key><string>Whole_Disk</string>", "Whole_Disk", "");

	// The filesystem of an untyped partition is identified by its signature
	std::string apfs = openWithContents("NXSB", 32);
	if (apfs.find("APFS") == std::string::npos)
	{
		fprintf(stderr, "FAIL untyped partition with an APFS superblock: \"%s\"\n", apfs.c_str());
		failures++;
	}
	else
		printf("ok untyped APFS partition is reported as unsupported\n");

	std::string none = openWithContents(nullptr, 0);
	if (none.find("No suitable") == std::string::npos)
	{
		fprintf(stderr, "FAIL untyped partition without a filesystem: \"%s\"\n", none.c_str());
		failures++;
	}
	else
		printf("ok untyped partition without a known filesystem\n");

	failures += checkAPFSPartitionType();
	failures += checkPartitionTableReads();
	failures += checkGPTFallback();

	return failures ? 1 : 0;
}
