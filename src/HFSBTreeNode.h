#ifndef HFSBTREENODE_H
#define HFSBTREENODE_H
#include "hfsplus.h"
#include "be.h"
#include <iostream>
#include <cstring>
#include <vector>
#include <memory>
#include <stdexcept>
#include "Reader.h"
#include "exceptions.h"

class HFSBTreeNode
{
public:
	HFSBTreeNode()
	{
		initConveniencePointerFromBuffer();
		#ifdef DEBUG
			m_nodeIndex = 0;
		#endif
	}
	
	HFSBTreeNode(std::shared_ptr<Reader> treeReader, uint32_t nodeIndex, uint16_t nodeSize)
	{
		#ifdef DEBUG
			m_nodeIndex = nodeIndex;
		#endif
		m_descriptorData.resize(nodeSize);
		
		int32_t read = treeReader->read(&m_descriptorData[0], nodeSize, uint64_t(nodeSize)*nodeIndex);
		if (read < nodeSize)
			throw io_error("Short read of BTree node. "+std::to_string(read)+" bytes read instead of "+std::to_string(nodeSize));

		initConveniencePointerFromBuffer();
	}
	
	HFSBTreeNode(const HFSBTreeNode& that)
	{
		*this = that; // calling assgnment op below
	}
	
	HFSBTreeNode& operator=(const HFSBTreeNode& that)
	{
		#ifdef DEBUG
			m_nodeIndex = that.m_nodeIndex;
		#endif
		m_descriptorData = that.m_descriptorData;
		initConveniencePointerFromBuffer();
		return *this;
	}
	
	NodeKind kind() const
	{
		return m_descriptor->kind;
	}
	
	uint16_t recordCount() const
	{
		return be(m_descriptor->numRecords);
	}
	
	BTNodeDescriptor* descriptor() const
	{
		return m_descriptor;
	}
	
	uint16_t nodeSize() const
	{
		return m_descriptorData.size();
	}
	
	bool isInvalid() const
	{
		return !m_descriptor;
	}
	
	uint32_t forwardLink() const
	{
		return be(m_descriptor->fLink);
	}
	
	template<typename KeyType> KeyType* getKey() const
	{
		return reinterpret_cast<KeyType*>(descPtr() + sizeof(BTNodeDescriptor));
	}
	
	// A key up to its name, which in every HFS+ tree ends within 14 bytes. The key length is
	// not checked: only getRecordKey() allows reading further.
	template<typename KeyType> KeyType* getFixedKey(uint16_t recordIndex) const
	{
		// The record count and the offsets come from the image
		if (recordIndex >= recordCount())
			throw io_error("No such record in the BTree node");
		checkInNode((recordIndex + 1) * sizeof(uint16_t)); // the table grows down from the end
		
		uint16_t recordOffset = be(*(m_firstRecordOffset - recordIndex));
		checkInNode(recordOffset + 14);
		
		return reinterpret_cast<KeyType*>(descPtr() + recordOffset);
	}
	
	template<typename KeyType> KeyType* getRecordKey(uint16_t recordIndex) const
	{
		char* key = getFixedKey<char>(recordIndex);
		const size_t recordOffset = key - descPtr();
		uint16_t keyLength;

		// A record of a damaged tree can start at an odd offset
		memcpy(&keyLength, key, sizeof(keyLength));
		checkInNode(recordOffset + sizeof(uint16_t) + be(keyLength));
		
		return reinterpret_cast<KeyType*>(key);
	}
	
	// size: the bytes of the data which the caller reads
	template<typename DataType> DataType* getRecordData(uint16_t recordIndex, size_t size = 0) const
	{
		char* keyPtr = getRecordKey<char>(recordIndex);
		uint16_t keyLength;

		memcpy(&keyLength, keyPtr, sizeof(keyLength));
		
		char* data = keyPtr + be(keyLength) + sizeof(uint16_t);
		checkInNode(data - descPtr() + size);
		return reinterpret_cast<DataType*>(data);
	}
	
