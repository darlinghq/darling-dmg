#include "ResourceFork.h"
#include <stdexcept>
#include "be.h"
#include <stddef.h>
#include <memory>
#include "SubReader.h"
#include "exceptions.h"
#include <limits>

namespace
{
constexpr uint64_t MaximumResourceMap = 16 * 1024 * 1024;
}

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
	const uint64_t fileLength = m_reader->length();
	
	if (m_reader->read(&header, sizeof(header), 0) != sizeof(header))
		throw io_error("Short read of resource fork header");
	
	header.dataOffset = be(header.dataOffset);
	header.mapOffset = be(header.mapOffset);
	header.dataLength = be(header.dataLength);
	header.mapLength = be(header.mapLength);
	if (header.dataOffset > fileLength || header.dataLength > fileLength - header.dataOffset ||
			header.mapOffset > fileLength || header.mapLength > fileLength - header.mapOffset ||
			header.mapLength < sizeof(mapHeader))
		throw io_error("Resource fork data or map lies outside the file");
	if (header.mapLength > MaximumResourceMap)
		throw io_error("Resource fork map exceeds the supported size limit");
	
	if (m_reader->read(&mapHeader, sizeof(mapHeader), header.mapOffset) != sizeof(mapHeader))
		throw io_error("Short read of resource fork map header");
	
	mapHeader.listOffset = be(mapHeader.listOffset);
	mapHeader.nameListOffset = be(mapHeader.nameListOffset);
	if (mapHeader.listOffset > header.mapLength || sizeof(listHeader) > header.mapLength - mapHeader.listOffset ||
			mapHeader.nameListOffset > header.mapLength)
		throw io_error("Resource fork map offsets are out of bounds");
	
	if (m_reader->read(&listHeader, sizeof(listHeader), header.mapOffset + mapHeader.listOffset) != sizeof(listHeader))
		throw io_error("Short read of resource fork map list");
	
	listHeader.count = be(listHeader.count);
	
	const uint64_t typeList = uint64_t(header.mapOffset) + mapHeader.listOffset;
	const uint64_t mapEnd = uint64_t(header.mapOffset) + header.mapLength;
	const uint64_t typeCount = listHeader.count == std::numeric_limits<uint16_t>::max() ? 0 :
		uint64_t(listHeader.count) + 1;
	const uint64_t itemsStart = typeList + offsetof(HFSResourceList, items);
	uint64_t totalResources = 0;
	if (itemsStart > mapEnd || typeCount > (mapEnd - itemsStart) / sizeof(HFSResourceListItem))
		throw io_error("Resource fork type list is out of bounds");
	for (uint64_t i = 0; i < typeCount; i++)
	{
		HFSResourceListItem item;
		const uint64_t offset = itemsStart + sizeof(item) * i;
		
		if (m_reader->read(&item, sizeof(item), offset) != sizeof(item))
			throw io_error("Short read of a resource fork type item");
		
		item.type = be(item.type);
		item.count = be(item.count);
		item.offset = be(item.offset);
		const uint64_t resourceCount = item.count == std::numeric_limits<uint16_t>::max() ? 0 :
			uint64_t(item.count) + 1;
		if (resourceCount > header.mapLength / sizeof(HFSResourcePointer) - totalResources)
			throw io_error("Resource fork has too many references for its map");
		totalResources += resourceCount;
		const uint64_t pointers = typeList + item.offset;
		if (pointers < typeList || pointers > mapEnd ||
				resourceCount > (mapEnd - pointers) / sizeof(HFSResourcePointer))
			throw io_error("Resource fork reference list is out of bounds");
		for (uint64_t j = 0; j < resourceCount; j++)
		{
			HFSResourcePointer pointer;
			if (m_reader->read(&pointer, sizeof(pointer), pointers + j * sizeof(pointer)) != sizeof(pointer))
				throw io_error("Short read of a resource fork reference");
			Resource res = { item.type, be(pointer.resourceId) };
			// Resource Manager lookup keeps the first resource with a type/ID pair.
			if (m_resources.find(res) != m_resources.end())
				continue;

			ResourceLocation loc;
			auto damaged = [&loc](const char* message) {
				if (loc.error.empty())
					loc.error = message;
			};

			const uint64_t relative = be(pointer.attributesAndDataOffset) & 0xffffff;
			if (relative > header.dataLength || sizeof(HFSResourceHeader) > header.dataLength - relative)
				damaged("Resource data offset is out of bounds");
			else
			{
				HFSResourceHeader hdr;
				loc.offset = uint64_t(header.dataOffset) + relative;
				if (m_reader->read(&hdr, sizeof(hdr), loc.offset) != sizeof(hdr))
					damaged("Short read of resource data header");
				else
				{
					loc.offset += offsetof(HFSResourceHeader, data);
					loc.length = be(hdr.length);
					const uint64_t dataEnd = uint64_t(header.dataOffset) + header.dataLength;
					if (loc.offset > dataEnd || loc.length > dataEnd - loc.offset)
						damaged("Resource data lies outside the resource fork data area");
				}
			}

			const uint16_t nameOffset = be(pointer.offsetName);
			if (nameOffset != 0xffff)
			{
				const uint64_t at = uint64_t(header.mapOffset) + mapHeader.nameListOffset + nameOffset;
				uint8_t length;
				if (at >= mapEnd || m_reader->read(&length, 1, at) != 1 || length > mapEnd - at - 1)
					damaged("Resource name is out of bounds");
				else
				{
					loc.name.resize(length);
					if (length && m_reader->read(&loc.name[0], length, at + 1) != length)
						damaged("Short read of a resource name");
				}
			}

			m_resources.insert({ res, std::move(loc) });
		}
	}
}

std::shared_ptr<Reader> ResourceFork::getResource(uint32_t resourceType, uint16_t id)
{
	Resource res = { resourceType, id };
	auto it = m_resources.find(res);
	
	if (it == m_resources.end())
		return nullptr;
	if (!it->second.error.empty())
		throw io_error(it->second.error);
	return std::shared_ptr<Reader>(new SubReader(m_reader, it->second.offset, it->second.length));
}

std::shared_ptr<Reader> ResourceFork::getFirstResource(uint32_t resourceType)
{
	auto it = m_resources.lower_bound({ resourceType, 0 });

	if (it == m_resources.end() || it->first.type != resourceType)
		return nullptr;
	if (!it->second.error.empty())
		throw io_error(it->second.error);
	return std::shared_ptr<Reader>(new SubReader(m_reader, it->second.offset, it->second.length));
}

std::vector<ResourceFork::Entry> ResourceFork::entries()
{
	std::vector<Entry> result;

	for (const auto& r : m_resources)
		result.push_back({ r.first.type, r.first.id, r.second.name, getResource(r.first.type, r.first.id) });
	return result;
}
