#ifndef CACHEDREADER_H
#define CACHEDREADER_H
#include "Reader.h"
#include "CacheZone.h"
#include <memory>

class CachedReader : public Reader
{
public:
	CachedReader(std::shared_ptr<Reader> reader, CacheZone* zone, const std::string& tag);
	
	virtual int32_t read(void* buf, int32_t count, uint64_t offset) override;
	virtual uint64_t length() override;
private:
	void nonCachedRead(void* buf, int32_t count, uint64_t offset);
private:
	std::shared_ptr<Reader> m_reader;
	CacheZone* m_zone;
	const uint64_t m_tag; // the identifier of the cache tag in the zone
};

#endif
