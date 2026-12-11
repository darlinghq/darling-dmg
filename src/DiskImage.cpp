#include "DiskImage.h"
#include "HFSHighLevelVolume.h"
#ifdef DARLING_DMG_APFS
#include "APFSReadOnlyVolume.h"
#endif
#include "AppleDisk.h"
#include "GPTDisk.h"
#include "DMGDisk.h"
#include "FileReader.h"
#include "exceptions.h"
#include <string.h>

static bool openIfAPFS(const std::shared_ptr<Reader>& reader, DiskImage& image)
{
	char magic[4];
	if (reader->read(magic, sizeof(magic), 32) != sizeof(magic) || memcmp(magic, "NXSB", 4) != 0)
		return false;
#ifdef DARLING_DMG_APFS
	image.apfsVolume = openAPFSVolume(reader);
	return true;
#else
	(void)image;
	throw function_not_implemented_error("APFS volumes are not supported");
#endif
}

void openDiskImage(const char* path, DiskImage& image)
{
	image = DiskImage{};
	image.file.reset(new FileReader(path));

	if (DMGDisk::isDMG(image.file))
		image.partitions.reset(new DMGDisk(image.file));
	else if (GPTDisk::isGPTDisk(image.file))
		image.partitions.reset(new GPTDisk(image.file));
	else if (AppleDisk::isAppleDisk(image.file))
		image.partitions.reset(new AppleDisk(image.file));
	else if (HFSVolume::isHFSPlus(image.file))
	{
		image.hfsVolume.reset(new HFSVolume(image.file));
		return;
	}
	else {
		if (openIfAPFS(image.file, image))
			return;
		throw function_not_implemented_error("Unsupported file format");
	}

	const std::vector<PartitionedDisk::Partition>& parts = image.partitions->partitions();
	for (size_t i = 0; i < parts.size(); i++)
	{
		if (parts[i].type == "Apple_HFS" || parts[i].type == "Apple_HFSX")
		{
			image.hfsVolume.reset(new HFSVolume(image.partitions->readerForPartition(i)));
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
			image.hfsVolume.reset(new HFSVolume(reader));
			return;
		}
	}

	for (size_t i = 0; i < parts.size(); ++i) {
		if ((parts[i].type.empty() || parts[i].type == "Apple_APFS") &&
				openIfAPFS(image.partitions->readerForPartition(i), image))
			return;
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

std::string DiskImage::volumeName() const
{
	return apfsVolume ? apfsVolume->volumeName() : hfsVolume->volumeName();
}

std::shared_ptr<ReadOnlyVolume> DiskImage::openVolume() const
{
	if (apfsVolume)
		return apfsVolume;
	return std::make_shared<HFSHighLevelVolume>(hfsVolume);
}
