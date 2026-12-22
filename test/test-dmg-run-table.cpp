// SPDX-License-Identifier: GPL-3.0-or-later
// A UDIF block table as hdiutil writes it (base64 wrapped and indented with tabs, longer than 1 KB) has to be
// decoded in full (darlinghq/darling#960), and a run type which cannot be read has to be named.

#include "DMGDisk.h"
#include "MemoryReader.h"
#include "be.h"
#include "exceptions.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace
{
constexpr unsigned SectorSize = 512;
using Bytes = std::vector<uint8_t>;

// The plist's <data> text: lines of 52 characters, each behind a newline and tabs.
std::string wrappedBase64(const Bytes& in)
{
	static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	const std::string indent = "\n\t\t\t\t";
	std::string out = indent;
	for (size_t i = 0; i < in.size(); i += 3)
	{
		uint32_t value = uint32_t(in[i]) << 16;
		if (i + 1 < in.size()) value |= uint32_t(in[i + 1]) << 8;
		if (i + 2 < in.size()) value |= in[i + 2];
		out += alphabet[value >> 18];
		out += alphabet[(value >> 12) & 63];
		out += i + 1 < in.size() ? alphabet[(value >> 6) & 63] : '=';
		out += i + 2 < in.size() ? alphabet[value & 63] : '=';
		if (i % 39 == 36)
			out += indent;
	}
	return out + indent;
}

struct Run
{
	uint32_t type;
	unsigned sectors;
};

struct Image
{
	Bytes data, table, file;

	explicit Image(const std::vector<Run>& runs)
		: table(sizeof(BLKXTable) + (runs.size() + 1) * sizeof(BLKXRun))
	{
		BLKXTable* blkx = reinterpret_cast<BLKXTable*>(table.data());
		uint64_t sector = 0;
		for (size_t i = 0; i < runs.size(); ++i)
		{
			blkx->runs[i].type = htobe32(runs[i].type);
			blkx->runs[i].sectorStart = htobe64(sector);
			blkx->runs[i].sectorCount = htobe64(runs[i].sectors);
			blkx->runs[i].compOffset = htobe64(data.size());
			blkx->runs[i].compLength = htobe64(uint64_t(runs[i].sectors) * SectorSize);
			// Every sector differs from the others
			for (unsigned j = 0; j < runs[i].sectors * SectorSize; ++j)
				data.push_back(uint8_t((sector + j / SectorSize) * 7 + j));
			sector += runs[i].sectors;
		}
		blkx->runs[runs.size()].type = htobe32(uint32_t(RunType::Terminator));
		blkx->runs[runs.size()].sectorStart = htobe64(sector);
		blkx->fUDIFBlocksSignature = htobe32(0x6d697368);
		blkx->infoVersion = htobe32(1);
		blkx->sectorCount = htobe64(sector);
		blkx->blocksRunCount = htobe32(runs.size() + 1);

		const std::string xml =
			"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict><key>resource-fork</key><dict>"
			"<key>blkx</key><array><dict><key>Data</key>\n\t\t\t\t<data>" + wrappedBase64(table) +
			"</data><key>ID</key><string>0</string><key>Name</key><string>disk (Apple_HFS : 0)</string>"
			"</dict></array></dict></dict></plist>\n";

		UDIFResourceFile koly{};
		koly.fUDIFSignature = htobe32(UDIF_SIGNATURE);
		koly.fUDIFVersion = htobe32(4);
		koly.fUDIFHeaderSize = htobe32(SectorSize);
		koly.fUDIFDataForkLength = htobe64(data.size());
		koly.fUDIFXMLOffset = htobe64(data.size());
		koly.fUDIFXMLLength = htobe64(xml.size());
		koly.fUDIFSectorCount = htobe64(sector);

		file = data;
		file.insert(file.end(), xml.begin(), xml.end());
		const size_t trailer = file.size();
		file.resize(trailer + SectorSize);
		memcpy(&file[trailer], &koly, sizeof(koly));
	}

	std::shared_ptr<Reader> reader() const
	{
		return std::make_shared<MemoryReader>(file.data(), file.size());
	}
};

int failures;

void check(bool condition, const std::string& what)
{
	if (!condition)
	{
		fprintf(stderr, "FAIL: %s\n", what.c_str());
		failures++;
	}
}

void wholeTable()
{
	const Image image(std::vector<Run>(64, Run{uint32_t(RunType::Raw), 1}));
	DMGDisk disk(image.reader());

	Bytes decoded;
	check(disk.resource("blkx", 0, decoded), "the block table is found");
	check(image.table.size() > 1024 && decoded.size() == image.table.size(),
		"decoded " + std::to_string(decoded.size()) + " of " + std::to_string(image.table.size()) + " bytes");
	check(decoded == image.table, "decoded table content");

	const auto partition = disk.readerForPartition(0);
	check(partition->length() == image.data.size(), "partition length");
	Bytes last(SectorSize);
	check(partition->read(last.data(), last.size(), image.data.size() - SectorSize) == int32_t(SectorSize) &&
		std::equal(last.begin(), last.end(), image.data.end() - SectorSize), "content of the last run");
	Bytes all(image.data.size());
	check(partition->read(all.data(), all.size(), 0) == int32_t(all.size()) && all == image.data,
		"content of all runs");
}

// The runs before the unsupported one stay readable; the message says what is missing.
void unsupportedRun(uint32_t type, const std::string& message)
{
	const Image image({Run{uint32_t(RunType::Raw), 8}, Run{type, 8}});
	DMGDisk disk(image.reader());
	const auto partition = disk.readerForPartition(0);
	Bytes first(8 * SectorSize);
	check(partition->read(first.data(), first.size(), 0) == int32_t(first.size()) &&
		std::equal(first.begin(), first.end(), image.data.begin()), "the run before " + message);
	try
	{
		partition->read(first.data(), SectorSize, 8 * SectorSize);
		check(false, "no error for " + message);
	}
	catch (const io_error& error)
	{
		check(error.what() == message, std::string("message \"") + error.what() + "\"");
	}
}
}

int main()
{
	try
	{
		wholeTable();
		unsupportedRun(0x80000008, "LZMA is not yet supported (run type 0x80000008)");
		unsupportedRun(0x80000009, "Unsupported run type 0x80000009");
	}
	catch (const std::exception& error)
	{
		check(false, error.what());
	}
	return failures ? 1 : 0;
}
