#ifndef CACHEZONE_H
#define CACHEZONE_H
#include <stddef.h>
#include <stdint.h>
#include <chrono>
#include <string>
#include <vector>
#include <list>
#include <array>
#include <unordered_map>

class CacheZone
{
public:
	CacheZone(size_t maxBlocks);
	
	enum { BLOCK_SIZE = 4096 };
	
	// Blocks belong to a file, which is identified by a tag; the same tag always gives the same identifier.
	// Lookups and stores by identifier avoid hashing the tag, which is a path for the files of a volume.
	uint64_t tagId(const std::string& tag);

	void store(uint64_t tag, uint64_t blockId, const uint8_t* data, size_t bytes);
	size_t get(uint64_t tag, uint64_t blockId, uint8_t* data, size_t offset, size_t maxBytes);
	inline void store(const std::string& vfile, uint64_t blockId, const uint8_t* data, size_t bytes) { store(tagId(vfile), blockId, data, bytes); }
	inline size_t get(const std::string& vfile, uint64_t blockId, uint8_t* data, size_t offset, size_t maxBytes) { return get(tagId(vfile), blockId, data, offset, maxBytes); }
	
	void setMaxBlocks(size_t max);
	inline size_t maxBlocks() const { return m_maxBlocks; }
	
	inline float hitRate() const { return float(m_hits) / float(m_queries); }
	inline size_t size() const { return m_cache.size(); }
private:
	void evictCache();
private:
	typedef std::pair<uint64_t, uint64_t> CacheKey; // block number, tag identifier

	// Mixes both parts, so that neighbouring blocks of neighbouring files end up in different buckets
	struct CacheKeyHash
	{
		size_t operator()(const CacheKey& key) const
		{
			uint64_t h = (key.first + 0x9e3779b97f4a7c15ULL) * 0xbf58476d1ce4e5b9ULL ^ (key.second + 0x94d049bb133111ebULL) * 0xd6e8feb86659fd93ULL;
			h ^= h >> 32;
			h *= 0x9e3779b97f4a7c15ULL;
			return size_t(h ^ (h >> 29));
		}
	};
	
	struct CacheEntry
	{
		CacheEntry() {} // the data is filled in by store(), not cleared
		std::list<CacheKey>::iterator itAge;
		std::array<uint8_t, BLOCK_SIZE> data;
	};
	
	typedef std::unordered_map<CacheKey, CacheEntry, CacheKeyHash> Cache;
	
	Cache m_cache;
	std::unordered_map<std::string, uint64_t> m_tags;
	std::list<CacheKey> m_cacheAge;
	size_t m_maxBlocks;
	uint64_t m_queries = 0, m_hits = 0;
};



#endif
