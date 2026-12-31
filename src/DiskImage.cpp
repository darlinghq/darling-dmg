#include <sys/stat.h>
#include "DiskImage.h"
#include "ClassicHFSVolume.h"
#include "MFSVolume.h"
#include "ProDOSStorage.h"
#include "ProDOSVolume.h"
#include "HFSHighLevelVolume.h"
#include "ISO9660Volume.h"
#ifdef DARLING_DMG_APFS
#include "APFSReadOnlyVolume.h"
#endif
#include "AppleDisk.h"
#include "DARTImage.h"
#include "GPTDisk.h"
#include "DMGDisk.h"
#include "FileReader.h"
#include "ImageResourceFork.h"
#include "MacBinary.h"
#include "MOOFReader.h"
#include "NDIFReader.h"
#include "SubReader.h"
#include "TwoIMGReader.h"
#include "be.h"
#include "exceptions.h"
#include "WritableStore.h"
#include <unistd.h>
#include <string.h>
#include <algorithm>
#include <vector>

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

static std::shared_ptr<ReadOnlyVolume> openIfMacVolume(const std::shared_ptr<Reader>& reader)
{
	// Both the HFS Plus volume header and the classic MDB start at byte 1024.
	uint8_t header[sizeof(HFSPlusVolumeHeader)];
	const auto length = reader->read(header, sizeof(header), 1024);
	uint16_t signature;
	if (length < int32_t(sizeof(signature)))
		return nullptr;
	memcpy(&signature, header, sizeof(signature));
	signature = be(signature);
	if (signature == 0xd2d7)
		return openMFSVolume(reader);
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

// Apple DiskCopy 4.2, as in Apple II File Type Note $E0/$0005: this header, the disk's sectors, then optional
// tag bytes, all integers big-endian.
struct DiskCopy42Header
{
	uint8_t diskName[64]; // Pascal string
	uint32_t dataSize, tagSize, dataChecksum, tagChecksum;
	uint8_t diskFormat, formatByte;
	uint16_t magic;
};
static_assert(sizeof(DiskCopy42Header) == 84, "DiskCopy 4.2 header layout");

// The disk inside a DiskCopy 4.2 image, or null if the file is not one.
static std::shared_ptr<Reader> openDiskCopy42(const std::shared_ptr<Reader>& file)
{
	DiskCopy42Header header;
	if (file->read(&header, sizeof(header), 0) != sizeof(header))
		return nullptr;
	const uint64_t dataSize = be(header.dataSize), tagSize = be(header.tagSize);
	// The magic number is only two bytes, so the other fields must agree as well.
	if (be(header.magic) != 0x0100 || header.diskName[0] >= sizeof(header.diskName)
			|| dataSize == 0 || dataSize % 512 != 0 || (tagSize != 0 && tagSize != dataSize / 512 * 12))
		return nullptr;
	const uint64_t expected = sizeof(header) + dataSize + tagSize;
	if (file->length() < expected)
		throw io_error("Truncated DiskCopy 4.2 image");
	if (file->length() > expected)
		return nullptr;

	auto disk = std::make_shared<SubReader>(file, sizeof(header), dataSize);
	// For each big-endian 16-bit word of the data: add it, then rotate the sum right by one bit.
	std::vector<uint8_t> chunk(65536);
	uint32_t checksum = 0;
	for (uint64_t offset = 0; offset < dataSize; offset += chunk.size())
	{
		const int32_t count = std::min<uint64_t>(chunk.size(), dataSize - offset);
		if (disk->read(chunk.data(), count, offset) != count)
			throw io_error("Cannot read the DiskCopy 4.2 image data");
		for (int32_t i = 0; i < count; i += 2)
		{
			checksum += chunk[i] << 8 | chunk[i + 1];
			checksum = checksum >> 1 | checksum << 31;
		}
	}
	if (checksum != be(header.dataChecksum))
		throw io_error("DiskCopy 4.2 data checksum mismatch");
	return disk;
}

static bool openIfISO9660(const std::shared_ptr<Reader>& reader, DiskImage& image)
{
	image.volume = openISO9660Volume(reader);
	return bool(image.volume);
}

static bool openIfProDOS(const std::shared_ptr<Reader>& reader, DiskImage& image)
{
	if (!ProDOS::isProDOSVolume(reader))
		return false;
	image.volume = openProDOSVolume(reader);
	return true;
}

static bool openUnpartitioned(const std::shared_ptr<Reader>& reader, DiskImage& image)
{
	image.volume = openIfMacVolume(reader);
	if (image.volume || openIfProDOS(reader, image) || openIfAPFS(reader, image) || openIfISO9660(reader, image))
		return true;
	if (auto disk = openDiskCopy42(reader))
	{
		image.volume = openIfMacVolume(disk);
		if (image.volume || openIfProDOS(disk, image) || openIfAPFS(disk, image) || openIfISO9660(disk, image))
			return true;
		throw function_not_implemented_error("No supported volume in DiskCopy 4.2 image");
	}
	return false;
}

int DiskImage::duplicateDescriptor(int minimum) const
{
	// openDiskImage constructs file from a FileReader before opening the volume.
	return static_cast<FileReader&>(*file).duplicateDescriptor(minimum);
}

// The disk, or the UDIF image, which the file has in a container of another kind.
static std::shared_ptr<Reader> containedImage(const std::shared_ptr<FileReader>& file,
	const std::shared_ptr<Reader>& resourceFork)
{
	std::shared_ptr<Reader> content = file;
	if (file->isDirectory())
	{
		const int directory = file->duplicateDescriptor();
		if (directory < 0)
			throw io_error("Cannot duplicate sparse bundle directory");
		try
		{
			content = openSparseBundle(directory);
		}
		catch (...)
		{
			close(directory);
			throw;
		}
		close(directory);
	}
	else if (auto sparse = openSparseImage(file))
		content = std::move(sparse);
	else if (MacBinary::isMacBinary(content.get()))
	{
		MacBinary wrapper(content);
		content = wrapper.dataFork();
		if (auto ndif = openNDIF(content, wrapper.resourceFork()))
			content = std::move(ndif);
	}
	else if (resourceFork)
	{
		if (auto ndif = openNDIF(content, resourceFork))
			content = std::move(ndif);
	}
	if (auto twoIMG = open2IMG(content))
		content = std::move(twoIMG);
	if (auto dart = openDARTImage(content))
		content = std::move(dart);
	return content;
}

std::shared_ptr<Reader> openWholeDisk(const std::string& path, const std::shared_ptr<FileReader>& file)
{
	char first[8], last[8];
	const uint64_t length = file->isDirectory() ? 0 : file->length();
	if (length >= sizeof(first) && file->read(first, sizeof(first), 0) == sizeof(first) &&
			file->read(last, sizeof(last), length - sizeof(last)) == sizeof(last) &&
			(!memcmp(first, "encrcdsa", 8) || !memcmp(last, "cdsaencr", 8)))
		throw function_not_implemented_error("Encrypted images are not supported");
	std::shared_ptr<Reader> fork;
	if (!file->isDirectory() && !MacBinary::isMacBinary(file.get()))
		fork = imageResourceFork(path);
	auto content = containedImage(file, fork);
	if (DMGDisk::isDMG(content))
		return DMGDisk(content).readerForWholeImage();
	if (auto moof = MOOFReader::open(content))
		return moof;
	if (auto disk = openDiskCopy42(content))
		return disk;
	return content;
}

static void readDiskImage(std::shared_ptr<FileReader> file, std::shared_ptr<Reader> resourceFork, DiskImage& image)
{
	image = DiskImage{};
	image.file = file;
	const std::shared_ptr<Reader> content = containedImage(file, resourceFork);

	if (auto moof = MOOFReader::open(content))
	{
		// Floppies have no partition map. Probing unrelated sectors can mask a readable volume.
		image.volume = openIfMacVolume(moof);
		if (image.volume || openIfProDOS(moof, image))
		{
			image.floppy = moof;
			return;
		}
		throw function_not_implemented_error("No supported volume in MOOF image");
	}

	if (DMGDisk::isDMG(content))
		image.partitions.reset(new DMGDisk(content));
	else if (GPTDisk::isGPTDisk(content))
		image.partitions.reset(new GPTDisk(content));
	else if (AppleDisk::isAppleDisk(content))
		image.partitions.reset(new AppleDisk(content));
	else
	{
		if (openUnpartitioned(content, image))
			return;
		throw function_not_implemented_error("Unsupported file format");
	}

	const std::vector<PartitionedDisk::Partition>& parts = image.partitions->partitions();
	for (size_t i = 0; i < parts.size(); i++)
	{
		if (parts[i].type == "Apple_HFS" || parts[i].type == "Apple_HFSX" || parts[i].type == "Apple_MFS")
		{
			image.volume = openIfMacVolume(partitionReader(image, i));
			if (!image.volume)
				throw io_error("Invalid Macintosh volume header");
			return;
		}
	}
	for (size_t i = 0; i < parts.size(); i++)
	{
		if (parts[i].type == "Apple_PRODOS")
		{
			if (!openIfProDOS(partitionReader(image, i), image))
				throw io_error("Invalid ProDOS volume header");
			return;
		}
	}

	// A partition whose name carries no type (such as Whole_Disk) or one that hdiutil did not recognize is
	// identified by its contents.
	const auto unknown = [](const PartitionedDisk::Partition& part) {
		return part.type.empty() || part.type == "unknown partition";
	};
	for (size_t i = 0; i < parts.size(); i++)
	{
		if (!unknown(parts[i]))
			continue;

		image.volume = openIfMacVolume(partitionReader(image, i));
		if (image.volume)
			return;
		if (openIfProDOS(partitionReader(image, i), image))
			return;
	}

	for (size_t i = 0; i < parts.size(); ++i)
	{
		if ((unknown(parts[i]) || parts[i].type == "Apple_APFS") &&
				openIfAPFS(partitionReader(image, i), image))
			return;
	}

	// ISO 9660 comes last, so a hybrid disc opens its HFS volume. Its ISO part starts where the disk does:
	// the file itself, or the first block table of a UDIF container.
	std::shared_ptr<Reader> diskStart = content;
	if (auto dmg = dynamic_cast<DMGDisk*>(image.partitions.get()))
		diskStart = dmg->readerForDiskStart();
	if (diskStart && openIfISO9660(diskStart, image))
		return;
	// The volume's own signature decides, whatever the partition is called.
	for (size_t i = 0; i < parts.size(); ++i)
	{
		std::shared_ptr<Reader> partition;
		try
		{
			// A partition which cannot be read up to its first volume descriptor holds nothing to open. Errors
			// of a volume which is there are reported.
			char descriptor[2048];
			partition = partitionReader(image, i);
			partition->read(descriptor, sizeof(descriptor), 16 * sizeof(descriptor));
		}
		catch (const std::runtime_error&)
		{
			continue;
		}
		if (openIfISO9660(partition, image))
			return;
	}

	throw function_not_implemented_error("No suitable partition found in file");
}

void openDiskImage(const char* path, DiskImage& image)
{
	auto file = std::make_shared<FileReader>(path);
	std::shared_ptr<Reader> resource;
	if (!file->isDirectory() && !MacBinary::isMacBinary(file.get()))
		resource = imageResourceFork(path);
	readDiskImage(std::move(file), std::move(resource), image);
}

void openMountedDiskImage(const char* path, DiskImage& image, int expectedDescriptor)
{
	auto file = std::make_shared<FileReader>(path);
	const int fd = file->duplicateDescriptor();
	if (fd < 0)
		throw StorageError(errno, "Duplicate image descriptor");
	std::shared_ptr<void> lock;
	try
	{
		if (expectedDescriptor >= 0)
		{
			struct stat a, b;
			if (fstat(fd, &a) || fstat(expectedDescriptor, &b))
				throw StorageError(errno, "Stat image");
			if (a.st_dev != b.st_dev || a.st_ino != b.st_ino)
				throw StorageError(ESTALE, "Image was replaced during open");
		}
		lock = lockImageForMount(fd, file->isDirectory());
	}
	catch (...)
	{
		::close(fd);
		throw;
	}
	::close(fd);
	std::shared_ptr<Reader> resource;
	if (!file->isDirectory() && !MacBinary::isMacBinary(file.get()))
		resource = imageResourceFork(path);
	readDiskImage(std::move(file), std::move(resource), image);
	image.mountLock = std::move(lock);
}

void openDiskImage(int fd, DiskImage& image)
{
	readDiskImage(std::make_shared<FileReader>(fd), nullptr, image);
}

void openDiskImage(int fd, const char* path, DiskImage& image)
{
	auto file = std::make_shared<FileReader>(fd);
	std::shared_ptr<Reader> resource;
	if (!file->isDirectory() && !MacBinary::isMacBinary(file.get()))
		resource = imageResourceFork(path);
	readDiskImage(std::move(file), std::move(resource), image);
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
