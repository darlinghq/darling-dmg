#ifndef HFSATTRIBUTEBTREE_H
#define HFSATTRIBUTEBTREE_H
#include "HFSBTree.h"
#include "CacheZone.h"
#include <map>
#include <vector>
#include <string>
#include <memory>
#include <stdint.h>

class HFSAttributeBTree : protected HFSBTree
{
public:
	HFSAttributeBTree(std::shared_ptr<HFSFork> fork, CacheZone* zone, HFSVolume* volume = nullptr);
	
	// The names of a file's attributes of up to maximum bytes. Their data is not read.
	std::vector<std::string> names(HFSCatalogNodeID cnid, uint64_t maximum);
	bool getattr(HFSCatalogNodeID cnid, const std::string& attrName, std::vector<uint8_t>& data);
private:
	HFSVolume* m_volume;
	std::vector<uint8_t> readForkAttribute(HFSBTreeNode& node, int index, const HFSPlusAttributeKey* key);
	static int cnidComparator(const Key* indexKey, const Key* desiredKey);
	static int cnidAttrComparator(const Key* indexKey, const Key* desiredKey);
};

#endif
