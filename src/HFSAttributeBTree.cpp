#include "HFSAttributeBTree.h"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <stdexcept>
#include <unicode/unistr.h>
#include "unichar.h"
#include "exceptions.h"
using icu::UnicodeString;
HFSAttributeBTree::HFSAttributeBTree(std::shared_ptr<HFSFork> fork, CacheZone* zone, HFSVolume* volume)
: HFSBTree(fork, zone, "Attribute"), m_volume(volume)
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

std::vector<uint8_t> HFSAttributeBTree::readForkAttribute(HFSBTreeNode& node, int index, const HFSPlusAttributeKey* key)
{
	// TN1150. Continuations for attribute forks are in the attributes tree.
	constexpr size_t prefix = 8;
	const auto* first = node.getRecordData<uint8_t>(index, prefix + sizeof(HFSPlusForkData));
	HFSPlusForkData fork;
	memcpy(&fork, first + prefix, sizeof(fork));
	const uint64_t length = be(fork.logicalSize);
	const uint32_t blockSize = m_volume->blockSize(), blocks = be(m_volume->m_header.totalBlocks);
	const uint32_t needed = be(fork.totalBlocks);
	if (length > 1024 * 1024)
		throw attribute_too_large_error("HFS+ attribute fork exceeds 1 MiB");
	if (blockSize < 512 || (blockSize & (blockSize - 1)) ||
		needed != length / blockSize + (length % blockSize != 0))
		throw io_error("Invalid HFS+ attribute fork length");
	std::vector<uint8_t> data(length);
	uint32_t accounted = 0;
	uint64_t copied = 0;
	auto readExtents = [&](const HFSPlusExtentDescriptor* extents) {
		bool ended = false;
		for (int i = 0; i < 8; ++i)
		{
			const uint32_t start = be(extents[i].startBlock), count = be(extents[i].blockCount);
			if (!count)
			{
				if (start)
					throw io_error("Invalid empty HFS+ attribute extent");
				ended = true;
				continue;
			}
			if (ended || !start || start >= blocks || count > blocks - start || count > needed - accounted)
				throw io_error("Invalid HFS+ attribute extent");
			const uint64_t offset = uint64_t(start) * blockSize;
			const uint64_t bytes = std::min<uint64_t>(length - copied, uint64_t(count) * blockSize);
			if (offset > m_volume->volumeSize() || bytes > m_volume->volumeSize() - offset ||
				m_volume->m_reader->read(data.data() + copied, bytes, offset) != int32_t(bytes))
				throw io_error("Cannot read HFS+ attribute fork");
			copied += bytes;
			accounted += count;
		}
	};
	readExtents(fork.extents);
	if (accounted < needed)
	{
		HFSPlusAttributeKey search{};
		search.fileID = key->fileID;
		const uint16_t nameUnits = nameLength(key);
		for (const auto& leaf : findLeafNodes(reinterpret_cast<Key*>(&search), cnidComparator))
		{
			for (int i = 0; i < leaf->recordCount() && accounted < needed; ++i)
			{
				const auto* next = leaf->getFixedKey<HFSPlusAttributeKey>(i);
				if (next->fileID != key->fileID || !next->startBlock)
					continue;
				next = leaf->getRecordKey<HFSPlusAttributeKey>(i);
				if (nameLength(next) != nameUnits || memcmp(next->attrName, key->attrName, nameUnits * 2U))
					continue;
				const auto* value = leaf->getRecordData<uint8_t>(i, prefix + 8 * sizeof(HFSPlusExtentDescriptor));
				uint32_t type;
				memcpy(&type, value, sizeof(type));
				if (be(type) != kHFSPlusAttrExtents || be(next->startBlock) != accounted)
					throw io_error("Invalid HFS+ attribute continuation");
				HFSPlusExtentDescriptor extents[8];
				memcpy(extents, value + prefix, sizeof(extents));
				const uint32_t before = accounted;
				readExtents(extents);
				if (accounted == before)
					throw io_error("Empty HFS+ attribute continuation");
			}
		}
	}
	if (accounted != needed || copied != length)
		throw io_error("Missing HFS+ attribute extents");
	return data;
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
			if (be(data->recordType) == kHFSPlusAttrInlineData)
				vecData.assign(data->attrData, data->attrData + be(data->attrSize));
			else if (be(data->recordType) == kHFSPlusAttrForkData && m_volume)
				vecData = readForkAttribute(leaf, i, recordKey);
			else
				continue;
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
			if (be(data->recordType) == kHFSPlusAttrInlineData)
				dataOut.assign(data->attrData, data->attrData + be(data->attrSize));
			else if (be(data->recordType) == kHFSPlusAttrForkData && m_volume)
				dataOut = readForkAttribute(leafNode, i, recordKey);
			else
				continue;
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
		
		const int order = indexName.compare(desiredName);
		if (order)
			return order;
		const uint32_t a = be(indexAttributeKey->startBlock), b = be(desiredAttributeKey->startBlock);
		return a > b ? 1 : a < b ? -1 : 0;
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
