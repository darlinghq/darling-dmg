#ifndef CACHEZONE_H
#define CACHEZONE_H
#include <stddef.h>
#include <stdint.h>
#include <chrono>
#include <condition_variable>
#include <list>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// Can be used by several threads: blocks are copied in and out under the lock of the zone.
class CacheZone
{
public:
	CacheZone(size_t maxBlocks);
	~CacheZone();
	CacheZone(const CacheZone&) = delete;
	CacheZone& operator=(const CacheZone&) = delete;
	
	enum { BLOCK_SIZE = 4096 };
	
	// Blocks belong to a file, which is identified by a tag; the same tag always gives the same identifier.
	// Lookups and stores by identifier avoid hashing the tag, which is a path for the files of a volume.
	uint64_t tagId(const std::string& tag);

	void store(uint64_t tag, uint64_t blockId, const uint8_t* data, size_t bytes);
	size_t get(uint64_t tag, uint64_t blockId, uint8_t* data, size_t offset, size_t maxBytes);
	inline void store(const std::string& vfile, uint64_t blockId, const uint8_t* data, size_t bytes) { store(tagId(vfile), blockId, data, bytes); }
	inline size_t get(const std::string& vfile, uint64_t blockId, uint8_t* data, size_t offset, size_t maxBytes) { return get(tagId(vfile), blockId, data, offset, maxBytes); }
	
	void setMaxBlocks(size_t max);
	size_t maxBlocks() const;

	// From now on, blocks that were not used for this long leave the cache, and their memory goes back to the system.
	// This runs in a thread of the zone, so a process that forks to go on in the child calls it in the child.
	// The thread sleeps without a timeout while the cache is empty. Only the first call has an effect.
	void expireAfter(std::chrono::milliseconds age);
	
	float hitRate() const;
	size_t size() const;
	// The memory that holds blocks or held them and was not given back, in blocks
	size_t residentBlocks() const;
private:
	typedef std::chrono::steady_clock Clock;
	typedef std::pair<uint64_t, uint64_t> CacheKey; // block number, tag identifier

	void evictCache(size_t blocks); // until not more than this many are left
	void expireBlocks();
	uint32_t takeSlot();
	uint8_t* slotData(uint32_t slot) const;
	bool releaseSlots(std::vector<uint32_t>& slots);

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
		std::list<CacheKey>::iterator itAge;
		Clock::time_point lastUse;
		uint32_t slot;
	};
	
	typedef std::unordered_map<CacheKey, CacheEntry, CacheKeyHash> Cache;
	
	mutable std::mutex m_mutex; // guards everything below
	Cache m_cache;
	std::unordered_map<std::string, uint64_t> m_tags;
	std::list<CacheKey> m_cacheAge; // the block that was not used for the longest time comes first
	size_t m_maxBlocks;
	uint64_t m_queries = 0, m_hits = 0;

	// The data of the blocks lies outside of the heap, which would keep the pages of freed blocks. A slot is the place
	// of one block in an area of memory.
	std::vector<uint8_t*> m_areas;
	std::vector<uint32_t> m_usedSlots; // free, but with memory
	std::vector<uint32_t> m_emptySlots; // free, the memory was given back
	uint32_t m_nextSlot = 0; // slots from here on were never used

	std::chrono::milliseconds m_age{0};
	std::thread m_expiry;
	std::condition_variable m_wakeExpiry; // a block came into the empty cache, or the zone goes away
	bool m_stopping = false;
};

#endif
