#ifndef HFSVOLUME_H
#define HFSVOLUME_H
#include "hfsplus.h"
#include "hfs.h"
#include "Reader.h"
#include "CacheZone.h"
#include <string>
#include <memory>

class HFSCatalogBTree;
class HFSFork;
class HFSExtentsOverflowBTree;
class HFSAttributeBTree;

class HFSVolume
{
public:
	HFSVolume(std::shared_ptr<Reader> reader);
	~HFSVolume();
	
	void usage(uint64_t& totalBytes, uint64_t& freeBytes) const;
	uint32_t lastMountedVersion() const;
	uint32_t blockSize() const;
	void itemCounts(uint32_t& files, uint32_t& folders) const;
	HFSCatalogBTree* rootCatalogTree();
	std::string volumeName(); // see HFSCatalogBTree::volumeName

	bool isHFSX() const;
	inline HFSAttributeBTree* attributes() { return m_attributes.get(); }
	inline uint64_t volumeSize() const { return m_reader->length(); }
	
	static bool isHFSPlus(std::shared_ptr<Reader> reader);
	
	inline CacheZone* getFileZone() { return &m_fileZone; }
	inline CacheZone* getBtreeZone() { return &m_btreeZone; }
private:
	void processEmbeddedHFSPlus(const HFSMasterDirectoryBlock& block);
private:
	std::shared_ptr<Reader> m_reader;
	std::shared_ptr<Reader> m_embeddedReader;
	CacheZone m_fileZone, m_btreeZone;
	// These use the zones and the readers above, so they are declared, and destroyed, in this order.
	std::unique_ptr<HFSExtentsOverflowBTree> m_overflowExtents;
	std::unique_ptr<HFSAttributeBTree> m_attributes;
	HFSPlusVolumeHeader m_header;
	
	friend class HFSBTree;
	friend class HFSFork;
	friend class HFSAttributeBTree;
};

#endif
