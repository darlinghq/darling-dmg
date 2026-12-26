#ifndef RESOURCE_FORK_H
#define RESOURCE_FORK_H
#include "Reader.h"
#include "rsrc.h"
#include <map>
#include <memory>
#include <string>
#include <vector>
#include <stdint.h>

class ResourceFork
{
public:
	ResourceFork(std::shared_ptr<Reader> reader);
	
	std::shared_ptr<Reader> getResource(uint32_t resourceType, uint16_t id);
	// The resource of the type with the lowest ID, or null
	std::shared_ptr<Reader> getFirstResource(uint32_t resourceType);

	struct Entry
	{
		uint32_t type;
		uint16_t id;
		std::string name; // empty if the resource has none
		std::shared_ptr<Reader> data;
	};
	// All resources, ordered by type and ID
	std::vector<Entry> entries();
private:
	void loadResources();
private:
	std::shared_ptr<Reader> m_reader;
	
	struct Resource
	{
		uint32_t type;
		uint16_t id;
	};
	struct ResourceLocation
	{
		uint64_t offset = 0;
		uint32_t length = 0;
		std::string name;
		std::string error;
	};
	friend bool operator<(const ResourceFork::Resource& t, const ResourceFork::Resource& that);
	
	std::map<Resource, ResourceLocation> m_resources;
};

#endif

