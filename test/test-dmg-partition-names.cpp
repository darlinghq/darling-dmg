/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * Partition names of a UDIF image whose blkx entries carry the name in "Name" only (no "CFName"),
 * as in images written by older tools, and of one that has both ("CFName" wins).
 * Each blkx name is a "Name (Type : N)" string.
 */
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

// One partition of 8 sectors, stored as a single raw run
static std::vector<uint8_t> makeImageBytes(const std::string& nameKeys, const char* magic = nullptr, size_t magicAt = 0)
{
	const uint32_t sectors = 8;
	std::vector<uint8_t> data(sectors * 512, 0);
	if (magic)
		memcpy(&data[magicAt], magic, strlen(magic));

	std::vector<uint8_t> blkx(sizeof(BLKXTable) + 2 * sizeof(BLKXRun), 0);
	BLKXTable* t = reinterpret_cast<BLKXTable*>(blkx.data());
	t->fUDIFBlocksSignature = htobe32(0x6d697368);
	t->infoVersion = htobe32(1);
	t->firstSectorNumber = htobe64(0);
	t->sectorCount = htobe64(sectors);
	t->blocksRunCount = htobe32(2);
	t->runs[0].type = htobe32(uint32_t(RunType::Raw));
	t->runs[0].sectorCount = htobe64(sectors);
	t->runs[0].compLength = htobe64(data.size());
	t->runs[1].type = htobe32(uint32_t(RunType::Terminator));
	t->runs[1].sectorStart = htobe64(sectors);

	std::string xml =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>resource-fork</key><dict>"
		"<key>blkx</key><array><dict><key>Attributes</key><string>0x0050</string><key>Data</key><data>" + base64(blkx) +
		"</data><key>ID</key><string>0</string>" + nameKeys + "</dict></array></dict></dict></plist>\n";

	UDIFResourceFile koly;
	memset(&koly, 0, sizeof(koly));
	koly.fUDIFSignature = htobe32(UDIF_SIGNATURE);
	koly.fUDIFVersion = htobe32(4);
	koly.fUDIFHeaderSize = htobe32(512);
	koly.fUDIFDataForkLength = htobe64(data.size());
	koly.fUDIFXMLOffset = htobe64(data.size());
	koly.fUDIFXMLLength = htobe64(xml.size());
	koly.fUDIFSectorCount = htobe64(sectors);

	std::vector<uint8_t> file(data);
	file.insert(file.end(), xml.begin(), xml.end());
	size_t kolyAt = file.size();
	file.resize(kolyAt + 512, 0);
	memcpy(&file[kolyAt], &koly, sizeof(koly));
	return file;
}

static std::shared_ptr<Reader> makeImage(const std::string& nameKeys)
{
	std::vector<uint8_t> file = makeImageBytes(nameKeys);
	return std::make_shared<MemoryReader>(file.data(), file.size());
}

// Opens an image through openDiskImage(); returns the error message, or "" if it opened
static std::string openBytes(const std::vector<uint8_t>& file)
{
	char path[] = "/tmp/dmg-names-test-XXXXXX";
	int fd = mkstemp(path);
	if (fd < 0 || write(fd, file.data(), file.size()) != (ssize_t) file.size())
		return "cannot write test file";
	close(fd);

	std::string result;
	try
	{
		DiskImage image;
		openDiskImage(path, image);
	}
	catch (const std::exception& e)
	{
		result = e.what();
	}
	unlink(path);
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
	ProtectiveMBR mbr = {};
	mbr.partitions[0].type = MPT_GPT_FAKE_TYPE;
	mbr.signature = MBR_SIGNATURE;
	return std::make_shared<MemoryReader>(reinterpret_cast<const uint8_t*>(&mbr), sizeof(mbr));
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

int main()
{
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

	return failures ? 1 : 0;
}
