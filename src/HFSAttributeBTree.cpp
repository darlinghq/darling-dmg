#include "HFSAttributeBTree.h"
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <unicode/unistr.h>
#include "unichar.h"
#include "exceptions.h"
using icu::UnicodeString;
HFSAttributeBTree::HFSAttributeBTree(std::shared_ptr<HFSFork> fork, CacheZone* zone)
: HFSBTree(fork, zone, "Attribute")
{
}

// The name is part of the key, and the key is within the node
static uint16_t nameLength(const HFSPlusAttributeKey* key)
{
	const uint16_t length = be(key->attrNameLength);
	if (offsetof(HFSPlusAttributeKey, attrName) + length * sizeof(unichar) > sizeof(key->keyLength) + be(key->keyLength))
		throw io_error("Attribute name longer than its key");
	return length;
}

// A record's place and the length of its inline data come from the image: both must stay inside the node.
static void checkRecord(const HFSBTreeNode& node, const HFSPlusAttributeDataInline* data)
{
	const char* begin = reinterpret_cast<const char*>(node.descriptor());
	const char* record = reinterpret_cast<const char*>(data);
	const ptrdiff_t room = begin + node.nodeSize() - record;
	if (room < ptrdiff_t(sizeof(*data)) ||
			(be(data->recordType) == kHFSPlusAttrInlineData && be(data->attrSize) > room - sizeof(*data)))
		throw io_error("Attribute record outside its B-tree node");
}

std::map<std::string, std::vector<uint8_t>> HFSAttributeBTree::getattr(HFSCatalogNodeID cnid)
{
	HFSPlusAttributeKey key;
	std::vector<std::shared_ptr<HFSBTreeNode>> leaves;
	std::map<std::string, std::vector<uint8_t>> rv;

	memset(&key, 0, sizeof(key));
	key.fileID = htobe32(cnid);

	leaves = findLeafNodes((Key*) &key, cnidComparator);
	
	for (std::shared_ptr<HFSBTreeNode> leafPtr : leaves)
	{
		HFSBTreeNode& leaf = *leafPtr;
		for (int i = 0; i < leaf.recordCount(); i++)
		{
			HFSPlusAttributeKey* recordKey = leaf.getFixedKey<HFSPlusAttributeKey>(i);
			HFSPlusAttributeDataInline* data;
			std::vector<uint8_t> vecData;
			std::string name;

			if (be(recordKey->fileID) != cnid)
				continue;

			data = leaf.getRecordData<HFSPlusAttributeDataInline>(i, sizeof(HFSPlusAttributeDataInline));
			checkRecord(leaf, data);

			// process data
			if (be(data->recordType) != kHFSPlusAttrInlineData)
				continue;
			
			vecData = std::vector<uint8_t>(data->attrData, &data->attrData[be(data->attrSize)]);
			name = UnicharToString(nameLength(recordKey), recordKey->attrName);
			
			rv[name] = vecData;
		}
	}
	
	return rv;
}

bool HFSAttributeBTree::getattr(HFSCatalogNodeID cnid, const std::string& attrName, std::vector<uint8_t>& dataOut)
{
	HFSPlusAttributeKey key;
	std::shared_ptr<HFSBTreeNode> leafNodePtr;
	UnicodeString ucAttrName = UnicodeString::fromUTF8(attrName);
	
	memset(&key, 0, sizeof(key));
	key.fileID = htobe32(cnid);
	
	const size_t maxLength = sizeof(key.attrName) / sizeof(key.attrName[0]);
	const size_t length = StringToUnichar(attrName, key.attrName, maxLength);
	if (length > maxLength)
		return false; // no attribute has a name which its key cannot hold
	// the comparator reads this key like one from the tree
	key.keyLength = htobe16(offsetof(HFSPlusAttributeKey, attrName) - sizeof(key.keyLength)
			+ length * sizeof(unichar));
	key.attrNameLength = htobe16(length);
	
	leafNodePtr = findLeafNode((Key*) &key, cnidAttrComparator);
	if (!leafNodePtr)
		return false;
	
	HFSBTreeNode& leafNode = *leafNodePtr; // convenience
	for (int i = 0; i < leafNode.recordCount(); i++)
	{
		HFSPlusAttributeKey* recordKey = leafNode.getFixedKey<HFSPlusAttributeKey>(i);
		HFSPlusAttributeDataInline* data;
		
		if (be(recordKey->fileID) != cnid)
			continue;
		recordKey = leafNode.getRecordKey<HFSPlusAttributeKey>(i);
		UnicodeString recAttrName((char*)recordKey->attrName, nameLength(recordKey)*2, "UTF-16BE");

		if (recAttrName == ucAttrName)
		{
			data = leafNode.getRecordData<HFSPlusAttributeDataInline>(i, sizeof(HFSPlusAttributeDataInline));
			checkRecord(leafNode, data);

			// process data
			if (be(data->recordType) != kHFSPlusAttrInlineData)
				continue;
		
			dataOut = std::vector<uint8_t>(data->attrData, &data->attrData[be(data->attrSize)]);
			return true;
		}
	}
	
	return false;
}

int HFSAttributeBTree::cnidAttrComparator(const Key* indexKey, const Key* desiredKey)
{
	const HFSPlusAttributeKey* indexAttributeKey = reinterpret_cast<const HFSPlusAttributeKey*>(indexKey);
	const HFSPlusAttributeKey* desiredAttributeKey = reinterpret_cast<const HFSPlusAttributeKey*>(desiredKey);
	
	//std::cout << "Attr search: index cnid: " << be(indexAttributeKey->fileID) << " desired cnid: " << be(desiredAttributeKey->fileID) << std::endl;

	if (be(indexAttributeKey->fileID) > be(desiredAttributeKey->fileID))
		return 1;
	else if (be(indexAttributeKey->fileID) < be(desiredAttributeKey->fileID))
		return -1;
	else
	{
		UnicodeString desiredName, indexName;
		
		desiredName = UnicodeString((char*)desiredAttributeKey->attrName, nameLength(desiredAttributeKey)*2, "UTF-16BE");
		indexName = UnicodeString((char*)indexAttributeKey->attrName, nameLength(indexAttributeKey)*2, "UTF-16BE");
		
		return indexName.compare(desiredName);
	}
}

int HFSAttributeBTree::cnidComparator(const Key* indexKey, const Key* desiredKey)
{
	const HFSPlusAttributeKey* indexAttributeKey = reinterpret_cast<const HFSPlusAttributeKey*>(indexKey);
	const HFSPlusAttributeKey* desiredAttributeKey = reinterpret_cast<const HFSPlusAttributeKey*>(desiredKey);

	if (be(indexAttributeKey->fileID) > be(desiredAttributeKey->fileID))
		return 1;
	else if (be(indexAttributeKey->fileID) < be(desiredAttributeKey->fileID))
		return -1;
	else
		return 0;
}
