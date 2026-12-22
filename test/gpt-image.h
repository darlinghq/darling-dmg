#ifndef GPT_IMAGE_H
#define GPT_IMAGE_H
#include "gpt.h"
#include <cstdint>
#include <cstring>
#include <vector>

static std::vector<uint8_t> makeProtectiveMBR()
{
	ProtectiveMBR mbr = {};
	mbr.partitions[0].type = MPT_GPT_FAKE_TYPE;
	mbr.signature = MBR_SIGNATURE;
	const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&mbr);
	return std::vector<uint8_t>(bytes, bytes + sizeof(mbr));
}

static std::vector<uint8_t> makeAPFSEntry(uint64_t firstLBA, uint64_t sectors)
{
	// 7C3457EF-0000-11AA-AA11-00306543ECAC as stored on disk: the first three fields are little endian
	static const uint8_t apfsType[16] = { 0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11,
		0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC };

	GPTPartition entry = {};
	memcpy(&entry.typeGUID, apfsType, sizeof(apfsType));
	entry.firstLBA = firstLBA;
	entry.lastLBA = firstLBA + sectors - 1;
	const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&entry);
	return std::vector<uint8_t>(bytes, bytes + sizeof(entry));
}

// A raw disk of 512 byte sectors: protective MBR, partition table at LBA 2 with one APFS partition
static std::vector<uint8_t> makeAPFSGPTImage(const std::vector<uint8_t>& content)
{
	const uint64_t firstLBA = 34, sectors = (content.size() + 511) / 512;

	std::vector<uint8_t> image((firstLBA + sectors) * 512, 0);
	const std::vector<uint8_t> mbr = makeProtectiveMBR(), entry = makeAPFSEntry(firstLBA, sectors);
	memcpy(image.data(), mbr.data(), mbr.size());
	memcpy(&image[2 * 512], entry.data(), entry.size());
	memcpy(&image[firstLBA * 512], content.data(), content.size());
	return image;
}

#endif
