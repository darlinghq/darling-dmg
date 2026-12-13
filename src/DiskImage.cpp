#include "DiskImage.h"
#include "ClassicHFSVolume.h"
#include "HFSHighLevelVolume.h"
#ifdef DARLING_DMG_APFS
#include "APFSReadOnlyVolume.h"
#endif
#include "AppleDisk.h"
#include "GPTDisk.h"
#include "DMGDisk.h"
#include "FileReader.h"
#include "be.h"
#include "exceptions.h"
#include <string.h>

static std::shared_ptr<Reader> partitionReader(const DiskImage& image, size_t index)
{
	// A UDIF partition reader borrows the disk's cache.
	struct OwnedPartition
	{
		std::shared_ptr<PartitionedDisk> disk;
		std::shared_ptr<Reader> reader;
	};
	auto owner = std::make_shared<OwnedPartition>();
	owner->disk = image.partitions;
	owner->reader = owner->disk->readerForPartition(index);
	return std::shared_ptr<Reader>(owner, owner->reader.get());
}

static std::shared_ptr<ReadOnlyVolume> openIfHFS(const std::shared_ptr<Reader>& reader)
{
	// Both the HFS Plus volume header and the classic MDB start at byte 1024.
	uint8_t header[sizeof(HFSPlusVolumeHeader)];
	const auto length = reader->read(header, sizeof(header), 1024);
	uint16_t signature;
	if (length < int32_t(sizeof(signature)))
		return nullptr;
	memcpy(&signature, header, sizeof(signature));
	signature = be(signature);
	if (signature == HFS_SIGNATURE)
	{
		HFSMasterDirectoryBlock mdb;
		if (length < int32_t(sizeof(mdb)))
			throw io_error("Truncated HFS master directory block");
		memcpy(&mdb, header, sizeof(mdb));
		signature = be(mdb.drEmbedSigWord);
		if (signature != HFSP_SIGNATURE && signature != HFSX_SIGNATURE)
			return openClassicHFSVolume(reader);
	}
	if (signature != HFSP_SIGNATURE && signature != HFSX_SIGNATURE)
		return nullptr;
	if (length != int32_t(sizeof(header)))
		throw io_error("Truncated HFS+/HFSX volume header");
	return std::make_shared<HFSHighLevelVolume>(std::make_shared<HFSVolume>(reader));
}

static bool openIfAPFS(const std::shared_ptr<Reader>& reader, DiskImage& image)
{
	char magic[4];
	if (reader->read(magic, sizeof(magic), 32) != sizeof(magic) || memcmp(magic, "NXSB", 4) != 0)
		return false;
#ifdef DARLING_DMG_APFS
	image.volume = openAPFSVolume(reader);
	return true;
#else
	(void)image;
	throw function_not_implemented_error("APFS volumes are not supported");
#endif
}

int DiskImage::duplicateDescriptor(int minimum) const
{
	// openDiskImage constructs file from a FileReader before opening the volume.
	return static_cast<FileReader&>(*file).duplicateDescriptor(minimum);
}

static void readDiskImage(std::shared_ptr<Reader> file, DiskImage& image)
{
	image = DiskImage{};
	image.file = std::move(file);

	if (DMGDisk::isDMG(image.file))
		image.partitions.reset(new DMGDisk(image.file));
	else if (GPTDisk::isGPTDisk(image.file))
		image.partitions.reset(new GPTDisk(image.file));
	else if (AppleDisk::isAppleDisk(image.file))
		image.partitions.reset(new AppleDisk(image.file));
	else
	{
		image.volume = openIfHFS(image.file);
		if (image.volume || openIfAPFS(image.file, image))
			return;
		throw function_not_implemented_error("Unsupported file format");
	}

	const std::vector<PartitionedDisk::Partition>& parts = image.partitions->partitions();
	for (size_t i = 0; i < parts.size(); i++)
	{
		if (parts[i].type == "Apple_HFS" || parts[i].type == "Apple_HFSX")
		{
			image.volume = openIfHFS(partitionReader(image, i));
			if (!image.volume)
				throw io_error("Invalid HFS volume header");
			return;
		}
	}

	// A partition whose name carries no type (such as Whole_Disk) is identified by its contents.
	for (size_t i = 0; i < parts.size(); i++)
	{
		if (!parts[i].type.empty())
			continue;

		image.volume = openIfHFS(partitionReader(image, i));
		if (image.volume)
			return;
	}

	for (size_t i = 0; i < parts.size(); ++i)
	{
		if ((parts[i].type.empty() || parts[i].type == "Apple_APFS") &&
				openIfAPFS(partitionReader(image, i), image))
			return;
	}

	throw function_not_implemented_error("No suitable partition found in file");
}

void openDiskImage(const char* path, DiskImage& image)
{
	readDiskImage(std::make_shared<FileReader>(path), image);
}

void openDiskImage(int fd, DiskImage& image)
{
	readDiskImage(std::make_shared<FileReader>(fd), image);
}

std::string partitionScheme(const DiskImage& image)
{
	if (!image.partitions)
		return "";
	if (dynamic_cast<const GPTDisk*>(image.partitions.get()) != nullptr)
		return "GUID_partition_scheme";
	if (dynamic_cast<const AppleDisk*>(image.partitions.get()) != nullptr)
		return "Apple_partition_scheme";

	// a UDIF image lists the parts of its map in its own partition table
	for (const PartitionedDisk::Partition& part : image.partitions->partitions())
	{
		if (part.type == "Apple_partition_map")
			return "Apple_partition_scheme";
		if (part.type == "Primary GPT Header")
			return "GUID_partition_scheme";
	}
	return "";
}

std::string DiskImage::volumeName() const
{
	return volume->volumeName();
}

std::shared_ptr<ReadOnlyVolume> DiskImage::openVolume() const
{
	return volume;
}
