#ifndef DMGDISK_H
#define DMGDISK_H
#include "PartitionedDisk.h"
#include "Reader.h"
#include "dmg.h"
#include "CacheZone.h"
#include <memory>
#include <libxml/parser.h>
#include <libxml/xpath.h>

class DMGDisk : public PartitionedDisk
{
public:
	DMGDisk(std::shared_ptr<Reader>reader);
	~DMGDisk();

	virtual const std::vector<Partition>& partitions() const override { return m_partitions; }
	virtual std::shared_ptr<Reader> readerForPartition(int index) override;
	virtual void expireCache(std::chrono::milliseconds age) override { m_zone.expireAfter(age); }

	// How many decompressed blocks to keep, on a machine with this many bytes of memory
	static size_t cachedBlocks(uint64_t memory);

	static bool isDMG(std::shared_ptr<Reader> reader);
	static std::string base64Encode(const std::vector<uint8_t>& data);
	std::shared_ptr<Reader> readerForWholeImage();
	// The data of block table -1 if it starts the disk, else null. It is not listed among the partitions, but an
	// image without a partition map, such as one converted from an ISO 9660 image, keeps its volume there.
	std::shared_ptr<Reader> readerForDiskStart();

	// The data of the resource of the given type and ID in the image's resource fork (UDIF plist "resource-fork"
	// dictionary); false if the image has no such resource.
	bool resource(const std::string& type, int id, std::vector<uint8_t>& data);
private:
	void loadKoly(const UDIFResourceFile& koly);
	std::vector<int> blockTableIDs();
	// Older images have no XML property list: the block tables are resources of a resource fork in the image
	void loadResourceFork(const UDIFResourceFile& koly);
	bool loadPartitionElements(xmlXPathContextPtr xpathContext, xmlNodeSetPtr nodes);
	static bool parseNameAndType(const std::string& nameAndType, std::string& name, std::string& type);
	static bool base64Decode(const std::string& input, std::vector<uint8_t>& output);
	BLKXTable* loadBLKXTableForPartition(int index);
	std::shared_ptr<Reader> readerForKolyBlock(int index);
private:
	std::shared_ptr<Reader> m_reader;
	std::vector<Partition> m_partitions;
	UDIFResourceFile m_udif;
	std::unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> m_kolyXML;
	CacheZone m_zone;
};

#endif

