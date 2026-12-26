#ifndef PARTITIONEDDISK_H
#define PARTITIONEDDISK_H
#include "Reader.h"
#include <stdint.h>
#include <chrono>
#include <string>
#include <vector>
#include <memory>

class PartitionedDisk
{
public:
	struct Partition
	{
		std::string name, type;
		uint64_t offset, size; // in byte
	};
public:	
	virtual ~PartitionedDisk() {}

	virtual const std::vector<Partition>& partitions() const = 0;
	virtual std::shared_ptr<Reader> readerForPartition(int index) = 0;

	// Forget decompressed data that was not used for this long. Starts a thread, see CacheZone::expireAfter().
	virtual void expireCache(std::chrono::milliseconds) {}
};

#endif

