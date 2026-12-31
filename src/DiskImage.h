#ifndef DISKIMAGE_H
#define DISKIMAGE_H
#include <memory>
#include "Reader.h"
#include "PartitionedDisk.h"
#include "ReadOnlyVolume.h"

class MOOFReader;

// An opened disk image: a UDIF image, a GPT or Apple partition map disk, or a bare volume,
// and the first supported volume in it.
struct DiskImage
{
	std::shared_ptr<Reader> file;
	std::shared_ptr<PartitionedDisk> partitions;
	std::shared_ptr<ReadOnlyVolume> volume;
	// The disk as recorded, if the image is one of a floppy's tracks; null otherwise.
	std::shared_ptr<MOOFReader> floppy;
	std::shared_ptr<void> mountLock;

	std::string volumeName() const;
	int duplicateDescriptor(int minimum = 0) const;
	std::shared_ptr<ReadOnlyVolume> openVolume() const;
};

// Throws file_not_found_error if the file cannot be opened, function_not_implemented_error if it is not a disk
// image this code reads or has no supported volume, and the reader exceptions for damaged images.
void openDiskImage(const char* path, DiskImage& image);
void openDiskImage(int fd, DiskImage& image);
// All sectors of the disk in an image of any kind which this code reads. The disk may contain anything.
std::shared_ptr<Reader> openWholeDisk(const std::string& path, const std::shared_ptr<class FileReader>& file);
void openMountedDiskImage(const char* path, DiskImage& image, int expectedDescriptor = -1);
// Reopens an inherited data-fork descriptor while using path only to find its
// extended-attribute or AppleDouble resource fork.
void openDiskImage(int fd, const char* path, DiskImage& image);

// The partition scheme of the image's whole disk, named as macOS's hdiutil names it: "GUID_partition_scheme",
// "Apple_partition_scheme", or "" if the image has no partition map (its volume is the whole disk).
std::string partitionScheme(const DiskImage& image);

#endif
