#include "CacheZone.h"
#include <algorithm>
#include <cstring>
#include <iostream>
#include <tuple>

CacheZone::CacheZone(size_t maxBlocks)
: m_maxBlocks(maxBlocks)
{
}

void CacheZone::setMaxBlocks(size_t max)
{
	m_maxBlocks = max;
	evictCache();
}

uint64_t CacheZone::tagId(const std::string& tag)
{
	return m_tags.emplace(tag, m_tags.size()).first->second;
}

void CacheZone::store(uint64_t tag, uint64_t blockId, const uint8_t* data, size_t bytes)
{
	CacheKey key = CacheKey(blockId, tag);

#ifdef DEBUG
	std::cout << "CacheZone::store(): blockId=" << blockId << ", bytes=" << bytes << std::endl;
#endif

	// A block that is cached already holds the same data (the volumes are read-only); it only counts as used now.
	auto it = m_cache.find(key);
	if (it != m_cache.end())
	{
		m_cacheAge.splice(m_cacheAge.end(), m_cacheAge, it->second.itAge);
		return;
	}

	// The data is copied straight into the cache
	it = m_cache.emplace(std::piecewise_construct, std::forward_as_tuple(key), std::forward_as_tuple()).first;
	std::copy(data, data+bytes, it->second.data.begin());
	std::fill(it->second.data.begin() + bytes, it->second.data.end(), 0);
	m_cacheAge.push_back(key);
	it->second.itAge = --m_cacheAge.end();
	
	if (m_cache.size() > m_maxBlocks)
		evictCache();
}

size_t CacheZone::get(uint64_t tag, uint64_t blockId, uint8_t* data, size_t offset, size_t maxBytes)
{
	CacheKey key = CacheKey(blockId, tag);
	auto it = m_cache.find(key);

#ifdef DEBUG
	std::cout << "CacheZone::get(): blockId=" << blockId << ", offset=" << offset << ", maxBytes=" << maxBytes << std::endl;
#endif
	
	m_queries++;
	
	if (it == m_cache.end())
		return 0;
	
	maxBytes = std::min(it->second.data.size() - offset, maxBytes);
	memcpy(data, &it->second.data[offset], maxBytes);
	
	m_cacheAge.splice(m_cacheAge.end(), m_cacheAge, it->second.itAge);
	m_hits++;
	
	return maxBytes;
}

void CacheZone::evictCache()
{
	while (m_cache.size() > m_maxBlocks)
	{
		CacheKey& key = m_cacheAge.front();
		m_cache.erase(key);
		m_cacheAge.erase(m_cacheAge.begin());
	}
}