	// The data of an index record. HFS+ aligns it to two bytes only.
	uint32_t getChildNodeIndex(uint16_t recordIndex) const
	{
		uint32_t child;

		memcpy(&child, getRecordData<char>(recordIndex, sizeof(child)), sizeof(child));
		return be(child);
	}

	template <typename KeyType> class RecordIterator : public std::iterator<std::random_access_iterator_tag, KeyType>
	{
	public:
		typedef typename std::iterator<std::random_access_iterator_tag, KeyType>::difference_type difference_type;

		RecordIterator() : m_node(nullptr), m_index(0), m_fixedKeys(false)
		{
		}
		
		RecordIterator(const RecordIterator& that) : m_node(that.m_node), m_index(that.m_index), m_fixedKeys(that.m_fixedKeys)
		{
		}
		
		RecordIterator(const HFSBTreeNode* node, int index, bool fixedKeys) : m_node(node), m_index(index), m_fixedKeys(fixedKeys)
		{
		}
		
		RecordIterator& operator=(const RecordIterator& that)
		{
			m_node = that.m_node;
			m_index = that.m_index;
			m_fixedKeys = that.m_fixedKeys;
			return *this;
		}
		
		KeyType* operator*()
		{
			return m_fixedKeys ? m_node->getFixedKey<KeyType>(m_index) : m_node->getRecordKey<KeyType>(m_index);
		}
		RecordIterator& operator++()
		{
			m_index++;
			return *this;
		}
		RecordIterator& operator--()
		{
			m_index--;
			return *this;
		}

		difference_type operator-(const RecordIterator& that)
		{
			return m_index - that.m_index;
		}

		RecordIterator& operator+=(const difference_type& n)
		{
			m_index += n;
			return *this;
		}

		RecordIterator& operator-=(const difference_type& n)
		{
			m_index -= n;
			return *this;
		}

		bool operator!=(const RecordIterator& that)
		{
			return m_index != that.m_index;
		}
		bool operator==(const RecordIterator& that)
		{
			return m_index == that.m_index;
		}
		int index() const
		{
			return m_index;
		}
	private:
		const HFSBTreeNode* m_node;
		int m_index;
		bool m_fixedKeys;
	};

	// fixedKeys: the caller reads no key past its fixed fields, see getFixedKey()
	template <typename KeyType> RecordIterator<KeyType> begin(bool fixedKeys = false) const
	{
		return RecordIterator<KeyType>(this, 0, fixedKeys);
	}

	template <typename KeyType> RecordIterator<KeyType> end(bool fixedKeys = false) const
	{
		return RecordIterator<KeyType>(this, recordCount(), fixedKeys);
	}
	
private:
	char* descPtr() const
	{
		return reinterpret_cast<char*>(m_descriptor);
	}
	// end: offset in the node of the first byte which is not to be read
	void checkInNode(size_t end) const
	{
		if (end > m_descriptorData.size())
			throw io_error("BTree record outside its node");
	}
	// Initialised convenience pointer from m_descriptorData
	void initConveniencePointerFromBuffer()
	{
		if (m_descriptorData.size()) // required check!
	{
		m_descriptor = reinterpret_cast<BTNodeDescriptor*>(&m_descriptorData[0]);
			m_firstRecordOffset = reinterpret_cast<uint16_t*>(descPtr() + m_descriptorData.size() - sizeof(uint16_t));
		}else{
			m_descriptor = nullptr;
			m_firstRecordOffset = nullptr;
		}
	}
private:
	std::vector<uint8_t> m_descriptorData;
	// convenience initialised by initConveniencePointerFromBuffer()
	mutable BTNodeDescriptor* m_descriptor;
	uint16_t* m_firstRecordOffset;
	#ifdef DEBUG
		uint32_t m_nodeIndex;
	#endif
};

#endif
