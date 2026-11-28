#include "DiskImage.h"
#include "AppleDisk.h"
#include "GPTDisk.h"
#include "DMGDisk.h"
#include "FileReader.h"
#include "exceptions.h"
#include <string.h>

void openDiskImage(const char* path, DiskImage& image)
{
	image.file.reset(new FileReader(path));

	if (DMGDisk::isDMG(image.file))
		image.partitions.reset(new DMGDisk(image.file));
	else if (GPTDisk::isGPTDisk(image.file))
		image.partitions.reset(new GPTDisk(image.file));
	else if (AppleDisk::isAppleDisk(image.file))
		image.partitions.reset(new AppleDisk(image.file));
	else if (HFSVolume::isHFSPlus(image.file))
	{
		image.volume.reset(new HFSVolume(image.file));
		return;
	}
	else
		throw function_not_implemented_error("Unsupported file format");

	const std::vector<PartitionedDisk::Partition>& parts = image.partitions->partitions();
	for (size_t i = 0; i < parts.size(); i++)
	{
		if (parts[i].type == "Apple_HFS" || parts[i].type == "Apple_HFSX")
		{
			image.volume.reset(new HFSVolume(image.partitions->readerForPartition(i)));
			return;
		}
	}

	// A partition whose name carries no type (a single "Whole_Disk" entry, say) is identified by its contents:
	// an HFS+/HFSX volume header at byte 1024 (TN1150), or an APFS container superblock ("NXSB" at byte 32).
	for (size_t i = 0; i < parts.size(); i++)
	{
		if (!parts[i].type.empty())
			continue;

		std::shared_ptr<Reader> reader = image.partitions->readerForPartition(i);
		if (HFSVolume::isHFSPlus(reader))
		{
			image.volume.reset(new HFSVolume(reader));
			return;
		}

		char magic[4];
		if (reader->read(magic, sizeof(magic), 32) == sizeof(magic) && memcmp(magic, "NXSB", 4) == 0)
			throw function_not_implemented_error("APFS volumes are not supported");
	}

	throw function_not_implemented_error("No suitable partition found in file");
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
