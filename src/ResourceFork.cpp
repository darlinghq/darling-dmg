#include "ResourceFork.h"
#include <stdexcept>
#include "be.h"
#include <stddef.h>
#include <memory>
#include "SubReader.h"

ResourceFork::ResourceFork(std::shared_ptr<Reader> reader)
	: m_reader(reader)
{
	loadResources();
}

inline bool operator<(const ResourceFork::Resource& t, const ResourceFork::Resource& that)
{
	if (t.type < that.type)
		return true;
	else if (t.type > that.type)
		return false;
	else
		return (t.id < that.id) ? true : false;
}

void ResourceFork::loadResources()
{
	HFSResourceForkHeader header;
	HFSResourceMapHeader mapHeader;
	HFSResourceList listHeader;
	
	if (m_reader->read(&header, sizeof(header), 0) != sizeof(header))
		throw std::runtime_error("Short read of resource fork header");
	
	header.dataOffset = be(header.dataOffset);
	header.mapOffset = be(header.mapOffset);
	header.dataLength = be(header.dataLength);
	header.mapLength = be(header.mapLength);
	
	if (m_reader->read(&mapHeader, sizeof(mapHeader), header.mapOffset) != sizeof(mapHeader))
		throw std::runtime_error("Short read of resource fork map header");
	
	mapHeader.listOffset = be(mapHeader.listOffset);
	mapHeader.nameListOffset = be(mapHeader.nameListOffset);
	
	if (m_reader->read(&listHeader, sizeof(listHeader), header.mapOffset + mapHeader.listOffset) != sizeof(listHeader))
		throw std::runtime_error("Short read of resource fork map list");
	
	listHeader.count = be(listHeader.count);
	
	const int typeList = header.mapOffset + mapHeader.listOffset;
	int pos = typeList + offsetof(HFSResourceList, items);
	for (int i = 0; i < listHeader.count+1; i++)
	{
		HFSResourceListItem item;
		std::unique_ptr<HFSResourcePointer[]> ptrs;
		const int offset = pos + sizeof(item)*i;
		
		if (m_reader->read(&item, sizeof(item), offset) != sizeof(item))
			throw std::runtime_error("Short read of an HFSResourceListItem");
		
		item.type = be(item.type);
		item.count = be(item.count);
		item.offset = be(item.offset);
		
		ptrs.reset(new HFSResourcePointer[item.count+1]);
		
		if (m_reader->read(ptrs.get(), sizeof(HFSResourcePointer) * (item.count+1), typeList + item.offset) != sizeof(HFSResourcePointer) * (item.count+1))
			throw std::runtime_error("Short read of HFSResourcePointers");
		
		for (int j = 0; j < item.count+1; j++)
		{
			HFSResourceHeader hdr;
			Resource res = { item.type, be(ptrs[j].resourceId) };
			ResourceLocation loc;
			
			loc.offset = header.dataOffset + (be(ptrs[j].attributesAndDataOffset) & 0xffffff);

			const uint16_t nameOffset = be(ptrs[j].offsetName);
			if (nameOffset != 0xffff)
			{
				const uint64_t at = uint64_t(header.mapOffset) + mapHeader.nameListOffset + nameOffset;
				uint8_t length;
				if (m_reader->read(&length, 1, at) != 1)
					throw std::runtime_error("Short read of a resource name");
				loc.name.resize(length);
				if (length && m_reader->read(&loc.name[0], length, at + 1) != length)
					throw std::runtime_error("Short read of a resource name");
			}
			
			if (m_reader->read(&hdr, sizeof(hdr), loc.offset) != sizeof(hdr))
				throw std::runtime_error("Short read of HFSResourceHeader");
			
			loc.offset += offsetof(HFSResourceHeader, data);
			loc.length = be(hdr.length);
			
			m_resources.insert({ res, loc });
		}
	}
}

std::shared_ptr<Reader> ResourceFork::getResource(uint32_t resourceType, uint16_t id)
{
	Resource res = { resourceType, id };
	auto it = m_resources.find(res);
	
	if (it == m_resources.end())
		return nullptr;
	else
		return std::shared_ptr<Reader>(new SubReader(m_reader, it->second.offset, it->second.length));
}

std::shared_ptr<Reader> ResourceFork::getFirstResource(uint32_t resourceType)
{
	auto it = m_resources.lower_bound({ resourceType, 0 });

	if (it == m_resources.end() || it->first.type != resourceType)
		return nullptr;
	return std::shared_ptr<Reader>(new SubReader(m_reader, it->second.offset, it->second.length));
}

std::vector<ResourceFork::Entry> ResourceFork::entries()
{
	std::vector<Entry> result;

	for (const auto& r : m_resources)
		result.push_back({ r.first.type, r.first.id, r.second.name, getResource(r.first.type, r.first.id) });
	return result;
}
